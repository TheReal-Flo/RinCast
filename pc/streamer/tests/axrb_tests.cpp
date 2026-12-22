// The AXRB bridge without a socket: framing, what a client may send when, a frame's life, and the
// conversion of tracking and poses.
#include <algorithm>
#include <cstring>
#include <limits>
#include <map>
#include <thread>
#include <utility>

#include "check.h"
#include "rc/hand_skeleton.h"
#include "rc/platform.h"
#include "vr/axrb/axrb_session.h"
#include "vr/axrb/axrb_tracking.h"

using namespace rcs::axrb;

int g_failures = 0;

namespace {

struct FakeSurface : Surface {
    explicit FakeSurface(uint32_t id) : id(id) { alive++; }
    ~FakeSurface() override { alive--; }
    uint32_t id;
    static inline int alive = 0;
};

struct FakeImporter : SurfaceImporter {
    std::string MachService() const override { return "app.rincast.test"; }
    uint32_t Formats() const override { return (1u << RCAX_FORMAT_BGRA8_UNORM) | (1u << RCAX_FORMAT_RGBA16_FLOAT); }
    void Reset() override { resets++; }
    RcaxSwapchainResult Import(const RcaxSwapchainRegister& info, uint64_t token, std::vector<std::shared_ptr<Surface>>& images) override {
        lastToken = token;
        for (uint32_t i = 0; i < info.image_count; i++) {
            if (!info.surface_id[i]) return RCAX_SWAPCHAIN_BAD_SURFACE;
            images.push_back(std::make_shared<FakeSurface>(info.surface_id[i]));
        }
        return RCAX_SWAPCHAIN_REGISTERED;
    }
    int resets = 0;
    uint64_t lastToken = 0;
};

struct Sent {
    uint16_t type;
    std::vector<uint8_t> payload;
    template <typename T>
    T As() const {
        T v{};
        CHECK(payload.size() == sizeof(T));
        std::memcpy(&v, payload.data(), std::min(payload.size(), sizeof(T)));
        return v;
    }
};

template <typename T>
bool Give(Session& session, uint16_t type, const T& payload) {
    Message m;
    m.header = rcax_header(type, sizeof(payload), 0);
    m.payload = reinterpret_cast<const uint8_t*>(&payload);
    return session.OnMessage(m);
}

RcaxHello Hello() {
    RcaxHello hello{};
    hello.protocol_version = 1;
    hello.pid = 42;
    std::strcpy(hello.client_name, "AXRB");
    std::strcpy(hello.application_name, "com.example.game");
    hello.transfers = RCAX_TRANSFER_MACH_PORT | RCAX_TRANSFER_SURFACE_ID;
    return hello;
}

RcaxSwapchainRegister Chain(uint32_t id, uint32_t images = 3) {
    RcaxSwapchainRegister r{};
    r.swapchain_id = id;
    r.transfer = RCAX_TRANSFER_SURFACE_ID;
    r.format = RCAX_FORMAT_BGRA8_UNORM;
    r.width = 2000;
    r.height = 1000;
    r.image_count = images;
    for (uint32_t i = 0; i < images && i < RCAX_MAX_SWAPCHAIN_IMAGES; i++) r.surface_id[i] = id * 100 + i;
    return r;
}

// Both eyes side by side in one image.
RcaxFrameSubmit Submit(uint64_t id, uint32_t chain, uint32_t image) {
    RcaxFrameSubmit f{};
    f.frame_id = id;
    f.head.orientation[3] = 1;
    for (int eye = 0; eye < 2; eye++) {
        auto& e = f.eye[eye];
        e.swapchain_id = chain;
        e.image_index = image;
        e.x = eye * 1000;
        e.width = 1000;
        e.height = 1000;
        e.pose.orientation[3] = 1;
        e.pose.position[0] = eye ? 0.032f : -0.032f;
        e.fov = {-0.8f, 0.7f, 0.75f, -0.85f};
    }
    return f;
}

// A session with everything it sends.
struct Bench {
    FakeImporter importer;
    std::vector<Sent> sent;
    std::vector<RcaxHapticEvent> haptics;
    Session session{&importer,
                    [this](uint16_t type, const void* payload, uint32_t size) {
                        const auto* p = static_cast<const uint8_t*>(payload);
                        sent.push_back({type, std::vector<uint8_t>(p, p + size)});
                    },
                    [this](const RcaxHapticEvent& e) { haptics.push_back(e); }};

    Bench() {
        session.now = [] { return int64_t(777); };
    }
    void Connect(uint64_t token = 0x1234) {
        session.Open(token);
        CHECK(Give(session, RCAX_MSG_HELLO, Hello()));
    }
    std::vector<Sent> Take() { return std::exchange(sent, {}); }
    // frame id -> how it was released, in what was sent since the last Take.
    std::map<uint64_t, uint32_t> Releases() {
        std::map<uint64_t, uint32_t> out;
        for (const auto& s : Take())
            if (s.type == RCAX_MSG_FRAME_RELEASE) {
                const auto r = s.As<RcaxFrameRelease>();
                CHECK(!out.count(r.frame_id));
                CHECK(r.release_time_ns == 777);
                out[r.frame_id] = r.result;
            }
        return out;
    }
};

void TestWire() {
    std::vector<uint8_t> bytes;
    const RcaxHello hello = Hello();
    const RcaxSessionState state{1, 0};
    AppendMessage(bytes, RCAX_MSG_HELLO, &hello, sizeof(hello), 0);
    const uint8_t unknown[5] = {1, 2, 3, 4, 5};
    AppendMessage(bytes, 0x0999, unknown, sizeof(unknown), 1);
    // A later version of a message may carry more; what's behind the structure is ignored.
    uint8_t longer[sizeof(state) + 12] = {};
    std::memcpy(longer, &state, sizeof(state));
    AppendMessage(bytes, RCAX_MSG_SESSION_STATE, longer, sizeof(longer), 2);
    AppendMessage(bytes, RCAX_MSG_BYE, nullptr, 0, 3);
    CHECK(bytes[0] == 0x58 && bytes[1] == 0x41 && bytes[2] == 0x43 && bytes[3] == 0x52);

    // However the stream is cut, the same messages come out.
    for (const size_t cut : {size_t(1), size_t(7), size_t(16), size_t(200), bytes.size()}) {
        MessageReader reader;
        std::vector<uint16_t> types;
        std::vector<uint32_t> sequences;
        for (size_t at = 0; at < bytes.size(); at += cut) {
            reader.Append(bytes.data() + at, std::min(cut, bytes.size() - at));
            Message m;
            while (reader.Next(m) == MessageReader::Result::Message) {
                types.push_back(m.header.type);
                sequences.push_back(m.header.sequence);
                if (m.header.type == RCAX_MSG_HELLO) CHECK(m.As<RcaxHello>().pid == 42);
                if (m.header.type == RCAX_MSG_SESSION_STATE) CHECK(m.As<RcaxSessionState>().running == 1);
            }
        }
        CHECK((types == std::vector<uint16_t>{RCAX_MSG_HELLO, RCAX_MSG_SESSION_STATE, RCAX_MSG_BYE}));
        CHECK((sequences == std::vector<uint32_t>{0, 2, 3}));
    }

    const auto fails = [](RcaxHeader header) {
        MessageReader reader;
        reader.Append(&header, sizeof(header));
        Message m;
        CHECK(reader.Next(m) == MessageReader::Result::Error);
        CHECK(reader.Next(m) == MessageReader::Result::Error);  // and stays there
        return reader.Error();
    };
    RcaxHeader h = rcax_header(RCAX_MSG_HELLO, sizeof(RcaxHello), 0);
    h.magic ^= 1;
    CHECK(fails(h) == RCAX_ERROR_BAD_MESSAGE);
    h = rcax_header(RCAX_MSG_HELLO, sizeof(RcaxHello), 0);
    h.version = 2;
    CHECK(fails(h) == RCAX_ERROR_VERSION);
    CHECK(fails(rcax_header(RCAX_MSG_HELLO, RCAX_MAX_PAYLOAD + 1, 0)) == RCAX_ERROR_BAD_MESSAGE);
    CHECK(fails(rcax_header(0x0999, 0xFFFFFFFFu, 0)) == RCAX_ERROR_BAD_MESSAGE);  // also of an unknown type
    CHECK(fails(rcax_header(RCAX_MSG_FRAME_SUBMIT, sizeof(RcaxFrameSubmit) - 1, 0)) == RCAX_ERROR_BAD_MESSAGE);
}

void TestHandshake() {
    {
        Bench b;
        RcaxConfig config{};
        config.eye_width = 1234;
        b.session.SetConfig(config);
        CHECK(b.sent.empty());  // nobody there
        b.session.Open(99);
        CHECK(!b.session.Client().connected);
        CHECK(b.sent.empty());  // the client speaks first
        CHECK(Give(b.session, RCAX_MSG_HELLO, Hello()));
        const auto sent = b.Take();
        CHECK(sent.size() == 1 && sent[0].type == RCAX_MSG_CONFIG);
        const auto c = sent[0].As<RcaxConfig>();
        CHECK(c.eye_width == 1234 && c.session_token == 99 && c.protocol_version == 1);
        CHECK(std::string(c.mach_service) == "app.rincast.test" && c.formats == b.importer.Formats());
        CHECK(b.session.Client().connected && b.session.Client().application == "com.example.game");

        // Only a change is told.
        b.session.SetConfig(config);
        CHECK(b.sent.empty());
        config.refresh_rate = 120;
        b.session.SetConfig(config);
        CHECK(b.sent.size() == 1 && b.sent[0].As<RcaxConfig>().refresh_rate == 120);
    }
    const auto error = [](Bench& b) {
        const auto sent = b.Take();
        CHECK(!sent.empty() && sent.back().type == RCAX_MSG_ERROR);
        return sent.empty() ? 0u : sent.back().As<RcaxError>().code;
    };
    {
        Bench b;
        b.session.Open(1);
        CHECK(!Give(b.session, RCAX_MSG_FRAME_SUBMIT, Submit(1, 1, 0)));
        CHECK(error(b) == RCAX_ERROR_STATE);
    }
    {
        Bench b;
        b.Connect();
        CHECK(!Give(b.session, RCAX_MSG_HELLO, Hello()));
        CHECK(error(b) == RCAX_ERROR_STATE);
    }
    {
        Bench b;
        b.session.Open(1);
        auto old = Hello();
        old.protocol_version = 0;
        CHECK(!Give(b.session, RCAX_MSG_HELLO, old));
        CHECK(error(b) == RCAX_ERROR_VERSION);
    }
    {
        Bench b;
        b.Connect();
        CHECK(!Give(b.session, RCAX_MSG_FRAME_RELEASE, RcaxFrameRelease{}));  // the server's message
        CHECK(error(b) == RCAX_ERROR_BAD_MESSAGE);
    }
    {
        // Names come from another process: no terminator, control characters.
        Bench b;
        b.session.Open(1);
        auto hello = Hello();
        std::memset(hello.application_name, 'x', sizeof(hello.application_name));
        hello.application_name[1] = '\n';
        CHECK(Give(b.session, RCAX_MSG_HELLO, hello));
        CHECK(b.session.Client().application == std::string(RCAX_NAME_BYTES - 1, 'x'));
    }
}

void TestSwapchains() {
    Bench b;
    b.Connect(0xABCD);
    b.Take();
    const auto status = [&] {
        const auto sent = b.Take();
        CHECK(sent.size() == 1 && sent[0].type == RCAX_MSG_SWAPCHAIN_STATUS);
        return sent.empty() ? RcaxSwapchainStatus{} : sent[0].As<RcaxSwapchainStatus>();
    };
    const auto registers = [&](const RcaxSwapchainRegister& r) {
        CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_REGISTER, r));
        const auto s = status();
        CHECK(s.swapchain_id == r.swapchain_id);
        return s.result;
    };
    CHECK(registers(Chain(1)) == RCAX_SWAPCHAIN_REGISTERED);
    CHECK(b.importer.lastToken == 0xABCD);
    CHECK(FakeSurface::alive == 3);
    CHECK(registers(Chain(1)) == RCAX_SWAPCHAIN_BAD_ARGUMENT);  // there already
    CHECK(registers(Chain(0)) == RCAX_SWAPCHAIN_BAD_ARGUMENT);
    CHECK(registers(Chain(2, 0)) == RCAX_SWAPCHAIN_BAD_ARGUMENT);
    CHECK(registers(Chain(2, RCAX_MAX_SWAPCHAIN_IMAGES + 1)) == RCAX_SWAPCHAIN_BAD_ARGUMENT);
    auto r = Chain(2);
    r.width = 0;
    CHECK(registers(r) == RCAX_SWAPCHAIN_BAD_ARGUMENT);
    r = Chain(2);
    r.transfer = 3;
    CHECK(registers(r) == RCAX_SWAPCHAIN_BAD_ARGUMENT);
    r = Chain(2);
    r.format = RCAX_FORMAT_RGBA8_UNORM;  // this importer doesn't take it
    CHECK(registers(r) == RCAX_SWAPCHAIN_BAD_FORMAT);
    r.format = 77;
    CHECK(registers(r) == RCAX_SWAPCHAIN_BAD_FORMAT);
    r = Chain(2);
    r.surface_id[2] = 0;
    CHECK(registers(r) == RCAX_SWAPCHAIN_BAD_SURFACE);
    CHECK(FakeSurface::alive == 3);  // nothing kept of it
    CHECK(registers(Chain(2, 1)) == RCAX_SWAPCHAIN_REGISTERED);

    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_UNREGISTER, RcaxSwapchainUnregister{7, 0}));
    CHECK(status().result == RCAX_SWAPCHAIN_BAD_ARGUMENT);
    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_UNREGISTER, RcaxSwapchainUnregister{2, 0}));
    CHECK(status().result == RCAX_SWAPCHAIN_UNREGISTERED);
    CHECK(registers(Chain(2)) == RCAX_SWAPCHAIN_REGISTERED);  // the id is free again
    b.session.Close();
    CHECK(FakeSurface::alive == 0);
}

void TestFrames() {
    Bench b;
    b.Connect();
    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_REGISTER, Chain(1)));
    b.Take();
    const auto submit = [&](const RcaxFrameSubmit& f) { CHECK(Give(b.session, RCAX_MSG_FRAME_SUBMIT, f)); };

    // Nobody takes frames (no headset): back at once.
    submit(Submit(1, 1, 0));
    CHECK((b.Releases() == std::map<uint64_t, uint32_t>{{1, RCAX_FRAME_DROPPED}}));
    CHECK(b.session.Client().running);
    Frame frame;
    CHECK(!b.session.TakeFrame(frame) && !b.session.WaitFrame(0));

    // A newer one replaces the one waiting.
    b.session.AddConsumer();
    submit(Submit(2, 1, 0));
    CHECK(b.Releases().empty());
    submit(Submit(3, 1, 1));
    submit(Submit(4, 1, 2));
    CHECK((b.Releases() == std::map<uint64_t, uint32_t>{{2, RCAX_FRAME_DROPPED}, {3, RCAX_FRAME_DROPPED}}));
    CHECK(b.session.WaitFrame(0));
    CHECK(b.session.TakeFrame(frame));
    CHECK(frame.submit.frame_id == 4 && frame.replaced == 2 && frame.format[1] == RCAX_FORMAT_BGRA8_UNORM);
    CHECK(static_cast<FakeSurface&>(*frame.image[0]).id == 102 && frame.image[0] == frame.image[1]);
    CHECK(b.Releases().empty());  // not before the GPU is done
    Frame second;
    CHECK(!b.session.TakeFrame(second));

    // While one is read the next one waits, and is taken with nothing replaced.
    submit(Submit(5, 1, 0));
    CHECK(b.session.TakeFrame(second) && second.replaced == 0);
    b.session.Release(second, RCAX_FRAME_ENCODED);
    b.session.Release(frame, RCAX_FRAME_ENCODED);
    CHECK((b.Releases() == std::map<uint64_t, uint32_t>{{4, RCAX_FRAME_ENCODED}, {5, RCAX_FRAME_ENCODED}}));
    b.session.Release(frame, RCAX_FRAME_ENCODED);  // once only
    CHECK(b.Releases().empty());

    // What doesn't exist, or isn't a view.
    std::vector<RcaxFrameSubmit> bad(9, Submit(0, 1, 0));
    bad[0].eye[1].swapchain_id = 9;
    bad[1].eye[0].image_index = 3;
    bad[2].eye[1].x = 1001;
    bad[3].eye[0].y = -1;
    bad[4].eye[0].height = 0;
    bad[5].eye[0].width = 0xFFFFFFFFu;
    bad[6].eye[1].pose.orientation[0] = std::numeric_limits<float>::quiet_NaN();
    bad[7].eye[0].fov.left = 0.8f;
    bad[8].head.orientation[3] = 0;
    submit(Submit(9, 1, 0));
    for (size_t i = 0; i < bad.size(); i++) {
        bad[i].frame_id = 10 + i;
        submit(bad[i]);
    }
    const auto releases = b.Releases();
    CHECK(releases.size() == bad.size());
    for (const auto& [id, result] : releases) CHECK(id >= 10 && result == RCAX_FRAME_INVALID);
    CHECK(b.session.TakeFrame(frame) && frame.submit.frame_id == 9);  // they didn't replace the good one

    // The stream ends: what waits is dropped, what is read is still released.
    submit(Submit(20, 1, 1));
    // Not as long as another one takes frames, whichever of the two came first.
    b.session.AddConsumer();
    b.session.RemoveConsumer();
    CHECK(b.Releases().empty() && b.session.WaitFrame(0));
    b.session.RemoveConsumer();
    CHECK((b.Releases() == std::map<uint64_t, uint32_t>{{20, RCAX_FRAME_DROPPED}}));
    b.session.Release(frame, RCAX_FRAME_DROPPED);
    CHECK((b.Releases() == std::map<uint64_t, uint32_t>{{9, RCAX_FRAME_DROPPED}}));
}

void TestUnregisterWhileInUse() {
    Bench b;
    b.Connect();
    b.session.AddConsumer();
    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_REGISTER, Chain(1)));
    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_REGISTER, Chain(2)));
    CHECK(Give(b.session, RCAX_MSG_FRAME_SUBMIT, Submit(1, 1, 0)));
    Frame reading;
    CHECK(b.session.TakeFrame(reading));
    // The pending frame's right eye comes from the same swapchain.
    auto mixed = Submit(2, 2, 0);
    mixed.eye[1].swapchain_id = 1;
    CHECK(Give(b.session, RCAX_MSG_FRAME_SUBMIT, mixed));
    b.Take();

    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_UNREGISTER, RcaxSwapchainUnregister{1, 0}));
    CHECK((b.Releases() == std::map<uint64_t, uint32_t>{{2, RCAX_FRAME_DROPPED}}));  // no status yet
    // Going away: no new frames from it, and its id isn't free.
    CHECK(Give(b.session, RCAX_MSG_FRAME_SUBMIT, Submit(3, 1, 1)));
    CHECK((b.Releases() == std::map<uint64_t, uint32_t>{{3, RCAX_FRAME_INVALID}}));
    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_REGISTER, Chain(1)));
    CHECK(b.Take().at(0).As<RcaxSwapchainStatus>().result == RCAX_SWAPCHAIN_BAD_ARGUMENT);

    b.session.Release(reading, RCAX_FRAME_ENCODED);
    const auto sent = b.Take();
    CHECK(sent.size() == 2 && sent[0].type == RCAX_MSG_FRAME_RELEASE && sent[1].type == RCAX_MSG_SWAPCHAIN_STATUS);
    CHECK(sent.size() == 2 && sent[1].As<RcaxSwapchainStatus>().result == RCAX_SWAPCHAIN_UNREGISTERED);
    CHECK(FakeSurface::alive == 3);  // the other swapchain's
}

void TestReconnect() {
    Bench b;
    b.Connect(1);
    b.session.AddConsumer();
    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_REGISTER, Chain(1)));
    CHECK(Give(b.session, RCAX_MSG_FRAME_SUBMIT, Submit(1, 1, 0)));
    Frame old;
    CHECK(b.session.TakeFrame(old));
    CHECK(Give(b.session, RCAX_MSG_FRAME_SUBMIT, Submit(2, 1, 1)));
    b.Take();
    b.session.Close();
    CHECK(!b.session.Client().connected && !b.session.WaitFrame(0));
    CHECK(FakeSurface::alive == 1);  // the GPU still reads that one
    // The next client, with the same ids: the old frame must not count for it.
    b.Connect(2);
    CHECK(Give(b.session, RCAX_MSG_SWAPCHAIN_REGISTER, Chain(1)));
    CHECK(Give(b.session, RCAX_MSG_FRAME_SUBMIT, Submit(1, 1, 0)));
    b.Take();
    b.session.Release(old, RCAX_FRAME_ENCODED);
    CHECK(b.Releases().empty());
    CHECK(FakeSurface::alive == 3);
    Frame frame;
    CHECK(b.session.TakeFrame(frame));
    b.session.Release(frame, RCAX_FRAME_ENCODED);
    CHECK((b.Releases() == std::map<uint64_t, uint32_t>{{1, RCAX_FRAME_ENCODED}}));
}

void TestStateAndHaptics() {
    Bench b;
    b.Connect();
    b.Take();
    CHECK(Give(b.session, RCAX_MSG_SESSION_STATE, RcaxSessionState{1, 0}) && b.session.Client().running);
    CHECK(Give(b.session, RCAX_MSG_SESSION_STATE, RcaxSessionState{0, 0}) && !b.session.Client().running);
    CHECK(Give(b.session, RCAX_MSG_HAPTIC_EVENT, RcaxHapticEvent{RCAX_RIGHT, 1.7f, 160, 0, 20'000'000}));
    CHECK(b.haptics.size() == 1 && b.haptics[0].amplitude == 1 && b.haptics[0].duration_ns == 20'000'000);
    CHECK(Give(b.session, RCAX_MSG_HAPTIC_EVENT, RcaxHapticEvent{2, 1, 0, 0, 0}));  // no such hand
    CHECK(Give(b.session, RCAX_MSG_HAPTIC_EVENT, RcaxHapticEvent{0, std::numeric_limits<float>::quiet_NaN(), 0, 0, 0}));
    CHECK(b.haptics.size() == 1);
    Message bye;
    bye.header = rcax_header(RCAX_MSG_BYE, 0, 0);
    CHECK(!b.session.OnMessage(bye));
    CHECK(b.sent.empty());
}

// The stream's thread waits while the bridge's thread submits: every frame is released once.
void TestThreads() {
    std::mutex mutex;
    std::map<uint64_t, int> released;
    FakeImporter importer;
    Session session(
        &importer,
        [&](uint16_t type, const void* payload, uint32_t) {
            if (type != RCAX_MSG_FRAME_RELEASE) return;
            RcaxFrameRelease r;
            std::memcpy(&r, payload, sizeof(r));
            std::lock_guard lock(mutex);
            released[r.frame_id]++;
        },
        nullptr);
    session.Open(1);
    Give(session, RCAX_MSG_HELLO, Hello());
    Give(session, RCAX_MSG_SWAPCHAIN_REGISTER, Chain(1));
    session.AddConsumer();
    std::atomic<bool> done{false};
    uint32_t taken = 0, replaced = 0;
    std::thread stream([&] {
        while (!done || session.WaitFrame(0)) {
            Frame f;
            if (!session.WaitFrame(5) || !session.TakeFrame(f)) continue;
            taken++;
            replaced += f.replaced;
            session.Release(f, RCAX_FRAME_ENCODED);
        }
    });
    constexpr uint64_t kFrames = 5000;
    for (uint64_t i = 1; i <= kFrames; i++) Give(session, RCAX_MSG_FRAME_SUBMIT, Submit(i, 1, uint32_t(i % 3)));
    done = true;
    stream.join();
    CHECK(released.size() == kFrames);
    for (const auto& [id, times] : released) CHECK(times == 1);
    CHECK(taken + replaced == kFrames);
}

// ---- tracking ----

constexpr float kPi = 3.14159265f;

rcvr::TrackingSnapshot Sample(uint64_t headsetNs, int64_t displayNs) {
    rcvr::TrackingSnapshot s{};
    s.receivedPcNs = displayNs - 40'000'000;
    s.targetDisplayPcNs = displayNs;
    s.headsetTargetNs = headsetNs;
    s.flags = rc::kTrackHmdValid;
    s.hmd.orientation[3] = 1;
    for (auto& c : s.controllers) c.pose.orientation[3] = c.aim.orientation[3] = 1;
    return s;
}

const rcvr::HandSnapshot kNoHands[2]{};

void Yaw(float q[4], float degrees) {
    q[0] = q[2] = 0;
    q[1] = std::sin(degrees * kPi / 360);
    q[3] = std::cos(degrees * kPi / 360);
}

void TestTrackingBasics() {
    Tracker tracker;
    auto s = Sample(1000, 50'000'000);
    s.hmd.position[1] = 1.7f;
    s.hmd.linearVelocity[0] = 0.5f;
    s.battery[0] = {0.8f, rc::kBatteryValid | rc::kBatteryChargingKnown | rc::kBatteryCharging};
    s.battery[2] = {0.25f, rc::kBatteryValid | rc::kBatteryChargingKnown};
    auto& right = s.controllers[1];
    right.flags = rc::kCtrlConnected | rc::kCtrlPoseValid;
    right.buttons = rc::kBtnA | rc::kTouchB | rc::kBtnX | rc::kTouchTrigger | rc::kBtnMenu;  // X isn't on the right
    right.trigger = 0.5f;
    right.grip = 2;
    right.thumbstick[1] = -0.25f;
    right.pose.position[0] = 0.3f;
    right.aimValid = 1;
    right.aim.position[2] = -0.1f;
    right.aim.position[0] = 0.3f;
    right.pose.angularVelocity[1] = 2;
    const Timing timing{1'000'000'000, s.receivedPcNs, 0, 0};
    const auto t = tracker.Convert(s, kNoHands, timing);
    CHECK(t.sample_id == 1 && t.sample_time_ns == 1'050'000'000 && t.recenter_epoch == 1);
    CHECK(t.predicted_display_time_ns == t.sample_time_ns && t.display_period_ns == 0);
    CHECK(t.flags == (RCAX_TRACKING_USER_PRESENT | RCAX_TRACKING_HMD_CHARGING));
    CHECK_NEAR(t.battery, 0.8, 1e-6);
    CHECK(t.hmd.flags == 0x3F);
    CHECK_NEAR(t.hmd.pose.position[1], 1.7, 1e-6);
    CHECK_NEAR(t.hmd.linear_velocity[0], 0.5, 1e-6);
    CHECK(t.controller[0].flags == 0 && t.controller[0].battery < 0);
    const auto& c = t.controller[1];
    CHECK(c.flags == RCAX_CONTROLLER_ACTIVE);
    CHECK(c.buttons == (RCAX_BUTTON_PRIMARY | RCAX_BUTTON_MENU));
    CHECK((c.touches & RCAX_BUTTON_SECONDARY) && (c.touches & RCAX_BUTTON_TRIGGER) && (c.touches & RCAX_BUTTON_PRIMARY));
    CHECK_NEAR(c.battery, 0.25, 1e-6);
    CHECK_NEAR(c.squeeze, 1, 0);
    CHECK_NEAR(c.thumbstick[1], -0.25, 0);
    CHECK_NEAR(c.aim.pose.position[2], -0.1, 1e-6);
    // Turning left (+Y) at 2 rad/s moves what is 10 cm ahead to the left, at 20 cm/s.
    CHECK_NEAR(c.aim.linear_velocity[0], -0.2, 1e-5);
    CHECK(t.hand[0].flags == 0 && t.hand[1].flags == 0);

    // Tracking lost: the head stays where it was, as a guess, and the headset on it.
    s.flags = 0;
    s.hmd = {};
    s.hmd.orientation[3] = 1;
    const auto lost = tracker.Convert(s, kNoHands, timing);
    CHECK(lost.hmd.flags == (RCAX_POSE_ORIENTATION_VALID | RCAX_POSE_POSITION_VALID));
    CHECK_NEAR(lost.hmd.pose.position[1], 1.7, 1e-6);
    CHECK(lost.flags & RCAX_TRACKING_USER_PRESENT);

    // The headset is gone, and the next one hasn't been anywhere yet.
    const auto idle = tracker.Idle(5);
    CHECK(idle.sample_id == 3 && idle.flags == 0 && idle.hmd.flags == 0 && idle.controller[1].flags == 0 && idle.battery < 0);
    CHECK(!(tracker.Convert(s, kNoHands, timing).flags & RCAX_TRACKING_USER_PRESENT));
}

void TestDisplayTimes() {
    // 90 Hz; the rhythm is 3 ms off the headset's times, and those drift through all of it.
    Tracker tracker;
    const int64_t period = 11'111'111;
    int64_t last = 0, target = 1'000'000'000;
    double worst = 0;
    for (int i = 0; i < 5000; i++) {
        Timing timing{7'000'000'000, target - 40'000'000, 3'000'000, period};
        const auto t = tracker.Convert(Sample(uint64_t(i), target), kNoHands, timing);
        CHECK(t.display_period_ns == period);
        CHECK((t.predicted_display_time_ns - 7'003'000'000) % period == 0);  // on the rhythm
        CHECK(t.predicted_display_time_ns > last);                          // and always a later one
        worst = std::max(worst, double(std::llabs(t.predicted_display_time_ns - t.sample_time_ns)) / double(period));
        last = t.predicted_display_time_ns;
        target += period + 5'000;
        if (g_failures > 20) return;
    }
    CHECK(worst < 0.8);
}

void TestRecenter() {
    Tracker tracker;
    const Timing timing{};
    auto s = Sample(500, 1'000'000);
    s.hmd.position[0] = 2;
    s.hmd.position[1] = 1.6f;
    s.hmd.position[2] = -1;
    Yaw(s.hmd.orientation, 90);  // looking along -X
    s.hmd.linearVelocity[0] = -1;
    s.controllers[0].flags = rc::kCtrlConnected | rc::kCtrlPoseValid;
    s.controllers[0].pose.position[0] = 1.5f;  // half a metre ahead of the head
    s.controllers[0].pose.position[1] = 1.2f;
    s.controllers[0].pose.position[2] = -1;
    const auto before = tracker.Convert(s, kNoHands, timing);
    CHECK_NEAR(before.hmd.pose.position[0], 2, 1e-6);

    tracker.Recenter();
    const auto after = tracker.Convert(s, kNoHands, timing);
    CHECK(after.recenter_epoch == before.recenter_epoch + 1);
    CHECK_NEAR(after.hmd.pose.position[0], 0, 1e-5);
    CHECK_NEAR(after.hmd.pose.position[1], 1.6, 1e-5);  // the floor stays the floor
    CHECK_NEAR(after.hmd.pose.position[2], 0, 1e-5);
    CHECK_NEAR(std::fabs(after.hmd.pose.orientation[3]), 1, 1e-5);
    CHECK_NEAR(after.hmd.linear_velocity[2], -1, 1e-5);
    CHECK_NEAR(after.controller[0].grip.pose.position[0], 0, 1e-5);
    CHECK_NEAR(after.controller[0].grip.pose.position[2], -0.5, 1e-5);
    CHECK(tracker.Convert(s, kNoHands, timing).recenter_epoch == after.recenter_epoch);

    // Frames of either epoch come back to where the head was for the headset.
    for (const auto* t : {&before, &after}) {
        RcaxFrameSubmit f = Submit(1, 1, 0);
        f.tracking_sample_id = t->sample_id;
        f.recenter_epoch = t->recenter_epoch;
        f.head = t->hmd.pose;
        for (int eye = 0; eye < 2; eye++) {
            // The eyes 32 mm either side of the head, in its own axes.
            rc::hand_detail::V side = rc::hand_detail::Rotate(
                {f.head.orientation[0], f.head.orientation[1], f.head.orientation[2], f.head.orientation[3]}, {eye ? 0.032f : -0.032f, 0, 0});
            f.eye[eye].pose = f.head;
            f.eye[eye].pose.position[0] += side.x;
            f.eye[eye].pose.position[1] += side.y;
            f.eye[eye].pose.position[2] += side.z;
        }
        const RenderView v = tracker.Locate(f);
        CHECK(v.headsetTargetNs == 500);
        CHECK_NEAR(v.head.position[0], 2, 1e-4);
        CHECK_NEAR(v.head.position[1], 1.6, 1e-4);
        CHECK_NEAR(v.head.position[2], -1, 1e-4);
        CHECK_NEAR(std::fabs(v.head.orientation[1] * s.hmd.orientation[1] + v.head.orientation[3] * s.hmd.orientation[3]), 1, 1e-5);
        CHECK_NEAR(v.ipd, 0.064, 1e-4);
    }

    // Looking straight down, ahead is where the top of the head points.
    Tracker down;
    auto d = Sample(1, 1);
    d.hmd.orientation[0] = -std::sin(kPi / 4);
    d.hmd.orientation[3] = std::cos(kPi / 4);
    down.Recenter();
    const auto t = down.Convert(d, kNoHands, timing);
    CHECK_NEAR(t.hmd.pose.orientation[1], 0, 1e-4);
    CHECK_NEAR(t.hmd.pose.orientation[0], -std::sin(kPi / 4), 1e-4);
}

void TestLocate() {
    Tracker tracker;
    tracker.SetIpd(0.066f);
    for (int i = 0; i < 700; i++) tracker.Convert(Sample(uint64_t(10'000 + i), int64_t(i) * 11'000'000), kNoHands, Timing{});
    auto f = Submit(1, 1, 0);
    // A sample the client names.
    f.tracking_sample_id = 650;
    CHECK(tracker.Locate(f).headsetTargetNs == 10'649);
    // One that isn't kept any more, or no name: the one for the time next to the frame's.
    f.predicted_display_time_ns = 600 * int64_t(11'000'000) + 5'000'000;
    for (const uint64_t id : {uint64_t(0), uint64_t(3), uint64_t(99'999)}) {
        f.tracking_sample_id = id;
        CHECK(tracker.Locate(f).headsetTargetNs == 10'600);
    }
    const auto v = tracker.Locate(f);
    CHECK_NEAR(v.fovTan[0][0], std::tan(0.8), 1e-5);
    CHECK_NEAR(v.fovTan[0][1], std::tan(0.7), 1e-5);
    CHECK_NEAR(v.fovTan[1][2], std::tan(0.75), 1e-5);
    CHECK_NEAR(v.fovTan[1][3], std::tan(0.85), 1e-5);
    // One picture for both eyes: the headset's own distance.
    f.eye[1].pose = f.eye[0].pose;
    CHECK_NEAR(tracker.Locate(f).ipd, 0.066, 1e-6);
    // Eyes turned outwards: the head is between them.
    f = Submit(1, 1, 0);
    Yaw(f.eye[0].pose.orientation, 10);
    Yaw(f.eye[1].pose.orientation, -10);
    for (float& q : f.eye[1].pose.orientation) q = -q;  // the same rotation
    CHECK_NEAR(std::fabs(tracker.Locate(f).head.orientation[3]), 1, 1e-6);
    // Before any sample there is nothing to name.
    CHECK(Tracker{}.Locate(f).headsetTargetNs == 0);
}

void TestHands() {
    for (int hand = 0; hand < 2; hand++) {
        // A hand somewhere, every finger bent a little.
        rc::Pose joints[rc::kHandJointCount];
        const rc::hand_detail::Q turned = rc::hand_detail::Mul(rc::hand_detail::Ry(35), rc::hand_detail::Rx(-20));
        for (int i = 0; i < rc::kHandJointCount; i++) {
            const int finger = i < 2 ? 0 : i < 6 ? 1 : (i - 6) / 5 + 2, joint = i < 2 ? i : i < 6 ? i - 2 : (i - 6) % 5;
            const auto offset = rc::hand_detail::Rotate(turned, {float(finger) * 0.02f - 0.05f, -0.004f * float(joint), i == 1 ? 0.06f : -0.025f * float(joint)});
            joints[i] = rc::hand_detail::Make(rc::hand_detail::Mul(turned, rc::hand_detail::Rx(-8.f * float(joint))),
                                              {0.2f + offset.x, 1.1f + offset.y, -0.4f + offset.z});
        }
        joints[0].orientation[0] = turned.x, joints[0].orientation[1] = turned.y;
        joints[0].orientation[2] = turned.z, joints[0].orientation[3] = turned.w;
        rc::Pose bones[rc::kHandBoneCount];
        rc::HandJointsToBones(hand, joints, bones);
        const rc::Pose device = rc::HandDevicePose(hand, joints[0]);

        auto s = Sample(1, 1'000'000'000);
        auto& c = s.controllers[hand];
        c.flags = rc::kCtrlConnected | rc::kCtrlPoseValid | rc::kCtrlHandTracked;
        c.trigger = 0.9f;
        std::memcpy(c.pose.orientation, device.orientation, sizeof(device.orientation));
        std::memcpy(c.pose.position, device.position, sizeof(device.position));
        rcvr::HandSnapshot hands[2]{};
        hands[hand].receivedPcNs = s.receivedPcNs - 10'000'000;
        for (int i = 0; i < rc::kHandBoneCount; i++) {
            std::memcpy(hands[hand].bones[i].orientation, bones[i].orientation, sizeof(bones[i].orientation));
            std::memcpy(hands[hand].bones[i].position, bones[i].position, sizeof(bones[i].position));
        }
        Tracker tracker;
        Timing timing{0, s.receivedPcNs, 0, 0};
        const auto t = tracker.Convert(s, hands, timing);
        CHECK(t.hand[hand].flags == RCAX_HAND_ACTIVE && t.hand[1 - hand].flags == 0);
        for (int i = 0; i < rc::kHandJointCount; i++) {
            const auto& j = t.hand[hand].joints[i];
            float dot = 0;
            for (int k = 0; k < 4; k++) dot += j.pose.orientation[k] * joints[i].orientation[k];
            CHECK_NEAR(std::fabs(dot), 1, 1e-4);
            for (int k = 0; k < 3; k++) CHECK_NEAR(j.pose.position[k], joints[i].position[k], 1e-4);
            CHECK(j.radius > 0.004f && j.radius < 0.03f);
        }
        // The grip is in the palm: its X axis runs through the hand, out of the back on the right.
        const auto& grip = t.controller[hand].grip.pose;
        for (int k = 0; k < 3; k++) CHECK_NEAR(grip.position[k], joints[0].position[k], 1e-4);
        const auto x = rc::hand_detail::Rotate({grip.orientation[0], grip.orientation[1], grip.orientation[2], grip.orientation[3]}, {1, 0, 0});
        const auto back = rc::hand_detail::Rotate(turned, {0, 1, 0});
        CHECK_NEAR(x.x * back.x + x.y * back.y + x.z * back.z, hand == 0 ? -1 : 1, 1e-4);
        CHECK_NEAR(t.controller[hand].trigger, 0.9, 1e-6);

        // Bones from a while ago: the hand is gone, and with it what it held.
        timing.nowNs += 1'000'000'000;
        const auto late = tracker.Convert(s, hands, timing);
        CHECK(late.hand[hand].flags == 0 && late.controller[hand].flags == 0);
    }
}

void TestConfig() {
    rcvr::DisplayConfig d{};
    const auto fallback = BuildConfig(d, "", false);
    CHECK(!(fallback.flags & RCAX_CONFIG_HEADSET_CONNECTED));
    CHECK(fallback.eye_width > 1000 && fallback.refresh_rate == 90 && fallback.fov[0].left < 0 && fallback.fov[0].right > 0);
    d.eyeWidth = 1920;
    d.eyeHeight = 1984;
    d.refreshRate = 120;
    d.ipd = 0.068f;
    const float tan[2][4] = {{1.2f, 0.8f, 0.9f, 1.1f}, {0.8f, 1.2f, 0.9f, 1.1f}};
    std::memcpy(d.fovTan, tan, sizeof(tan));
    const auto c = BuildConfig(d, "Quest 3", true);
    CHECK((c.flags & RCAX_CONFIG_HEADSET_CONNECTED) && (c.flags & RCAX_CONFIG_HAND_TRACKING));
    CHECK(c.eye_width == 1920 && c.eye_height == 1984 && c.refresh_rate == 120 && c.headset_model == RCAX_HEADSET_QUEST_3);
    CHECK(std::string(c.headset_name) == "Meta Quest 3");
    CHECK_NEAR(std::tan(c.fov[0].left), -1.2, 1e-5);
    CHECK_NEAR(std::tan(c.fov[1].right), 1.2, 1e-5);
    CHECK_NEAR(std::tan(c.fov[1].down), -1.1, 1e-5);
    CHECK_NEAR(c.eye_in_head[0].position[0], -0.034, 1e-6);
    CHECK_NEAR(c.eye_in_head[1].position[0], 0.034, 1e-6);
    CHECK(c.eye_in_head[1].orientation[3] == 1);
    CHECK(HeadsetModel("Quest 3S") == RCAX_HEADSET_QUEST_3S && HeadsetModel("Quest 2") == RCAX_HEADSET_QUEST_2);
    CHECK(HeadsetModel("Quest Pro") == RCAX_HEADSET_QUEST_PRO && HeadsetModel("PICO 4 Ultra") == RCAX_HEADSET_PICO_4_ULTRA);
    CHECK(HeadsetModel("PICO 4") == RCAX_HEADSET_PICO_4 && HeadsetModel("PICO Neo 3") == RCAX_HEADSET_PICO_NEO3);
    CHECK(HeadsetModel("Simulator") == RCAX_HEADSET_UNKNOWN);
    CHECK(!(BuildConfig(d, "PICO Neo 3", true).flags & RCAX_CONFIG_HAND_TRACKING));
}

void TestTrackingFile() {
    static RcaxTrackingShm shm{};
    RcaxTrackingState state{}, read{};
    CHECK(!rcax_tracking_read(&shm, &read));
    shm.magic = RCAX_MAGIC;
    shm.version = RCAX_VERSION;
    shm.size = sizeof(shm);
    CHECK(!rcax_tracking_read(&shm, &read));  // nothing written yet
    // A reader never sees half of a write.
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (uint64_t i = 1; !stop; i++) {
            state.sample_id = i;
            state.sample_time_ns = int64_t(i);
            state.hand[1].joints[25].radius = float(i % 1000);
            rcax_tracking_write(&shm, &state);
            if (i % 64 == 0) std::this_thread::yield();
        }
    });
    int got = 0;
    const int64_t end = rc::NowNs() + 200'000'000;
    while (rc::NowNs() < end) {
        if (!rcax_tracking_read(&shm, &read)) continue;
        got++;
        if (read.sample_time_ns != int64_t(read.sample_id) || read.hand[1].joints[25].radius != float(read.sample_id % 1000)) {
            CHECK(!"torn read");
            break;
        }
    }
    stop = true;
    writer.join();
    CHECK(got > 100);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    TestWire();
    TestHandshake();
    TestSwapchains();
    TestFrames();
    TestUnregisterWhileInUse();
    TestReconnect();
    TestStateAndHaptics();
    TestThreads();
    TestTrackingBasics();
    TestDisplayTimes();
    TestRecenter();
    TestLocate();
    TestHands();
    TestConfig();
    TestTrackingFile();
    std::printf("bridge messages, frames and tracking done\n");
    RunBitstreamTests();
    RunShaderTests();
#ifndef _WIN32
    RunServerTests();
#endif
    std::printf(g_failures ? "%d FAILURES\n" : "ALL AXRB BRIDGE TESTS PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
