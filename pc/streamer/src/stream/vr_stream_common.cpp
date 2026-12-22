// The part of VrStream that is the same on Windows and macOS: when frames are taken, the encoder's
// and the sender's threads, and what is sent with a frame. Run(), which takes frames and converts
// them for the encoder, is the platform's: vr_stream.cpp on Windows, platform/mac/vr_stream_mac.mm
// on macOS. (Linux has no VR yet: platform/posix/vr_stream_unavailable.cpp.)
#include "vr_stream.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <utility>

#include "../vr/vr_bridge_host.h"
#include "rc/platform.h"
#include "stream_priority.h"

namespace rcs {

// For what can go wrong on every frame: each reason at most once every 5 seconds, with how
// often it happened since it was last logged.
void VrStream::WarnEvery5s(const char* reason) {
    static std::mutex mutex;
    static std::map<const char*, std::pair<int64_t, uint32_t>> seen;  // last logged, count since
    std::lock_guard lock(mutex);
    auto& [last, count] = seen[reason];
    count++;
    const int64_t now = rc::NowNs();
    if (last && now - last < 5'000'000'000LL) return;
    RC_LOGW("%s (%u times)", reason, count);
    last = now;
    count = 0;
}

// The full-density square follows the eyes, but only moves once they look clearly elsewhere:
// while it stays put, the encoder can keep referring to the frames before. Without a recent
// gaze, it sits where each eye's lens is sharpest.
void VrStream::PlaceFovea(const float fovTan[2][4], float start[2][2]) {
    rc::GazePayload g;
    int64_t at;
    {
        std::lock_guard lock(m_gazeMutex);
        g = m_gaze;
        at = m_gazeNs;
    }
    const bool fresh = at && rc::NowNs() - at < 250'000'000LL;
    const float F = m_config.foveaSize;
    for (int eye = 0; eye < 2; eye++) {
        const float* t = fovTan[eye];  // left, right, up, down
        // The eye's own gaze, or the other one's while it blinks.
        const int from = (g.flags & (1 << eye)) ? eye : (g.flags & (1 << (1 - eye))) ? 1 - eye : -1;
        float u = t[0] / (t[0] + t[1]), v = t[2] / (t[2] + t[3]);  // straight ahead
        if (fresh && from >= 0 && g.gaze[from][2] < -0.2f) {
            const float* d = g.gaze[from];
            u = (d[0] / -d[2] + t[0]) / (t[0] + t[1]);
            v = (t[2] - d[1] / -d[2]) / (t[2] + t[3]);
        }
        const float x = std::clamp(u - F / 2, 0.f, 1.f - F), y = std::clamp(v - F / 2, 0.f, 1.f - F);
        float* s = m_foveaStart[eye];
        if (!m_foveaPlaced || std::fabs(x - s[0]) > 0.04f || std::fabs(y - s[1]) > 0.04f) {
            s[0] = x;
            s[1] = y;
        }
        start[eye][0] = s[0];
        start[eye][1] = s[1];
    }
    m_foveaPlaced = true;
}

VrStream::VrStream(rc::Connection* connection, VrBridgeHost* bridge, const VrStreamConfig& config,
                   StateHandler onState)
    : m_connection(connection),
      m_bridge(bridge),
      m_config(config),
      m_sender(connection, rc::kVrStreamId, config.codec, config.bitrateKbps, config.fecPercent, config.adaptive),
      m_onState(std::move(onState)) {
    if (config.startBitrateKbps) m_sender.StartAt(config.startBitrateKbps);
}

VrStream::~VrStream() { Stop(); }

bool VrStream::Start() {
    m_running = true;
    m_sendThread = std::thread([this] { RunSender(); });
    m_encodeThread = std::thread([this] { RunEncoder(); });
    m_thread = std::thread([this] { Run(); });
    return true;
}

void VrStream::Stop() {
    m_running = false;
    // Under the locks: a thread between checking m_running and waiting would miss the wake-up.
    { std::lock_guard lock(m_jobMutex); }
    { std::lock_guard lock(m_sendMutex); }
    m_jobReady.notify_all();
    m_jobTaken.notify_all();
    m_sendCv.notify_all();
    if (m_thread.joinable()) m_thread.join();
    if (m_encodeThread.joinable()) m_encodeThread.join();
    if (m_sendThread.joinable()) m_sendThread.join();
}

const char* VrStream::ProducerName(rcvr::ProducerKind k) {
    switch (k) {
        case rcvr::ProducerKind::SteamVR: return "steamvr";
        case rcvr::ProducerKind::OpenXR: return "openxr";
        default: return "";
    }
}

void VrStream::LogFrameFlow(int64_t now) {
    if (!m_flowSinceNs) m_flowSinceNs = now;
    if (now - m_flowSinceNs < 10'000'000'000LL) return;
    const double secs = double(now - m_flowSinceNs) / 1e9;
    m_flowSinceNs = now;
    const uint32_t given = m_flowGiven.exchange(0), bridge = m_flowReplacedBridge.exchange(0),
                   queue = m_flowReplacedQueue.exchange(0), encoded = m_flowEncoded.exchange(0);
    const int64_t convertNs = m_flowConvertNs.exchange(0), encodeNs = m_flowEncodeNs.exchange(0),
                  heldNs = m_flowHeldNs.exchange(0);
    if (!given) return;
    const uint32_t converted = given - bridge;
    RC_LOGI("VR frames: %.0f/s from the game, %.0f/s encoded; %.0f/s replaced before conversion, %.0f/s while "
            "the encoder was busy; conversion %.1f ms, encoding %.1f ms, held for the encoder %.1f ms",
            given / secs, encoded / secs, bridge / secs, queue / secs,
            converted ? double(convertNs) / converted / 1e6 : 0.0, encoded ? double(encodeNs) / encoded / 1e6 : 0.0,
            converted ? double(heldNs) / converted / 1e6 : 0.0);
}

void VrStream::WaitForEncoder(int64_t convertAvgNs) {
    const int64_t start = rc::NowNs();
    {
        std::unique_lock lock(m_jobMutex);
        // The frame before still waits for the encoder: one converted now would only replace it.
        if (m_job) m_jobTaken.wait_for(lock, std::chrono::milliseconds(100), [this] { return !m_running || !m_job; });
        if (!m_encoding || m_job) {
            m_flowHeldNs += rc::NowNs() - start;
            return;
        }
    }
    // The encoder is busy: take the game's next frame so its conversion ends about when the
    // encoder is free. Taken sooner, it would wait for the encoder and arrive older. Meanwhile the
    // frame stays in the bridge, and the driver holds the game until it's taken: the game renders
    // at the rate the encoder keeps up with, not frames that would be thrown away.
    const int64_t readyAt = m_encodeStartNs + m_encodeAvgNs - convertAvgNs - 1'000'000;
    const int64_t wait = std::min<int64_t>(readyAt - rc::NowNs(), 20'000'000);
    if (wait >= 1'000'000) rc::SleepMs(int(wait / 1'000'000));
    m_flowHeldNs += rc::NowNs() - start;
}

void VrStream::RunEncoder() {
#ifdef _WIN32
    ScopedCoInit com;
#endif
    StreamPriority priority;

    std::unique_ptr<VideoEncoder> encoder;
    uint32_t encWidth = 0, encHeight = 0;
    uint32_t encFormat = 0;
    uint32_t appliedKbps = 0;
    EncodedFrame out;
    std::vector<uint8_t> frameMeta;
    while (m_running) {
        EncodeJob job;
        {
            std::unique_lock lock(m_jobMutex);
            m_encoding = nullptr;
            m_jobReady.wait(lock, [this] { return !m_running || m_job.has_value(); });
            if (!m_running) break;
            job = std::move(*m_job);
            m_job.reset();
            m_encoding = job.Picture();
            m_encodeStartNs = rc::NowNs();
        }
        m_jobTaken.notify_one();
        if (!encoder || encWidth != job.width || encHeight != job.height || encFormat != job.format) {
            encWidth = job.width;
            encHeight = job.height;
            encFormat = job.format;
            EncoderConfig ec;
            ec.codec = m_config.codec;
            ec.width = encWidth;
            ec.height = encHeight;
            ec.fps = m_config.fps;
            ec.bitrateKbps = m_sender.TargetBitrateKbps();
            ec.tenBit = m_config.tenBit;
            // The lens-based bit budget assumes a picture that isn't squeezed.
            ec.foveated = m_config.foveated && !job.foveated;
            ec.adaptiveQuant = m_config.adaptiveQuant;
            ec.twoPass = m_config.twoPass;
            encoder = MakeEncoder(job, ec);
            appliedKbps = ec.bitrateKbps;
            m_sender.RequestKeyframe();
            if (!encoder) {
                WarnEvery5s("VR frame dropped: the encoder didn't start");
                rc::SleepMs(500);
                continue;
            }
        }

        // The encoder budgets bitrate / fps per frame, so half the frames need twice the rate.
        const uint32_t target = m_sender.TargetBitrateKbps();
        const uint32_t encoderKbps = job.halfRate ? target * 2 : target;
        if (encoderKbps != appliedKbps) {
            encoder->SetBitrate(encoderKbps);
            appliedKbps = encoderKbps;
        }
        if (m_config.foveated && !job.foveated) encoder->SetFoveation(job.fovTan);
        const bool keyframe = m_sender.BeginFrame(*encoder);
        const int64_t encStart = rc::NowNs();
        if (!EncodePicture(*encoder, job, keyframe, out)) {
            WarnEvery5s("VR frame dropped: encoding failed; restarting the encoder");
            encoder.reset();
            continue;
        }
        const int64_t encEnd = rc::NowNs();
        const bool recovery = m_sender.TakeRecovery();
        m_flowEncoded++;
        m_flowEncodeNs += encEnd - encStart;
        const int64_t encodeAvg = m_encodeAvgNs;
        m_encodeAvgNs = encodeAvg ? (encodeAvg * 7 + (encEnd - encStart)) / 8 : encEnd - encStart;

        rc::VrFrameMetadata meta{};
        meta.trackingTimestampNs = job.headsetTargetNs;
        std::memcpy(meta.renderPose.orientation, job.renderOrientation, sizeof(job.renderOrientation));
        std::memcpy(meta.renderPose.position, job.renderPosition, sizeof(job.renderPosition));
        std::memcpy(meta.fovTan, job.fovTan, sizeof(meta.fovTan));
        meta.ipd = job.ipd;
        meta.eyeWidth = job.srcWidth / 2;
        meta.eyeHeight = job.srcHeight;
        meta.pcSubmitNs = job.submitPcNs;
        meta.pcEncodeStartNs = encStart;
        meta.pcEncodeEndNs = encEnd;
        frameMeta.assign(reinterpret_cast<const uint8_t*>(&meta), reinterpret_cast<const uint8_t*>(&meta) + sizeof(meta));
        if (job.foveated) {
            rc::VrFoveationMetadata fm{};
            std::memcpy(fm.foveaStart, job.foveaStart, sizeof(fm.foveaStart));
            frameMeta.insert(frameMeta.end(), reinterpret_cast<const uint8_t*>(&fm), reinterpret_cast<const uint8_t*>(&fm) + sizeof(fm));
        }
        frameMeta.insert(frameMeta.end(), job.motion.begin(), job.motion.end());
        SendJob send;
        send.frame = std::move(out);
        send.meta = std::move(frameMeta);
        send.flags = rc::kVideoHasPose | (m_config.tenBit ? rc::kVideoHdr10 : 0);
        send.encodeMs = rc::NsToMs(encEnd - encStart);
        send.recovery = recovery;
        {
            // The one before still going out (a paced send): wait, a dropped frame would break
            // the ones referencing it.
            std::unique_lock lock(m_sendMutex);
            m_sendCv.wait(lock, [this] { return !m_running || !m_send; });
            if (!m_running) break;
            m_send = std::move(send);
        }
        m_sendCv.notify_all();
        out = {};
        frameMeta.clear();
    }
    {
        std::lock_guard lock(m_jobMutex);
        m_encoding = nullptr;
    }
}

void VrStream::RunSender() {
    StreamPriority priority;
    bool firstSent = false;
    while (m_running) {
        SendJob send;
        {
            std::unique_lock lock(m_sendMutex);
            m_sendCv.wait(lock, [this] { return !m_running || m_send.has_value(); });
            if (!m_running) break;
            send = std::move(*m_send);
            m_send.reset();
        }
        m_sendCv.notify_all();
        m_sender.Send(send.frame, send.meta.data(), uint16_t(send.meta.size()), send.flags, send.encodeMs, send.recovery);
        if (!firstSent) {
            firstSent = true;
            RC_LOGI("VR: frames are reaching the headset");
        }
    }
}

}  // namespace rcs
