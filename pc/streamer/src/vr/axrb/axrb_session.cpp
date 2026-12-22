#include "axrb_session.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <utility>

#include "rc/platform.h"

namespace rcs::axrb {

namespace {

// Names from another process, for the log and the UI: terminated, printable.
template <size_t N>
std::string Text(const char (&bytes)[N]) {
    std::string out;
    for (size_t i = 0; i < N && bytes[i]; i++) {
        const auto c = static_cast<unsigned char>(bytes[i]);
        if (c >= 0x20 && c != 0x7F) out += bytes[i];
    }
    return out;
}

bool ValidRect(const RcaxFrameEye& eye, const RcaxSwapchainRegister& info) {
    return eye.x >= 0 && eye.y >= 0 && eye.width > 0 && eye.height > 0 &&
           uint64_t(eye.x) + eye.width <= info.width && uint64_t(eye.y) + eye.height <= info.height;
}

bool ValidFov(const RcaxFov& fov) {
    constexpr float kLimit = 1.55f;  // just below a right angle, where the tangent still means something
    for (const float a : {fov.left, fov.right, fov.up, fov.down})
        if (!std::isfinite(a) || std::fabs(a) > kLimit) return false;
    return fov.left < fov.right && fov.down < fov.up;
}

}  // namespace

bool NormalizePose(RcaxPose& pose) {
    float length = 0;
    for (const float v : pose.orientation) length += v * v;
    length = std::sqrt(length);
    if (!std::isfinite(length) || length < 0.5f || length > 2.f) return false;
    for (const float v : pose.position)
        if (!std::isfinite(v)) return false;
    for (float& v : pose.orientation) v /= length;
    return true;
}

Session::Session(SurfaceImporter* importer, SendFn send, HapticFn haptic)
    : now([] { return rc::NowNs(); }), m_importer(importer), m_send(std::move(send)), m_haptic(std::move(haptic)) {}

// ---- the connection ---------------------------------------------------------------------------

void Session::Open(uint64_t sessionToken) {
    std::lock_guard lock(m_mutex);
    m_connection++;
    m_open = true;
    m_token = sessionToken;
    m_client = {};
    m_swapchains.clear();
    m_pending.reset();
    m_replaced = 0;
    m_importer->Reset();
}

void Session::Close() {
    std::lock_guard lock(m_mutex);
    if (!m_open) return;
    m_open = false;
    m_client = {};
    // Every image is the client's again; what the GPU still reads is kept alive by its frame.
    m_swapchains.clear();
    m_pending.reset();
    m_importer->Reset();
}

bool Session::FailLocked(RcaxErrorCode code, const char* text) {
    RcaxError error{};
    error.code = code;
    std::snprintf(error.message, sizeof(error.message), "%s", text);
    m_send(RCAX_MSG_ERROR, &error, sizeof(error));
    RC_LOGW("AXRB bridge: closing the connection: %s", text);
    return false;
}

void Session::Fail(RcaxErrorCode code, const char* text) {
    std::lock_guard lock(m_mutex);
    if (m_open) FailLocked(code, text);
}

bool Session::OnMessage(const Message& message) {
    const uint16_t type = message.header.type;
    if (type == RCAX_MSG_BYE) return false;
    if (type == RCAX_MSG_ERROR) {
        const auto error = message.As<RcaxError>();
        RC_LOGW("AXRB bridge: the client gave up (error %u): %s", error.code, Text(error.message).c_str());
        return false;
    }
    if (type == RCAX_MSG_HELLO) return OnHello(message.As<RcaxHello>());
    {
        std::lock_guard lock(m_mutex);
        if (!m_client.connected) return FailLocked(RCAX_ERROR_STATE, "the first message must be HELLO");
    }
    switch (type) {
        case RCAX_MSG_SWAPCHAIN_REGISTER: OnRegister(message.As<RcaxSwapchainRegister>()); return true;
        case RCAX_MSG_SWAPCHAIN_UNREGISTER: OnUnregister(message.As<RcaxSwapchainUnregister>().swapchain_id); return true;
        case RCAX_MSG_FRAME_SUBMIT: OnSubmit(message.As<RcaxFrameSubmit>()); return true;
        case RCAX_MSG_SESSION_STATE: {
            const bool running = message.As<RcaxSessionState>().running != 0;
            std::lock_guard lock(m_mutex);
            if (m_client.running != running)
                RC_LOGI("AXRB bridge: %s %s", m_client.application.c_str(), running ? "is rendering" : "paused");
            m_client.running = running;
            return true;
        }
        case RCAX_MSG_HAPTIC_EVENT: {
            auto event = message.As<RcaxHapticEvent>();
            if (event.hand > RCAX_RIGHT || !std::isfinite(event.amplitude) || !std::isfinite(event.frequency)) return true;
            event.amplitude = std::clamp(event.amplitude, 0.f, 1.f);
            event.frequency = std::max(event.frequency, 0.f);
            event.duration_ns = std::max<int64_t>(event.duration_ns, 0);
            if (m_haptic) m_haptic(event);  // not under the lock: it leads into the streamer
            return true;
        }
        default: break;
    }
    std::lock_guard lock(m_mutex);
    return FailLocked(RCAX_ERROR_BAD_MESSAGE, "a message only the server sends");
}

bool Session::OnHello(const RcaxHello& hello) {
    std::lock_guard lock(m_mutex);
    if (m_client.connected) return FailLocked(RCAX_ERROR_STATE, "a second HELLO");
    if (hello.protocol_version < RCAX_VERSION) return FailLocked(RCAX_ERROR_VERSION, "protocol version 1 is needed");
    m_client.connected = true;
    m_client.pid = hello.pid;
    m_client.name = Text(hello.client_name);
    m_client.version = Text(hello.client_version);
    m_client.application = Text(hello.application_name);
    if (m_client.name.empty()) m_client.name = "AXRB";
    if (m_client.application.empty()) m_client.application = m_client.name;
    RC_LOGI("AXRB bridge: %s %s connected (pid %u), running %s", m_client.name.c_str(), m_client.version.c_str(), m_client.pid,
            m_client.application.c_str());
    SendConfig();
    return true;
}

void Session::OnRegister(const RcaxSwapchainRegister& info) {
    uint64_t token;
    {
        std::lock_guard lock(m_mutex);
        token = m_token;
        if (info.swapchain_id == 0 || m_swapchains.count(info.swapchain_id) || info.image_count == 0 ||
            info.image_count > RCAX_MAX_SWAPCHAIN_IMAGES || info.width == 0 || info.height == 0 || info.width > 16384 ||
            info.height > 16384 || (info.transfer != RCAX_TRANSFER_MACH_PORT && info.transfer != RCAX_TRANSFER_SURFACE_ID)) {
            SendStatus(info.swapchain_id, RCAX_SWAPCHAIN_BAD_ARGUMENT);
            return;
        }
        if (info.format >= 32 || !(m_importer->Formats() & (1u << info.format))) {
            SendStatus(info.swapchain_id, RCAX_SWAPCHAIN_BAD_FORMAT);
            return;
        }
    }
    // Opening them can take a moment; the stream goes on meanwhile. Only this thread changes
    // the list of swapchains.
    Swapchain chain;
    chain.info = info;
    RcaxSwapchainResult result = m_importer->Import(info, token, chain.images);
    if (result == RCAX_SWAPCHAIN_REGISTERED && chain.images.size() != info.image_count) result = RCAX_SWAPCHAIN_BAD_SURFACE;
    std::lock_guard lock(m_mutex);
    if (result == RCAX_SWAPCHAIN_REGISTERED) {
        RC_LOGI("AXRB bridge: swapchain %u, %u images of %ux%u (format %u, by %s)", info.swapchain_id, info.image_count, info.width,
                info.height, info.format, info.transfer == RCAX_TRANSFER_MACH_PORT ? "Mach port" : "surface id");
        m_swapchains[info.swapchain_id] = std::move(chain);
    } else {
        RC_LOGW("AXRB bridge: swapchain %u (%ux%u, format %u) refused: result %d", info.swapchain_id, info.width, info.height,
                info.format, int(result));
    }
    SendStatus(info.swapchain_id, result);
}

void Session::OnUnregister(uint32_t id) {
    std::lock_guard lock(m_mutex);
    const auto it = m_swapchains.find(id);
    if (it == m_swapchains.end() || it->second.unregistering) {
        SendStatus(id, RCAX_SWAPCHAIN_BAD_ARGUMENT);
        return;
    }
    // Frames that use it are released first: the pending one now, taken ones when they're done.
    if (m_pending && (m_pending->eye[0].swapchain_id == id || m_pending->eye[1].swapchain_id == id)) DropPending();
    it->second.unregistering = true;
    FinishUnregister(id);
}

void Session::FinishUnregister(uint32_t id) {
    const auto it = m_swapchains.find(id);
    if (it == m_swapchains.end() || !it->second.unregistering || it->second.inUse) return;
    m_swapchains.erase(it);
    SendStatus(id, RCAX_SWAPCHAIN_UNREGISTERED);
}

bool Session::ValidFrame(const RcaxFrameSubmit& submit) const {
    for (const RcaxFrameEye& eye : submit.eye) {
        const auto it = m_swapchains.find(eye.swapchain_id);
        if (it == m_swapchains.end() || it->second.unregistering) return false;
        if (eye.image_index >= it->second.images.size() || !ValidRect(eye, it->second.info) || !ValidFov(eye.fov)) return false;
        RcaxPose pose = eye.pose;
        if (!NormalizePose(pose)) return false;
    }
    RcaxPose head = submit.head;
    return NormalizePose(head);
}

void Session::OnSubmit(const RcaxFrameSubmit& submit) {
    std::lock_guard lock(m_mutex);
    m_client.running = true;
    if (!ValidFrame(submit)) {
        SendRelease(submit.frame_id, RCAX_FRAME_INVALID);
        return;
    }
    if (!m_consumers) {
        SendRelease(submit.frame_id, RCAX_FRAME_DROPPED);
        return;
    }
    if (m_pending) {
        DropPending();
        m_replaced++;
    }
    m_pending = submit;
    m_frameCv.notify_one();
}

// ---- the streamer -----------------------------------------------------------------------------

void Session::SetConfig(const RcaxConfig& config) {
    std::lock_guard lock(m_mutex);
    if (std::memcmp(&m_config, &config, sizeof(config)) == 0) return;
    m_config = config;
    if (m_client.connected) SendConfig();
}

void Session::SendConfig() {
    RcaxConfig config = m_config;
    config.protocol_version = RCAX_VERSION;
    config.session_token = m_token;
    config.formats = m_importer->Formats();
    std::snprintf(config.mach_service, sizeof(config.mach_service), "%s", m_importer->MachService().c_str());
    m_send(RCAX_MSG_CONFIG, &config, sizeof(config));
}

void Session::SendTracking(const RcaxTrackingState& state) {
    std::lock_guard lock(m_mutex);
    if (m_client.connected) m_send(RCAX_MSG_TRACKING_STATE, &state, sizeof(state));
}

void Session::AddConsumer() {
    std::lock_guard lock(m_mutex);
    m_consumers++;
}

void Session::RemoveConsumer() {
    std::lock_guard lock(m_mutex);
    if (m_consumers) m_consumers--;
    if (!m_consumers && m_pending) DropPending();
}

bool Session::WaitFrame(int timeoutMs) {
    std::unique_lock lock(m_mutex);
    return m_frameCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return m_pending.has_value(); });
}

bool Session::TakeFrame(Frame& out) {
    std::lock_guard lock(m_mutex);
    if (!m_pending) return false;
    out.submit = *m_pending;
    m_pending.reset();
    for (int eye = 0; eye < 2; eye++) {
        Swapchain& chain = m_swapchains.at(out.submit.eye[eye].swapchain_id);  // OnUnregister drops a frame that uses it
        chain.inUse++;
        out.image[eye] = chain.images[out.submit.eye[eye].image_index];
        out.format[eye] = chain.info.format;
    }
    out.replaced = std::exchange(m_replaced, 0u);
    out.connection = m_connection;
    return true;
}

void Session::Release(Frame& frame, RcaxFrameResult result) {
    std::lock_guard lock(m_mutex);
    const bool current = m_open && frame.connection == m_connection;
    frame.image[0].reset();
    frame.image[1].reset();
    frame.connection = 0;
    if (!current) return;  // its client is gone, and with it the image's owner
    SendRelease(frame.submit.frame_id, result);
    for (const RcaxFrameEye& eye : frame.submit.eye) {
        const auto it = m_swapchains.find(eye.swapchain_id);
        if (it == m_swapchains.end()) continue;
        if (it->second.inUse) it->second.inUse--;
        FinishUnregister(eye.swapchain_id);
    }
}

ClientInfo Session::Client() const {
    std::lock_guard lock(m_mutex);
    return m_client;
}

void Session::SendRelease(uint64_t frameId, RcaxFrameResult result) {
    RcaxFrameRelease release{};
    release.frame_id = frameId;
    release.release_time_ns = now();
    release.result = result;
    m_send(RCAX_MSG_FRAME_RELEASE, &release, sizeof(release));
}

void Session::SendStatus(uint32_t id, RcaxSwapchainResult result) {
    RcaxSwapchainStatus status{};
    status.swapchain_id = id;
    status.result = result;
    m_send(RCAX_MSG_SWAPCHAIN_STATUS, &status, sizeof(status));
}

void Session::DropPending() {
    const uint64_t id = m_pending->frame_id;
    m_pending.reset();
    SendRelease(id, RCAX_FRAME_DROPPED);
}

}  // namespace rcs::axrb
