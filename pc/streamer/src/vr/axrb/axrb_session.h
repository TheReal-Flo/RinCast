// The server's side of the AXRB bridge (pc/common/rincast_axrb_bridge.h) without its transport:
// what a client may send when, which images it registered, and who owns a frame. Nothing in here
// touches a socket, Metal or a clock, so tests run it on any OS.
//
// A frame's way: FRAME_SUBMIT makes it the pending one. A newer frame replaces it (the older one
// is released as DROPPED), or the VR stream takes it, has the GPU read it and releases it. Every
// frame is released exactly once, unless its connection ended before.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "axrb_wire.h"

namespace rcs::axrb {

// An image the client shares, opened by the platform (an MTLTexture on macOS). Kept alive by
// whoever still reads it, also after the client is gone.
class Surface {
   public:
    virtual ~Surface() = default;
};

// Opens the client's images. Called on the bridge's thread only.
class SurfaceImporter {
   public:
    virtual ~SurfaceImporter() = default;
    // The Mach service CONFIG names for the surfaces' ports; empty: surface ids only.
    virtual std::string MachService() const { return {}; }
    // Mask of (1 << RcaxPixelFormat).
    virtual uint32_t Formats() const = 0;
    // A client came or went: nothing left over from the one before may be used.
    virtual void Reset() {}
    // Opens info.image_count images. RCAX_SWAPCHAIN_REGISTERED, or why it didn't work.
    virtual RcaxSwapchainResult Import(const RcaxSwapchainRegister& info, uint64_t sessionToken,
                                       std::vector<std::shared_ptr<Surface>>& images) = 0;
};
// The importer of the system the streamer runs on (platform/mac/axrb_surfaces_mac.mm).
std::unique_ptr<SurfaceImporter> CreateSurfaceImporter();

// A frame the VR stream took. It must go back through Session::Release.
struct Frame {
    RcaxFrameSubmit submit{};
    std::shared_ptr<Surface> image[2];  // per eye; the same one for both eyes side by side
    uint32_t format[2] = {};            // RcaxPixelFormat
    uint32_t replaced = 0;              // frames dropped for this one since the last taken
    uint64_t connection = 0;            // which client it belongs to
};

struct ClientInfo {
    bool connected = false;  // said HELLO
    bool running = false;    // its application is rendering
    uint32_t pid = 0;
    std::string name, version, application;
};

class Session {
   public:
    // Queues one message for the client. Called with the session locked: it must not block and
    // must not call back into the session.
    using SendFn = std::function<void(uint16_t type, const void* payload, uint32_t size)>;
    using HapticFn = std::function<void(const RcaxHapticEvent&)>;

    Session(SurfaceImporter* importer, SendFn send, HapticFn haptic);

    // ---- the connection (the bridge's thread) ----
    void Open(uint64_t sessionToken);
    // False: the connection is over (BYE, or an ERROR was sent). Close still has to be called.
    bool OnMessage(const Message& message);
    // For what the reader found wrong with the bytes.
    void Fail(RcaxErrorCode code, const char* text);
    void Close();

    // ---- the streamer (any thread) ----
    // What CONFIG tells the client. The connection's own fields (token, service, formats) are
    // filled in here. Sent again only when something changed.
    void SetConfig(const RcaxConfig& config);
    void SendTracking(const RcaxTrackingState& state);
    // Somebody takes frames from now on, or stopped to. With nobody, every frame is released as
    // DROPPED at once. Counted: a new headset's stream may start before the old one's has ended.
    void AddConsumer();
    void RemoveConsumer();
    // Waits until a frame is pending; false when the time passed without one.
    bool WaitFrame(int timeoutMs);
    // The pending frame, if there is one.
    bool TakeFrame(Frame& out);
    // The GPU no longer reads the frame's images.
    void Release(Frame& frame, RcaxFrameResult result);

    ClientInfo Client() const;

    // For the contract's *_ns fields; tests replace it.
    std::function<int64_t()> now;

   private:
    struct Swapchain {
        RcaxSwapchainRegister info{};
        std::vector<std::shared_ptr<Surface>> images;
        uint32_t inUse = 0;          // eyes of taken frames that read from it
        bool unregistering = false;  // gone as soon as nothing reads from it
    };

    bool OnHello(const RcaxHello& hello);
    void OnRegister(const RcaxSwapchainRegister& info);
    void OnUnregister(uint32_t id);
    void OnSubmit(const RcaxFrameSubmit& submit);
    // With m_mutex held:
    bool FailLocked(RcaxErrorCode code, const char* text);
    void SendConfig();
    void SendRelease(uint64_t frameId, RcaxFrameResult result);
    void SendStatus(uint32_t id, RcaxSwapchainResult result);
    void DropPending();
    void FinishUnregister(uint32_t id);
    bool ValidFrame(const RcaxFrameSubmit& submit) const;

    SurfaceImporter* m_importer;
    SendFn m_send;
    HapticFn m_haptic;

    mutable std::mutex m_mutex;
    std::condition_variable m_frameCv;
    uint64_t m_connection = 0;  // counts clients, so a frame is never released to another one
    bool m_open = false;
    uint64_t m_token = 0;
    RcaxConfig m_config{};
    ClientInfo m_client;
    std::map<uint32_t, Swapchain> m_swapchains;
    std::optional<RcaxFrameSubmit> m_pending;
    uint32_t m_replaced = 0;
    int m_consumers = 0;
};

// Finite, with an orientation that is a rotation; normalizes it.
bool NormalizePose(RcaxPose& pose);

}  // namespace rcs::axrb
