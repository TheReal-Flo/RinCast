// AXRB simulator: speaks the bridge protocol (pc/common/rincast_axrb_bridge.h) like AXRB's OpenXR
// backend does, so the macOS streamer can be tested without AXRB or a game. It draws a room of
// 6 x 6 x 3 metres that stays put while the head moves, with a ball where each controller is and
// one on each tracked finger tip. Pulling a trigger makes that controller buzz.
//
//   axrb-sim [--seconds N] [--size WxH] [--hz N] [--float] [--separate] [--surface-id] [--socket PATH]
//
// --size        pixels per eye instead of what the streamer recommends
// --hz          frames per second instead of the headset's rate
// --float       RGBA16F images (linear light) instead of BGRA8
// --separate    one swapchain per eye instead of both eyes side by side in one
// --surface-id  hands the images over by their global ids instead of Mach ports
//
// Together with tools/headset-sim nothing but a Mac is needed:
//   rincast-streamer          (answer "y" when headset-sim asks to connect)
//   headset-sim --vr --out .  (writes what it receives; ffplay stream0.h265)
//   axrb-sim
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <poll.h>
#include <servers/bootstrap.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "vr/axrb/axrb_wire.h"

using namespace rcs::axrb;

namespace {

int64_t NowNs() { return int64_t(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)); }

[[noreturn]] void Die(const std::string& why) {
    std::fprintf(stderr, "axrb-sim: %s\n", why.c_str());
    std::exit(1);
}

struct Options {
    double seconds = 0;  // 0: until Ctrl+C or the streamer quits
    uint32_t width = 0, height = 0;
    double hz = 0;
    bool half = false, separate = false, surfaceId = false;
    std::string socket;
};

Options Parse(int argc, char** argv) {
    Options o;
    if (const char* named = std::getenv(RCAX_SOCKET_ENV)) o.socket = named;
    if (o.socket.empty()) o.socket = RCAX_DEFAULT_SOCKET_PATH;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        const auto value = [&]() -> const char* {
            if (i + 1 >= argc) Die(a + " needs a value");
            return argv[++i];
        };
        if (a == "--seconds") o.seconds = std::atof(value());
        else if (a == "--hz") o.hz = std::atof(value());
        else if (a == "--float") o.half = true;
        else if (a == "--separate") o.separate = true;
        else if (a == "--surface-id") o.surfaceId = true;
        else if (a == "--socket") o.socket = value();
        else if (a == "--size") {
            if (std::sscanf(value(), "%ux%u", &o.width, &o.height) != 2) Die("--size takes 2064x2208");
        } else Die("unknown option " + a);
    }
    return o;
}

// ---- the connection -----------------------------------------------------------------------------

class Bridge {
   public:
    explicit Bridge(const std::string& path) {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (path.size() >= sizeof(address.sun_path)) Die("the socket path is too long");
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
        m_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        const int on = 1;
        setsockopt(m_fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
        if (connect(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
            Die("no streamer at " + path + " (" + std::strerror(errno) + "). Is rincast-streamer running?");
    }

    template <class T>
    void Send(uint16_t type, const T& payload) {
        Send(type, &payload, sizeof(payload));
    }
    void Send(uint16_t type, const void* payload, uint32_t size) {
        std::vector<uint8_t> bytes;
        AppendMessage(bytes, type, payload, size, m_sequence++);
        for (size_t at = 0; at < bytes.size();) {
            const ssize_t n = send(m_fd, bytes.data() + at, bytes.size() - at, 0);
            if (n <= 0) Die("the streamer closed the connection");
            at += size_t(n);
        }
    }

    // One message that is there, or comes within timeoutMs.
    bool Next(Message& out, int timeoutMs) {
        const int64_t end = NowNs() + int64_t(timeoutMs) * 1'000'000;
        for (;;) {
            const auto result = m_reader.Next(out);
            if (result == MessageReader::Result::Message) return true;
            if (result == MessageReader::Result::Error) Die(std::string("the streamer's messages: ") + m_reader.ErrorText());
            pollfd p{m_fd, POLLIN, 0};
            const int64_t left = std::max<int64_t>(end - NowNs(), 0);
            if (poll(&p, 1, int(left / 1'000'000)) <= 0) return false;
            uint8_t buffer[16384];
            const ssize_t n = recv(m_fd, buffer, sizeof(buffer), 0);
            if (n <= 0) Die("the streamer closed the connection");
            m_reader.Append(buffer, size_t(n));
        }
    }

   private:
    int m_fd = -1;
    uint32_t m_sequence = 0;
    MessageReader m_reader;
};

// ---- images -------------------------------------------------------------------------------------

struct Image {
    IOSurfaceRef surface = nullptr;
    id<MTLTexture> texture = nil;
    uint64_t frame = 0;  // that has it; 0: free
};
struct Swapchain {
    uint32_t id = 0, width = 0, height = 0;
    std::vector<Image> images;
};

Image MakeImage(id<MTLDevice> device, uint32_t width, uint32_t height, bool half, bool global) {
    const size_t texel = half ? 8 : 4;
    const size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, width * texel);
    NSMutableDictionary* properties = [@{
        (id)kIOSurfaceWidth: @(width),
        (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfaceBytesPerElement: @(texel),
        (id)kIOSurfaceBytesPerRow: @(row),
        (id)kIOSurfaceAllocSize: @(IOSurfaceAlignProperty(kIOSurfaceAllocSize, row * height)),
        (id)kIOSurfacePixelFormat: @(half ? kCVPixelFormatType_64RGBAHalf : kCVPixelFormatType_32BGRA),
    } mutableCopy];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (global) properties[(id)kIOSurfaceIsGlobal] = @YES;
#pragma clang diagnostic pop
    Image image;
    image.surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (!image.surface) Die("no IOSurface of that size");
    MTLTextureDescriptor* d = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:half ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm
                                     width:width
                                    height:height
                                 mipmapped:NO];
    d.usage = MTLTextureUsageShaderWrite;
    image.texture = [device newTextureWithDescriptor:d iosurface:image.surface plane:0];
    if (!image.texture) Die("Metal makes no texture of an IOSurface");
    return image;
}

bool SendPorts(const Swapchain& chain, const RcaxConfig& config) {
    mach_port_t service = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, config.mach_service, &service) != KERN_SUCCESS) return false;
    bool ok = true;
    for (uint32_t i = 0; ok && i < chain.images.size(); i++) {
        RcaxMachSurfaceMessage m{};
        m.header.msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_COPY_SEND, 0, 0, MACH_MSGH_BITS_COMPLEX);
        m.header.msgh_size = sizeof(m);
        m.header.msgh_remote_port = service;
        m.header.msgh_id = RCAX_MACH_MESSAGE_ID;
        m.body.msgh_descriptor_count = 1;
        m.surface.name = IOSurfaceCreateMachPort(chain.images[i].surface);
        m.surface.disposition = MACH_MSG_TYPE_MOVE_SEND;
        m.surface.type = MACH_MSG_PORT_DESCRIPTOR;
        m.tag = {RCAX_MAGIC, RCAX_VERSION, config.session_token, chain.id, i};
        ok = mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(m), 0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) ==
             MACH_MSG_SUCCESS;
    }
    mach_port_deallocate(mach_task_self(), service);
    return ok;
}

// ---- the room -----------------------------------------------------------------------------------

// The same layout as `struct Scene` in the kernel: 4-byte values only.
constexpr uint32_t kMaxBalls = 14;
struct Scene {
    float orientation[4], position[3];
    float tangents[4];  // left, right, up, down; left and down are negative
    uint32_t origin[2], size[2];
    uint32_t linear, balls;
    float ball[kMaxBalls][4];  // where and how large
};

constexpr char kKernel[] = R"METAL(#include <metal_stdlib>
using namespace metal;

struct Scene {
    float orientation[4], position[3];
    float tangents[4];
    uint origin[2], size[2];
    uint linear, balls;
    float ball[14][4];
};

static float3 Turn(float4 q, float3 v) { return v + 2.0f * cross(q.xyz, cross(q.xyz, v) + q.w * v); }

kernel void Room(texture2d<float, access::write> image [[texture(0)]],
                 constant Scene& s [[buffer(0)]],
                 uint2 at [[thread_position_in_grid]]) {
    if (at.x >= s.size[0] || at.y >= s.size[1]) return;
    float2 e = (float2(at) + 0.5f) / float2(s.size[0], s.size[1]);
    float3 ray = float3(mix(s.tangents[0], s.tangents[1], e.x), mix(s.tangents[2], s.tangents[3], e.y), -1.0f);
    ray = normalize(Turn(float4(s.orientation[0], s.orientation[1], s.orientation[2], s.orientation[3]), ray));
    float3 eye = float3(s.position[0], s.position[1], s.position[2]);

    // The first wall of the room the ray meets from inside.
    const float3 low = float3(-3.0f, 0.0f, -3.0f), high = float3(3.0f, 3.0f, 3.0f);
    float3 safe = select(ray, float3(1e-6f), abs(ray) < 1e-6f);
    float3 to = (select(low, high, safe > 0.0f) - eye) / safe;
    float near = min(to.x, min(to.y, to.z));
    float3 p = eye + near * ray;
    float2 on = near == to.x ? p.zy : near == to.y ? p.xz : p.xy;
    float3 wall = near == to.y ? (ray.y < 0.0f ? float3(0.45f, 0.42f, 0.38f) : float3(0.75f, 0.76f, 0.78f))
                  : near == to.x ? (ray.x < 0.0f ? float3(0.62f, 0.36f, 0.30f) : float3(0.30f, 0.50f, 0.36f))
                                 : (ray.z < 0.0f ? float3(0.30f, 0.42f, 0.62f) : float3(0.60f, 0.54f, 0.30f));
    // Tiles of half a metre with thin lines between them: a sharp edge shows blur and judder.
    float2 tile = on * 2.0f, in = abs(fract(tile) - 0.5f);
    float3 colour = wall * ((int(floor(tile.x)) + int(floor(tile.y))) & 1 ? 0.8f : 1.0f);
    if (max(in.x, in.y) > 0.49f) colour = float3(0.93f);

    for (uint i = 0; i < s.balls; i++) {
        float3 centre = float3(s.ball[i][0], s.ball[i][1], s.ball[i][2]) - eye;
        float along = dot(centre, ray), radius = s.ball[i][3];
        float inside = radius * radius - (dot(centre, centre) - along * along);
        if (along <= 0.0f || inside <= 0.0f) continue;
        float d = along - sqrt(inside);
        if (d <= 0.0f || d >= near) continue;
        near = d;
        float3 normal = (d * ray - centre) / radius;
        colour = (i & 1 ? float3(1.0f, 0.62f, 0.2f) : float3(0.25f, 0.75f, 1.0f)) * (0.45f + 0.55f * max(normal.y, 0.0f));
    }
    if (s.linear) colour = select(pow((colour + 0.055f) / 1.055f, float3(2.4f)), colour / 12.92f, colour <= 0.04045f);
    image.write(float4(colour, 1.0f), at + uint2(s.origin[0], s.origin[1]));
}
)METAL";

RcaxPose Compose(const RcaxPose& a, const RcaxPose& b) {
    const float *p = a.orientation, *q = b.orientation, *v = b.position;
    RcaxPose out;
    out.orientation[0] = p[3] * q[0] + p[0] * q[3] + p[1] * q[2] - p[2] * q[1];
    out.orientation[1] = p[3] * q[1] - p[0] * q[2] + p[1] * q[3] + p[2] * q[0];
    out.orientation[2] = p[3] * q[2] + p[0] * q[1] - p[1] * q[0] + p[2] * q[3];
    out.orientation[3] = p[3] * q[3] - p[0] * q[0] - p[1] * q[1] - p[2] * q[2];
    // v + 2 p x (p x v + w v)
    const float t[3] = {p[1] * v[2] - p[2] * v[1] + p[3] * v[0], p[2] * v[0] - p[0] * v[2] + p[3] * v[1],
                        p[0] * v[1] - p[1] * v[0] + p[3] * v[2]};
    out.position[0] = a.position[0] + v[0] + 2 * (p[1] * t[2] - p[2] * t[1]);
    out.position[1] = a.position[1] + v[1] + 2 * (p[2] * t[0] - p[0] * t[2]);
    out.position[2] = a.position[2] + v[2] + 2 * (p[0] * t[1] - p[1] * t[0]);
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        const Options options = Parse(argc, argv);
        setvbuf(stdout, nullptr, _IOLBF, 0);
        Bridge bridge(options.socket);

        RcaxHello hello{};
        hello.protocol_version = RCAX_VERSION;
        hello.pid = uint32_t(getpid());
        std::snprintf(hello.client_name, sizeof(hello.client_name), "axrb-sim");
        std::snprintf(hello.client_version, sizeof(hello.client_version), "1");
        std::snprintf(hello.application_name, sizeof(hello.application_name), "Test room");
        hello.transfers = RCAX_TRANSFER_MACH_PORT | RCAX_TRANSFER_SURFACE_ID;
        bridge.Send(RCAX_MSG_HELLO, hello);

        RcaxConfig config{};
        RcaxTrackingState tracking{};
        const RcaxTrackingShm* shm = nullptr;
        std::map<uint32_t, uint32_t> results;  // of the swapchains
        std::vector<Swapchain> chains;
        uint32_t encoded = 0, dropped = 0, invalid = 0;
        double heldMs = 0;
        std::map<uint64_t, int64_t> submitted;

        const auto handle = [&](const Message& m) {
            switch (m.header.type) {
                case RCAX_MSG_CONFIG: {
                    config = m.As<RcaxConfig>();
                    std::printf("CONFIG: %s \"%s\", %ux%u per eye at %.1f Hz, surfaces by %s, tracking %s\n",
                                config.flags & RCAX_CONFIG_HEADSET_CONNECTED ? "headset" : "no headset yet, last was",
                                config.headset_name, config.eye_width, config.eye_height, config.refresh_rate,
                                config.mach_service[0] ? config.mach_service : "id",
                                config.flags & RCAX_CONFIG_TRACKING_SHM ? config.tracking_path : "on the socket");
                    if (!shm && (config.flags & RCAX_CONFIG_TRACKING_SHM)) {
                        const int fd = open(config.tracking_path, O_RDONLY | O_CLOEXEC);
                        void* map = fd < 0 ? MAP_FAILED : mmap(nullptr, sizeof(RcaxTrackingShm), PROT_READ, MAP_SHARED, fd, 0);
                        if (fd >= 0) close(fd);
                        if (map == MAP_FAILED) Die(std::string("can't read ") + config.tracking_path);
                        shm = static_cast<const RcaxTrackingShm*>(map);
                    }
                    break;
                }
                case RCAX_MSG_SWAPCHAIN_STATUS: {
                    const auto status = m.As<RcaxSwapchainStatus>();
                    results[status.swapchain_id] = status.result;
                    break;
                }
                case RCAX_MSG_FRAME_RELEASE: {
                    const auto release = m.As<RcaxFrameRelease>();
                    (release.result == RCAX_FRAME_ENCODED ? encoded : release.result == RCAX_FRAME_DROPPED ? dropped : invalid)++;
                    if (release.result == RCAX_FRAME_ENCODED) heldMs += double(release.release_time_ns - submitted[release.frame_id]) / 1e6;
                    submitted.erase(release.frame_id);
                    for (Swapchain& chain : chains)
                        for (Image& image : chain.images)
                            if (image.frame == release.frame_id) image.frame = 0;
                    break;
                }
                case RCAX_MSG_TRACKING_STATE: tracking = m.As<RcaxTrackingState>(); break;
                case RCAX_MSG_ERROR: Die(std::string("the streamer says: ") + m.As<RcaxError>().message);
                case RCAX_MSG_BYE: std::printf("The streamer quit.\n"); std::exit(0);
                default: break;
            }
        };
        const auto wait = [&](const char* what, const std::function<bool()>& done) {
            const int64_t end = NowNs() + 5'000'000'000;
            Message m;
            while (!done()) {
                if (NowNs() > end) Die(std::string("no ") + what + " from the streamer");
                if (bridge.Next(m, 100)) handle(m);
            }
        };
        wait("CONFIG", [&] { return config.protocol_version != 0; });

        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) Die("no Metal device");
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@(kKernel) options:nil error:&error];
        id<MTLFunction> function = [library newFunctionWithName:@"Room"];
        id<MTLComputePipelineState> pipeline = function ? [device newComputePipelineStateWithFunction:function error:&error] : nil;
        if (!pipeline) Die(std::string("the room's kernel: ") + (error ? error.localizedDescription.UTF8String : "missing"));

        const uint32_t eyeWidth = options.width ? options.width : config.eye_width;
        const uint32_t eyeHeight = options.height ? options.height : config.eye_height;
        for (uint32_t i = 0; i < (options.separate ? 2u : 1u); i++) {
            Swapchain chain;
            chain.id = i + 1;
            chain.width = options.separate ? eyeWidth : eyeWidth * 2;
            chain.height = eyeHeight;
            const uint32_t count = std::clamp(config.image_count, 2u, RCAX_MAX_SWAPCHAIN_IMAGES);
            for (uint32_t k = 0; k < count; k++)
                chain.images.push_back(MakeImage(device, chain.width, chain.height, options.half, options.surfaceId));
            RcaxSwapchainRegister r{};
            r.swapchain_id = chain.id;
            r.transfer = RCAX_TRANSFER_SURFACE_ID;
            if (!options.surfaceId) {
                if (!config.mach_service[0] || !SendPorts(chain, config)) Die("the surfaces' ports weren't taken; try --surface-id");
                r.transfer = RCAX_TRANSFER_MACH_PORT;
            }
            r.format = options.half ? RCAX_FORMAT_RGBA16_FLOAT : RCAX_FORMAT_BGRA8_UNORM;
            r.width = chain.width;
            r.height = chain.height;
            r.image_count = count;
            for (uint32_t k = 0; k < count; k++) r.surface_id[k] = IOSurfaceGetID(chain.images[k].surface);
            bridge.Send(RCAX_MSG_SWAPCHAIN_REGISTER, r);
            wait("SWAPCHAIN_STATUS", [&] { return results.count(chain.id) != 0; });
            if (results[chain.id] != RCAX_SWAPCHAIN_REGISTERED)
                Die("swapchain " + std::to_string(chain.id) + " was refused with " + std::to_string(results[chain.id]));
            chains.push_back(std::move(chain));
        }
        std::printf("%u images of %ux%u registered by %s\n", unsigned(chains[0].images.size() * chains.size()), chains[0].width,
                    chains[0].height, options.surfaceId ? "id" : "Mach port");
        bridge.Send(RCAX_MSG_SESSION_STATE, RcaxSessionState{1, 0});

        const int64_t start = NowNs();
        int64_t due = start, told = start;
        uint64_t frameId = 0;
        uint32_t skipped = 0;
        bool pulled[2] = {};
        while (options.seconds <= 0 || double(NowNs() - start) / 1e9 < options.seconds) @autoreleasepool {
            const double hz = options.hz > 0 ? options.hz : config.refresh_rate > 1 ? config.refresh_rate : 90;
            due = std::max(due + int64_t(1e9 / hz), NowNs() - int64_t(1e9 / hz));
            Message m;
            do {
                const int64_t left = due - NowNs();
                if (bridge.Next(m, int(std::max<int64_t>(left, 0) / 1'000'000))) handle(m);
            } while (NowNs() < due - 1'000'000);
            if (shm) rcax_tracking_read(shm, &tracking);

            if (NowNs() - told > 1'000'000'000) {
                const double secs = double(NowNs() - told) / 1e9;
                told = NowNs();
                const float* p = tracking.hmd.pose.position;
                std::printf("%5.1f/s encoded, %.1f/s dropped, %u invalid, %u without a free image; held %.1f ms; head %+.2f %+.2f %+.2f%s",
                            encoded / secs, dropped / secs, invalid, skipped, encoded ? heldMs / encoded : 0.0, p[0], p[1], p[2],
                            tracking.hmd.flags & RCAX_POSE_POSITION_TRACKED ? "" : " (not tracked)");
                for (int hand = 0; hand < 2; hand++) {
                    const RcaxController& c = tracking.controller[hand];
                    if (tracking.hand[hand].flags & RCAX_HAND_ACTIVE) std::printf("; %s hand", hand ? "right" : "left");
                    else if (c.flags & RCAX_CONTROLLER_ACTIVE)
                        std::printf("; %s buttons %03x trigger %.2f stick %+.2f %+.2f", hand ? "right" : "left", c.buttons, c.trigger,
                                    c.thumbstick[0], c.thumbstick[1]);
                }
                std::printf("; epoch %u\n", tracking.recenter_epoch);
                encoded = dropped = skipped = 0;
                heldMs = 0;
            }
            if (!(config.flags & RCAX_CONFIG_HEADSET_CONNECTED) || !tracking.sample_id) continue;

            uint32_t image = 0;
            while (image < chains[0].images.size() &&
                   std::any_of(chains.begin(), chains.end(), [&](const Swapchain& c) { return c.images[image].frame != 0; }))
                image++;
            if (image == chains[0].images.size()) {
                skipped++;
                continue;
            }

            RcaxFrameSubmit frame{};
            frame.frame_id = ++frameId;
            frame.predicted_display_time_ns = tracking.predicted_display_time_ns;
            frame.tracking_sample_id = tracking.sample_id;
            frame.recenter_epoch = tracking.recenter_epoch;
            frame.head = tracking.hmd.pose;
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            for (int eye = 0; eye < 2; eye++) {
                const Swapchain& chain = chains[options.separate ? eye : 0];
                RcaxPose inHead = config.eye_in_head[eye];
                if (tracking.ipd > 0) inHead.position[0] = (eye ? 0.5f : -0.5f) * tracking.ipd;
                RcaxFrameEye& e = frame.eye[eye];
                e.swapchain_id = chain.id;
                e.image_index = image;
                e.x = !options.separate && eye ? int32_t(eyeWidth) : 0;
                e.width = eyeWidth;
                e.height = eyeHeight;
                e.pose = Compose(tracking.hmd.pose, inHead);
                e.fov = config.fov[eye];

                Scene scene{};
                std::memcpy(scene.orientation, e.pose.orientation, sizeof(scene.orientation));
                std::memcpy(scene.position, e.pose.position, sizeof(scene.position));
                const float tangents[4] = {std::tan(e.fov.left), std::tan(e.fov.right), std::tan(e.fov.up), std::tan(e.fov.down)};
                std::memcpy(scene.tangents, tangents, sizeof(tangents));
                scene.origin[0] = uint32_t(e.x);
                scene.size[0] = eyeWidth;
                scene.size[1] = eyeHeight;
                scene.linear = options.half;
                // Even balls are blue, odd ones orange: left and right.
                const auto ball = [&](int index, const float* at, float radius) {
                    std::memcpy(scene.ball[index], at, 3 * sizeof(float));
                    scene.ball[index][3] = radius;
                };
                for (int hand = 0; hand < 2; hand++) {
                    if (tracking.hand[hand].flags & RCAX_HAND_ACTIVE) {
                        const int joints[] = {0, 5, 10, 15, 20, 25};  // the palm and the finger tips
                        for (int k = 0; k < 6; k++)
                            ball(2 * k + hand, tracking.hand[hand].joints[joints[k]].pose.position, k ? 0.01f : 0.03f);
                    } else if (tracking.controller[hand].flags & RCAX_CONTROLLER_ACTIVE) {
                        ball(hand, tracking.controller[hand].grip.pose.position, 0.04f);
                        // Ten centimetres along where it points.
                        const RcaxPose tip = Compose(tracking.controller[hand].aim.pose, {{0, 0, 0, 1}, {0, 0, -0.1f}});
                        ball(2 + hand, tip.position, 0.012f);
                    }
                }
                scene.balls = kMaxBalls;
                [encoder setTexture:chain.images[image].texture atIndex:0];
                [encoder setBytes:&scene length:sizeof(scene) atIndex:0];
                const NSUInteger w = pipeline.threadExecutionWidth, h = pipeline.maxTotalThreadsPerThreadgroup / w;
                [encoder dispatchThreadgroups:MTLSizeMake((eyeWidth + w - 1) / w, (eyeHeight + h - 1) / h, 1)
                        threadsPerThreadgroup:MTLSizeMake(w, h, 1)];
            }
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];  // the contract: the images are finished when they are handed over
            for (Swapchain& chain : chains) chain.images[image].frame = frameId;
            frame.submit_time_ns = NowNs();
            submitted[frameId] = frame.submit_time_ns;
            bridge.Send(RCAX_MSG_FRAME_SUBMIT, frame);

            for (int hand = 0; hand < 2; hand++) {
                const RcaxController& c = tracking.controller[hand];
                const bool now = (c.flags & RCAX_CONTROLLER_ACTIVE) && c.trigger > 0.7f;
                if (now && !pulled[hand]) bridge.Send(RCAX_MSG_HAPTIC_EVENT, RcaxHapticEvent{uint32_t(hand), 0.6f, 0, 0, 60'000'000});
                pulled[hand] = now;
            }
        }
        bridge.Send(RCAX_MSG_SESSION_STATE, RcaxSessionState{0, 0});
        bridge.Send(RCAX_MSG_BYE, nullptr, 0);
        std::printf("%llu frames submitted.\n", (unsigned long long)frameId);
    }
    return 0;
}
