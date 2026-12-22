#include "axrb_server.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "rc/platform.h"

namespace rcs::axrb {

namespace {

constexpr int64_t kHelloTimeoutNs = 5'000'000'000;
// A client that stopped reading. A frame's messages are about 100 bytes, tracking 2 KB.
constexpr size_t kMaxBacklog = 1 << 20;

void SetNonBlocking(int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;  // macOS: SO_NOSIGPIPE on the socket
#endif

// The user at the other end; the bridge is for this user's own programs.
bool SameUser(int fd) {
#ifdef __linux__
    ucred peer{};
    socklen_t size = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == geteuid();
#else
    uid_t uid = 0;
    gid_t gid = 0;
    return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid();
#endif
}

bool Address(const std::string& path, sockaddr_un& out) {
    out = {};
    out.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(out.sun_path)) return false;
    std::memcpy(out.sun_path, path.c_str(), path.size() + 1);
    return true;
}

}  // namespace

int64_t Server::ClockNs() {
#ifdef __APPLE__
    return int64_t(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
#else
    return rc::NowNs();
#endif
}

// Asked for with every sample: the two clocks run at slightly different rates on macOS, and only
// one of them goes on while the Mac sleeps.
int64_t Server::ClockOffsetNs() {
#ifdef __APPLE__
    const int64_t before = rc::NowNs(), bridge = ClockNs(), after = rc::NowNs();
    return bridge - (before + (after - before) / 2);
#else
    return 0;
#endif
}

Server::Server(std::unique_ptr<SurfaceImporter> importer, HapticFn haptic)
    : m_importer(std::move(importer)),
      m_session(m_importer.get(), [this](uint16_t type, const void* payload, uint32_t size) { Send(type, payload, size); },
                std::move(haptic)) {
    m_session.now = &Server::ClockNs;
}

Server::~Server() { Stop(); }

bool Server::Start(const Paths& paths) {
    m_socketPath = paths.socket;
    if (m_socketPath.empty()) {
        const char* named = std::getenv(RCAX_SOCKET_ENV);
        m_socketPath = named && *named ? named : RCAX_DEFAULT_SOCKET_PATH;
    }
    m_trackingPath = paths.tracking;
    if (m_trackingPath.empty())
        m_trackingPath = m_socketPath == RCAX_DEFAULT_SOCKET_PATH ? RCAX_DEFAULT_TRACKING_PATH : m_socketPath + ".tracking";
    if (!OpenSocket()) return false;
    if (pipe(m_wake) != 0) {
        RC_LOGE("AXRB bridge: no pipe (%s)", std::strerror(errno));
        Stop();
        return false;
    }
    for (const int fd : m_wake) SetNonBlocking(fd);
    {
        std::lock_guard lock(m_trackMutex);
        OpenTrackingFile();
        PublishConfig();
    }
    m_running = true;
    m_thread = std::thread([this] { Run(); });
    RC_LOGI("AXRB bridge ready on %s, tracking %s%s", m_socketPath.c_str(), m_shm ? "in " : "over the socket",
            m_shm ? m_trackingPath.c_str() : "");
    return true;
}

bool Server::OpenSocket() {
    sockaddr_un address;
    if (!Address(m_socketPath, address)) {
        RC_LOGE("AXRB bridge: the socket path is too long: %s", m_socketPath.c_str());
        return false;
    }
    // One left by a streamer that was killed is removed; one that answers belongs to another.
    struct stat old {};
    if (lstat(m_socketPath.c_str(), &old) == 0) {
        if (!S_ISSOCK(old.st_mode) || old.st_uid != geteuid()) {
            RC_LOGE("AXRB bridge: %s is there and isn't ours", m_socketPath.c_str());
            return false;
        }
        const int probe = socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe >= 0) SetNonBlocking(probe);
        const bool alive = probe >= 0 && (connect(probe, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 ||
                                          errno == EAGAIN || errno == EINPROGRESS);
        if (probe >= 0) close(probe);
        if (alive) {
            RC_LOGE("AXRB bridge: another streamer already listens on %s", m_socketPath.c_str());
            return false;
        }
        unlink(m_socketPath.c_str());
    }
    m_listen = socket(AF_UNIX, SOCK_STREAM, 0);
    struct stat made {};
    // The mode is set before listen(): nobody can connect until then.
    if (m_listen < 0 || bind(m_listen, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        chmod(m_socketPath.c_str(), 0600) != 0 || lstat(m_socketPath.c_str(), &made) != 0 || listen(m_listen, 4) != 0) {
        RC_LOGE("AXRB bridge: can't listen on %s (%s)", m_socketPath.c_str(), std::strerror(errno));
        if (m_listen >= 0) close(m_listen);
        m_listen = -1;
        return false;
    }
    m_socketInode = made.st_ino;
    SetNonBlocking(m_listen);
    return true;
}

// Without the file, tracking goes over the socket. /tmp is everybody's: the file must be a new
// one of our own, not a link somebody left there.
void Server::OpenTrackingFile() {
    if (m_trackingPath.size() < RCAX_PATH_BYTES) {
        unlink(m_trackingPath.c_str());
        const int fd = open(m_trackingPath.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            if (ftruncate(fd, sizeof(RcaxTrackingShm)) == 0) {
                void* p = mmap(nullptr, sizeof(RcaxTrackingShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (p != MAP_FAILED) m_shm = static_cast<RcaxTrackingShm*>(p);
            }
            close(fd);
            if (m_shm) {
                m_shm->version = RCAX_VERSION;
                m_shm->size = sizeof(RcaxTrackingShm);
                m_shm->writer_pid = uint32_t(getpid());
                __atomic_store_n(&m_shm->magic, RCAX_MAGIC, __ATOMIC_RELEASE);
                return;
            }
            unlink(m_trackingPath.c_str());
        }
    }
    RC_LOGW("AXRB bridge: no tracking file at %s; sending tracking over the socket", m_trackingPath.c_str());
    m_trackingPath.clear();
}

void Server::CloseTrackingFile() {
    std::lock_guard lock(m_trackMutex);
    if (!m_shm) return;
    munmap(m_shm, sizeof(RcaxTrackingShm));
    m_shm = nullptr;
    unlink(m_trackingPath.c_str());
}

void Server::Stop() {
    if (m_running.exchange(false)) Wake();
    if (m_thread.joinable()) m_thread.join();
    CloseTrackingFile();
    if (m_listen >= 0) {
        close(m_listen);
        m_listen = -1;
        struct stat now {};
        if (lstat(m_socketPath.c_str(), &now) == 0 && now.st_ino == m_socketInode) unlink(m_socketPath.c_str());
    }
    for (int& fd : m_wake) {
        if (fd >= 0) close(fd);
        fd = -1;
    }
}

// ---- the connection ---------------------------------------------------------------------------

void Server::Wake() {
    const char byte = 0;
    if (write(m_wake[1], &byte, 1) < 0) return;  // full: the thread is about to wake up anyway
}

void Server::Run() {
    while (m_running) {
        pollfd fds[3] = {{m_wake[0], POLLIN, 0}, {m_listen, POLLIN, 0}, {-1, 0, 0}};
        bool client;
        {
            std::lock_guard lock(m_outMutex);
            client = m_client >= 0;
            fds[2].fd = m_client;
            fds[2].events = short(POLLIN | (m_backlog.empty() ? 0 : POLLOUT));
        }
        if (poll(fds, client ? 3 : 2, 500) < 0 && errno != EINTR) {
            RC_LOGE("AXRB bridge: poll failed (%s)", std::strerror(errno));
            break;
        }
        if (fds[0].revents) {
            char drained[64];
            while (read(m_wake[0], drained, sizeof(drained)) > 0) {
            }
        }
        if (!m_running) break;
        if (client) {
            bool broken;
            {
                std::lock_guard lock(m_outMutex);
                broken = m_broken || !Flush();
            }
            if (broken) Disconnect("it stopped reading");
            else if ((fds[2].revents & (POLLIN | POLLHUP | POLLERR)) && !Receive()) Disconnect("closed");
            else if (!m_session.Client().connected && rc::NowNs() - m_connectedNs > kHelloTimeoutNs) {
                m_session.Fail(RCAX_ERROR_STATE, "no HELLO in time");
                Disconnect("it said nothing");
            }
        }
        if (fds[1].revents & POLLIN) Accept();
    }
    bool open;
    {
        std::lock_guard lock(m_outMutex);
        open = m_client >= 0;
    }
    if (open) {
        Send(RCAX_MSG_BYE, nullptr, 0);
        Disconnect("the streamer stops");
    }
}

void Server::Accept() {
    const int fd = accept(m_listen, nullptr, nullptr);
    if (fd < 0) return;
    SetNonBlocking(fd);
    // macOS gives a Unix socket 8 KB, which four tracking samples fill.
    const int room = 256 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
#ifdef SO_NOSIGPIPE
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    if (!SameUser(fd)) {
        RC_LOGW("AXRB bridge: refused a program of another user");
        close(fd);
        return;
    }
    {
        std::lock_guard lock(m_outMutex);
        if (m_client >= 0) {
            RcaxError busy{};
            busy.code = RCAX_ERROR_BUSY;
            std::strncpy(busy.message, "another client is connected", sizeof(busy.message) - 1);
            std::vector<uint8_t> bytes;
            AppendMessage(bytes, RCAX_MSG_ERROR, &busy, sizeof(busy), 0);
            if (send(fd, bytes.data(), bytes.size(), kSendFlags) < 0) RC_LOGW("AXRB bridge: a second client was already gone");
            close(fd);
            RC_LOGW("AXRB bridge: refused a second client");
            return;
        }
        m_client = fd;
        m_backlog.clear();
        m_broken = false;
        m_sequence = 0;
    }
    m_reader.Reset();
    m_connectedNs = rc::NowNs();
    uint64_t token = 0;
    while (!token) rc::RandomBytes(&token, sizeof(token));
    m_session.Open(token);
}

bool Server::Receive() {
    // A few reads at a time, so sending gets its turn.
    uint8_t buffer[16384];
    for (int i = 0; i < 16; i++) {
        const ssize_t got = recv(m_client, buffer, sizeof(buffer), 0);
        if (got == 0) return false;
        if (got < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        m_reader.Append(buffer, size_t(got));
        for (;;) {
            Message message;
            const auto result = m_reader.Next(message);
            if (result == MessageReader::Result::NeedMore) break;
            if (result == MessageReader::Result::Error) {
                m_session.Fail(m_reader.Error(), m_reader.ErrorText());
                return false;
            }
            if (!m_session.OnMessage(message)) return false;
        }
    }
    return true;
}

void Server::Disconnect(const char* why) {
    const ClientInfo client = m_session.Client();
    m_session.Close();
    std::lock_guard lock(m_outMutex);
    if (m_client < 0) return;
    Flush();  // an ERROR or BYE that is still waiting
    shutdown(m_client, SHUT_WR);
    close(m_client);
    m_client = -1;
    m_backlog.clear();
    if (client.connected) RC_LOGI("AXRB bridge: %s disconnected (%s)", client.application.c_str(), why);
}

// Straight to the socket when nothing waits: a released frame should not wait for a thread. What
// doesn't fit is sent by the bridge's thread, so nobody who calls this ever blocks.
void Server::Send(uint16_t type, const void* payload, uint32_t size) {
    std::lock_guard lock(m_outMutex);
    if (m_client < 0 || m_broken) return;
    // Tracking that can't go out now is outdated by the next sample.
    if (type == RCAX_MSG_TRACKING_STATE && !m_backlog.empty()) return;
    AppendMessage(m_backlog, type, payload, size, m_sequence++);
    if (!Flush() || m_backlog.size() > kMaxBacklog) m_broken = true;
    if (m_broken || !m_backlog.empty()) Wake();
}

bool Server::Flush() {
    size_t sent = 0;
    bool ok = true;
    while (sent < m_backlog.size()) {
        const ssize_t n = send(m_client, m_backlog.data() + sent, m_backlog.size() - sent, kSendFlags);
        if (n > 0) {
            sent += size_t(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        ok = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS);
        break;
    }
    m_backlog.erase(m_backlog.begin(), m_backlog.begin() + ptrdiff_t(sent));
    return ok;
}

// ---- the headset ------------------------------------------------------------------------------

void Server::Configure(const rcvr::DisplayConfig& display, const std::string& headsetName) {
    std::lock_guard lock(m_trackMutex);
    m_display = display;
    m_headsetName = headsetName;
    if (display.ipd > 0.04f && display.ipd < 0.09f) m_tracker.SetIpd(display.ipd);
    PublishConfig();
}

void Server::SetHeadsetConnected(bool connected) {
    std::lock_guard lock(m_trackMutex);
    m_headset = connected;
    for (auto& hand : m_hands) hand = {};
    if (!connected) PublishState(m_tracker.Idle(ClockNs()));
    PublishConfig();
}

void Server::PublishConfig() {
    RcaxConfig config = BuildConfig(m_display, m_headsetName, m_headset);
    if (m_shm) {
        config.flags |= RCAX_CONFIG_TRACKING_SHM;
        std::memcpy(config.tracking_path, m_trackingPath.c_str(), m_trackingPath.size() + 1);
    }
    m_session.SetConfig(config);
}

void Server::PublishState(const RcaxTrackingState& state) {
    if (m_shm) rcax_tracking_write(m_shm, &state);
    else m_session.SendTracking(state);
}

void Server::PublishTracking(const rcvr::TrackingSnapshot& snapshot, int64_t vsyncEpochNs) {
    std::lock_guard lock(m_trackMutex);
    if (!m_headset) return;
    Timing timing;
    timing.nowNs = rc::NowNs();
    timing.clockOffsetNs = ClockOffsetNs();
    timing.vsyncEpochNs = vsyncEpochNs;
    timing.periodNs = m_display.refreshRate > 1 ? int64_t(1e9 / m_display.refreshRate) : 0;
    PublishState(m_tracker.Convert(snapshot, m_hands, timing));
}

void Server::PublishHand(int hand, const rcvr::HandSnapshot& snapshot) {
    std::lock_guard lock(m_trackMutex);
    if (hand == 0 || hand == 1) m_hands[hand] = snapshot;
}

void Server::Recenter() {
    std::lock_guard lock(m_trackMutex);
    m_tracker.Recenter();
}

RenderView Server::Locate(const Frame& frame) const {
    std::lock_guard lock(m_trackMutex);
    return m_tracker.Locate(frame.submit);
}

}  // namespace rcs::axrb
