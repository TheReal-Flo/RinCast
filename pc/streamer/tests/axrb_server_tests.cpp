// The AXRB bridge over its real socket and tracking file: a client as AXRB is one, in this process.
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "rc/platform.h"
#include "vr/axrb/axrb_server.h"

using namespace rcs::axrb;

namespace {

struct Importer : SurfaceImporter {
    uint32_t Formats() const override { return 1u << RCAX_FORMAT_BGRA8_UNORM; }
    RcaxSwapchainResult Import(const RcaxSwapchainRegister& info, uint64_t, std::vector<std::shared_ptr<Surface>>& images) override {
        for (uint32_t i = 0; i < info.image_count; i++) images.push_back(std::make_shared<Surface>());
        return RCAX_SWAPCHAIN_REGISTERED;
    }
};

struct Received {
    RcaxHeader header{};
    std::vector<uint8_t> payload;
    template <typename T>
    T As() const {
        T v{};
        CHECK(payload.size() >= sizeof(T));
        if (payload.size() >= sizeof(T)) std::memcpy(&v, payload.data(), sizeof(T));
        return v;
    }
};

class Client {
   public:
    explicit Client(const std::string& path) {
        m_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
        connected = connect(m_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    }
    ~Client() { Close(); }
    void Close() {
        if (m_fd >= 0) close(m_fd);
        m_fd = -1;
    }
    void Raw(const void* data, size_t size) { CHECK(write(m_fd, data, size) == ssize_t(size)); }
    template <typename T>
    void Send(uint16_t type, const T& payload) {
        std::vector<uint8_t> bytes;
        AppendMessage(bytes, type, &payload, sizeof(payload), m_sequence++);
        Raw(bytes.data(), bytes.size());
    }
    // The next message; type 0 when the server closed the connection or nothing came in time.
    Received Next(int timeoutMs = 2000) {
        Received r;
        if (!Read(&r.header, sizeof(r.header), timeoutMs)) return {};
        CHECK(r.header.magic == RCAX_MAGIC && r.header.sequence == m_expected++);
        r.payload.resize(r.header.length);
        if (r.header.length && !Read(r.payload.data(), r.payload.size(), timeoutMs)) return {};
        return r;
    }
    // The next one of a type, past others.
    Received Next(RcaxMessageType type) {
        for (int i = 0; i < 1000; i++) {
            Received r = Next();
            if (!r.header.type || r.header.type == type) return r;
        }
        return {};
    }
    bool Closed() {
        char c;
        pollfd p{m_fd, POLLIN, 0};
        return poll(&p, 1, 2000) == 1 && recv(m_fd, &c, 1, 0) <= 0;
    }
    RcaxConfig Hello() {
        RcaxHello hello{};
        hello.protocol_version = 1;
        std::strcpy(hello.application_name, "com.example.game");
        Send(RCAX_MSG_HELLO, hello);
        const auto r = Next();
        CHECK(r.header.type == RCAX_MSG_CONFIG);
        return r.As<RcaxConfig>();
    }
    int Fd() const { return m_fd; }
    bool connected = false;

   private:
    bool Read(void* to, size_t size, int timeoutMs) {
        auto* p = static_cast<uint8_t*>(to);
        while (size) {
            pollfd fd{m_fd, POLLIN, 0};
            if (poll(&fd, 1, timeoutMs) != 1) return false;
            const ssize_t n = recv(m_fd, p, size, 0);
            if (n <= 0) return false;
            p += n;
            size -= size_t(n);
        }
        return true;
    }
    int m_fd = -1;
    uint32_t m_sequence = 0, m_expected = 0;
};

rcvr::DisplayConfig Display() {
    rcvr::DisplayConfig d{};
    d.eyeWidth = 1920;
    d.eyeHeight = 1984;
    d.refreshRate = 90;
    d.ipd = 0.064f;
    for (auto& eye : d.fovTan)
        for (float& t : eye) t = 1;
    return d;
}

rcvr::TrackingSnapshot Tracking(uint64_t n) {
    rcvr::TrackingSnapshot s{};
    s.receivedPcNs = rc::NowNs();
    s.targetDisplayPcNs = s.receivedPcNs + 40'000'000;
    s.headsetTargetNs = 5'000 + n;
    s.flags = rc::kTrackHmdValid;
    s.hmd.orientation[3] = 1;
    s.hmd.position[1] = 1.5f;
    return s;
}

RcaxFrameSubmit Submit(uint64_t id, uint32_t image, const RcaxTrackingState& from) {
    RcaxFrameSubmit f{};
    f.frame_id = id;
    f.tracking_sample_id = from.sample_id;
    f.recenter_epoch = from.recenter_epoch;
    f.predicted_display_time_ns = from.predicted_display_time_ns;
    f.head = from.hmd.pose;
    for (int eye = 0; eye < 2; eye++) {
        auto& e = f.eye[eye];
        e.swapchain_id = 1;
        e.image_index = image;
        e.x = eye * 1920;
        e.width = 1920;
        e.height = 1984;
        e.pose = from.hmd.pose;
        e.pose.position[0] += eye ? 0.032f : -0.032f;
        e.fov = {-0.7f, 0.7f, 0.7f, -0.7f};
    }
    return f;
}

template <typename F>
bool Eventually(F&& f) {
    for (int i = 0; i < 400; i++) {
        if (f()) return true;
        rc::SleepMs(5);
    }
    return false;
}

const std::string kSocket = "/tmp/rincast-axrb-test-" + std::to_string(getpid()) + ".sock";

// A whole session: handshake, tracking, a second of frames through the "GPU", a recenter, haptics.
void TestSession() {
    std::vector<RcaxHapticEvent> haptics;
    std::mutex hapticsMutex;
    Server server(std::make_unique<Importer>(), [&](const RcaxHapticEvent& e) {
        std::lock_guard lock(hapticsMutex);
        haptics.push_back(e);
    });
    CHECK(server.Start({kSocket, ""}));
    struct stat st {};
    CHECK(lstat(kSocket.c_str(), &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    CHECK(lstat(server.TrackingPath().c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);

    Client client(kSocket);
    CHECK(client.connected);
    auto config = client.Hello();
    CHECK(!(config.flags & RCAX_CONFIG_HEADSET_CONNECTED) && (config.flags & RCAX_CONFIG_TRACKING_SHM));
    CHECK(config.session_token != 0);
    CHECK(server.TrackingPath() == config.tracking_path);
    CHECK(Eventually([&] { return server.Frames().Client().connected; }));

    // The tracking file, as the client maps it.
    const int fd = open(config.tracking_path, O_RDONLY);
    const void* map = fd >= 0 ? mmap(nullptr, sizeof(RcaxTrackingShm), PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
    CHECK(map != MAP_FAILED);
    if (map == MAP_FAILED) return;
    const auto* shm = static_cast<const RcaxTrackingShm*>(map);
    RcaxTrackingState state{};

    // A headset connects.
    server.Configure(Display(), "Quest 3");
    server.SetHeadsetConnected(true);
    while (!(config.flags & RCAX_CONFIG_HEADSET_CONNECTED)) {
        const auto r = client.Next(RCAX_MSG_CONFIG);
        if (!r.header.type) break;
        config = r.As<RcaxConfig>();
    }
    CHECK(config.eye_width == 1920 && config.headset_model == RCAX_HEADSET_QUEST_3);
    CHECK(!rcax_tracking_read(shm, &state) || !(state.hmd.flags & RCAX_POSE_POSITION_VALID));
    server.PublishTracking(Tracking(0), rc::NowNs());
    CHECK(rcax_tracking_read(shm, &state) && (state.hmd.flags & RCAX_POSE_POSITION_TRACKED));
    CHECK_NEAR(double(state.predicted_display_time_ns - Server::ClockNs()) / 1e6, 40, 25);

    RcaxSwapchainRegister chain{1, RCAX_TRANSFER_SURFACE_ID, RCAX_FORMAT_BGRA8_UNORM, 3840, 1984, 3, {1, 2, 3}};
    client.Send(RCAX_MSG_SWAPCHAIN_REGISTER, chain);
    CHECK(client.Next(RCAX_MSG_SWAPCHAIN_STATUS).As<RcaxSwapchainStatus>().result == RCAX_SWAPCHAIN_REGISTERED);

    // The stream's side: takes frames, "encodes" each for 3 ms.
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> taken{0}, wrongTarget{0};
    server.Frames().AddConsumer();
    std::thread stream([&] {
        while (!stop) {
            Frame f;
            if (!server.Frames().WaitFrame(20) || !server.Frames().TakeFrame(f)) continue;
            const RenderView view = server.Locate(f);
            // The headset time of the sample the frame was rendered with; the height it was at.
            if (view.headsetTargetNs != 5'000 + f.submit.frame_id || std::fabs(view.head.position[1] - 1.5f) > 1e-4f) wrongTarget++;
            rc::SleepMs(3);
            server.Frames().Release(f, RCAX_FRAME_ENCODED);
            taken++;
        }
    });
    constexpr uint64_t kFrames = 200;
    uint32_t encoded = 0, dropped = 0;
    uint64_t releases = 0;
    double worstMs = 0;
    std::vector<int64_t> submitted(kFrames + 1);
    // Only an image that came back may be used again: three of them, as a real swapchain.
    uint64_t imageOf[3] = {};
    for (uint64_t i = 1; i <= kFrames; i++) {
        if (i == 100) server.Recenter();
        server.PublishTracking(Tracking(i), rc::NowNs());
        CHECK(rcax_tracking_read(shm, &state));
        if (i >= 100) CHECK(state.recenter_epoch == 2);
        int image = -1;
        for (int k = 0; k < 3; k++)
            if (!imageOf[k]) image = k;
        while (image < 0) {
            const auto r = client.Next(RCAX_MSG_FRAME_RELEASE);
            if (!r.header.type) break;
            const auto release = r.As<RcaxFrameRelease>();
            releases++;
            encoded += release.result == RCAX_FRAME_ENCODED;
            dropped += release.result == RCAX_FRAME_DROPPED;
            if (release.result == RCAX_FRAME_ENCODED)
                worstMs = std::max(worstMs, double(release.release_time_ns - submitted[release.frame_id]) / 1e6);
            for (int k = 0; k < 3; k++)
                if (imageOf[k] == release.frame_id) imageOf[k] = 0, image = k;
        }
        CHECK(image >= 0);
        if (image < 0) break;
        imageOf[image] = i;
        submitted[i] = Server::ClockNs();
        client.Send(RCAX_MSG_FRAME_SUBMIT, Submit(i, uint32_t(image), state));
        rc::SleepMs(1);  // faster than the stream takes them
    }
    while (releases < kFrames) {
        const auto r = client.Next(RCAX_MSG_FRAME_RELEASE);
        if (!r.header.type) break;
        const auto release = r.As<RcaxFrameRelease>();
        releases++;
        encoded += release.result == RCAX_FRAME_ENCODED;
        dropped += release.result == RCAX_FRAME_DROPPED;
    }
    stop = true;
    stream.join();
    CHECK(releases == kFrames && encoded + dropped == kFrames);
    CHECK(encoded == taken && encoded > 10 && dropped > 10);
    CHECK(wrongTarget == 0);
    std::printf("bridge: %u of %llu frames taken, %u replaced, released after at most %.1f ms\n", encoded,
                (unsigned long long)kFrames, dropped, worstMs);

    client.Send(RCAX_MSG_HAPTIC_EVENT, RcaxHapticEvent{RCAX_RIGHT, 0.5f, 0, 0, 30'000'000});
    CHECK(Eventually([&] {
        std::lock_guard lock(hapticsMutex);
        return haptics.size() == 1 && haptics[0].hand == RCAX_RIGHT;
    }));

    // The headset goes: told by CONFIG, and nothing is tracked any more.
    server.SetHeadsetConnected(false);
    CHECK(!(client.Next(RCAX_MSG_CONFIG).As<RcaxConfig>().flags & RCAX_CONFIG_HEADSET_CONNECTED));
    CHECK(rcax_tracking_read(shm, &state) && state.hmd.flags == 0);
    server.PublishTracking(Tracking(1), 0);  // one that was still on its way
    CHECK(rcax_tracking_read(shm, &state) && state.hmd.flags == 0);

    // The streamer quits: BYE, and its files are gone.
    const std::string tracking = server.TrackingPath();
    server.Stop();
    CHECK(client.Next().header.type == RCAX_MSG_BYE && client.Closed());
    CHECK(access(kSocket.c_str(), F_OK) != 0 && access(tracking.c_str(), F_OK) != 0);
    munmap(const_cast<void*>(map), sizeof(RcaxTrackingShm));
    close(fd);
}

void TestConnections() {
    Server server(std::make_unique<Importer>(), nullptr);
    CHECK(server.Start({kSocket, ""}));
    {
        // Another streamer must not take the socket away.
        Server second(std::make_unique<Importer>(), nullptr);
        CHECK(!second.Start({kSocket, ""}));
    }
    {
        Client first(kSocket);
        CHECK(first.connected);
        const uint64_t token = first.Hello().session_token;
        Client second(kSocket);
        const auto r = second.Next();
        CHECK(r.header.type == RCAX_MSG_ERROR && r.As<RcaxError>().code == RCAX_ERROR_BUSY && second.Closed());
        // The first isn't disturbed; when it dies the next one gets in, with a token of its own.
        first.Send(RCAX_MSG_FRAME_SUBMIT, RcaxFrameSubmit{});
        CHECK(first.Next().As<RcaxFrameRelease>().result == RCAX_FRAME_INVALID);
        first.Close();
        CHECK(Eventually([&] { return !server.Frames().Client().connected; }));
        Client third(kSocket);
        CHECK(third.Hello().session_token != token);
    }
    CHECK(Eventually([&] { return !server.Frames().Client().connected; }));
    {
        Client garbage(kSocket);
        const std::string http = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
        garbage.Raw(http.data(), http.size());
        CHECK(garbage.Next().As<RcaxError>().code == RCAX_ERROR_BAD_MESSAGE && garbage.Closed());
    }
    {
        Client early(kSocket);
        // The connection before may still be closing.
        if (early.connected) early.Send(RCAX_MSG_FRAME_SUBMIT, RcaxFrameSubmit{});
        const auto code = early.Next().As<RcaxError>().code;
        CHECK(code == RCAX_ERROR_STATE || code == RCAX_ERROR_BUSY);
    }
}

// Without the file, samples come over the socket. A client that doesn't read must not hold up
// the streamer, and is let go.
void TestSocketTracking() {
    Server server(std::make_unique<Importer>(), nullptr);
    CHECK(server.Start({kSocket, "/nonexistent-directory/tracking"}));
    CHECK(server.TrackingPath().empty());
    server.Configure(Display(), "Quest 3");
    server.SetHeadsetConnected(true);
    Client client(kSocket);
    CHECK(!(client.Hello().flags & RCAX_CONFIG_TRACKING_SHM));
    server.PublishTracking(Tracking(7), 0);
    const auto r = client.Next(RCAX_MSG_TRACKING_STATE);
    CHECK(r.header.type == RCAX_MSG_TRACKING_STATE && (r.As<RcaxTrackingState>().hmd.flags & RCAX_POSE_POSITION_VALID));

    const int64_t start = rc::NowNs();
    for (int i = 0; i < 3000; i++) server.PublishTracking(Tracking(uint64_t(i)), 0);
    CHECK(rc::NowNs() - start < 1'000'000'000);
    CHECK(server.Frames().Client().connected);  // samples are skipped for it, that's all
    // Messages that can't be skipped pile up until it is given up.
    const RcaxFrameSubmit bad{};
    std::vector<uint8_t> bytes;
    for (uint32_t i = 0; i < 64; i++) AppendMessage(bytes, RCAX_MSG_FRAME_SUBMIT, &bad, sizeof(bad), i);
    fcntl(client.Fd(), F_SETFL, O_NONBLOCK);
    CHECK(Eventually([&] {
        for (int i = 0; i < 200; i++)
            if (send(client.Fd(), bytes.data(), bytes.size(),
#ifdef MSG_NOSIGNAL
                     MSG_NOSIGNAL
#else
                     0
#endif
                     ) < 0)
                break;
        return !server.Frames().Client().connected;
    }));
}

// A socket file left by a streamer that was killed, and one that isn't a socket at all.
void TestLeftovers() {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, kSocket.c_str(), sizeof(a.sun_path) - 1);
    CHECK(bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
    close(fd);
    {
        Server server(std::make_unique<Importer>(), nullptr);
        CHECK(server.Start({kSocket, ""}));
        CHECK(Client(kSocket).connected);
    }
    const int file = open(kSocket.c_str(), O_CREAT | O_RDWR | O_EXCL, 0600);
    CHECK(file >= 0);
    close(file);
    {
        Server server(std::make_unique<Importer>(), nullptr);
        CHECK(!server.Start({kSocket, ""}));
    }
    CHECK(access(kSocket.c_str(), F_OK) == 0);  // somebody's file: left alone
    unlink(kSocket.c_str());
    Server server(std::make_unique<Importer>(), nullptr);
    CHECK(!server.Start({"/tmp/" + std::string(200, 'x'), ""}));
}

}  // namespace

void RunServerTests() {
#ifdef SO_NOSIGPIPE
    signal(SIGPIPE, SIG_IGN);  // this side's sockets are plain ones
#endif
    TestSession();
    TestConnections();
    TestSocketTracking();
    TestLeftovers();
    std::printf("socket and tracking file done\n");
}
