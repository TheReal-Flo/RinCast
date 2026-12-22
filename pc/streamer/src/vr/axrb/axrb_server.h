// The AXRB bridge's server: the Unix socket AXRB's OpenXR backend connects to, and the tracking
// file it reads. AXRB renders a game, hands its frames over here and gets the headset's tracking,
// without SteamVR in between. The contract is pc/common/rincast_axrb_bridge.h; what the messages
// mean is in Session and Tracker, this is the transport under them. POSIX only.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "axrb_session.h"
#include "axrb_tracking.h"

namespace rcs::axrb {

class Server {
   public:
    using HapticFn = Session::HapticFn;
    struct Paths {
        std::string socket;    // empty: RINCAST_BRIDGE_SOCKET, or the contract's default
        std::string tracking;  // empty: the contract's default, or next to a socket of another name
    };

    Server(std::unique_ptr<SurfaceImporter> importer, HapticFn haptic);
    ~Server();

    // False when the socket can't be had, for example because another streamer has it.
    bool Start(const Paths& paths = {});
    void Stop();

    // ---- what the headset says (any thread) ----
    void Configure(const rcvr::DisplayConfig& display, const std::string& headsetName);
    void SetHeadsetConnected(bool connected);
    void PublishTracking(const rcvr::TrackingSnapshot& snapshot, int64_t vsyncEpochNs);
    void PublishHand(int hand, const rcvr::HandSnapshot& snapshot);
    void Recenter();

    // ---- frames, for the VR stream ----
    Session& Frames() { return m_session; }
    RenderView Locate(const Frame& frame) const;

    const std::string& SocketPath() const { return m_socketPath; }
    const std::string& TrackingPath() const { return m_trackingPath; }  // empty: tracking goes over the socket

    // The contract's clock, and what to add to rc::NowNs to get it.
    static int64_t ClockNs();
    static int64_t ClockOffsetNs();

   private:
    bool OpenSocket();
    void OpenTrackingFile();
    void CloseTrackingFile();
    void PublishState(const RcaxTrackingState& state);
    void PublishConfig();  // with m_trackMutex held

    void Run();
    void Wake();
    void Accept();
    // False: the client is to be disconnected.
    bool Receive();
    void Disconnect(const char* why);
    void Send(uint16_t type, const void* payload, uint32_t size);
    bool Flush();  // with m_outMutex held; false: the connection is broken

    std::unique_ptr<SurfaceImporter> m_importer;
    Session m_session;

    std::string m_socketPath, m_trackingPath;
    uint64_t m_socketInode = 0;
    int m_listen = -1;
    int m_wake[2] = {-1, -1};
    std::thread m_thread;
    std::atomic<bool> m_running{false};

    // The connection. Read by the bridge's thread, written by any (m_outMutex).
    std::mutex m_outMutex;
    int m_client = -1;
    std::vector<uint8_t> m_backlog;  // what the socket didn't take yet
    bool m_broken = false;
    uint32_t m_sequence = 0;
    MessageReader m_reader;
    int64_t m_connectedNs = 0;

    // Taken before the session's lock, which is taken before m_outMutex.
    mutable std::mutex m_trackMutex;
    Tracker m_tracker;
    rcvr::DisplayConfig m_display{};
    std::string m_headsetName;
    rcvr::HandSnapshot m_hands[2]{};
    bool m_headset = false;
    RcaxTrackingShm* m_shm = nullptr;
};

}  // namespace rcs::axrb
