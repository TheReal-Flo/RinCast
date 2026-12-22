#include "platform/mac/axrb_surfaces_mac.h"

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <unistd.h>

#include <map>
#include <string>
#include <utility>

#include "platform/mac/metal_device.h"
#include "rc/platform.h"

namespace rcs {

namespace {

using SurfaceRef = std::shared_ptr<std::remove_pointer_t<IOSurfaceRef>>;

SurfaceRef Own(IOSurfaceRef surface) {
    return SurfaceRef(surface, [](IOSurfaceRef s) {
        if (s) CFRelease(s);
    });
}

struct Format {
    MTLPixelFormat texture;
    OSType surface;
    size_t bytes;  // per pixel
};
bool FormatOf(uint32_t format, Format& out) {
    switch (format) {
        case RCAX_FORMAT_BGRA8_UNORM: out = {MTLPixelFormatBGRA8Unorm, kCVPixelFormatType_32BGRA, 4}; return true;
        case RCAX_FORMAT_RGBA16_FLOAT: out = {MTLPixelFormatRGBA16Float, kCVPixelFormatType_64RGBAHalf, 8}; return true;
        case RCAX_FORMAT_RGBA8_UNORM: out = {MTLPixelFormatRGBA8Unorm, kCVPixelFormatType_32RGBA, 4}; return true;
        default: return false;
    }
}

class MacSurfaceImporter : public axrb::SurfaceImporter {
   public:
    MacSurfaceImporter() {
        // A name of this process's own, so two streamers don't get each other's surfaces. launchd
        // gives it to whoever checks in first; it needs no launch agent.
        const std::string name = "app.rincast.axrb-bridge." + std::to_string(getpid());
        const kern_return_t kr = bootstrap_check_in(bootstrap_port, name.c_str(), &m_port);
        if (kr != KERN_SUCCESS) {
            RC_LOGW("AXRB bridge: no Mach service (%s); taking surfaces by their id only", bootstrap_strerror(kr));
            m_port = MACH_PORT_NULL;
            return;
        }
        m_service = name;
        // The client sends all of a swapchain's surfaces before it says so on the socket. A port
        // queues 5 messages unless told otherwise, and the client would wait for us forever.
        mach_port_limits_t limits{};
        limits.mpl_qlimit = MACH_PORT_QLIMIT_LARGE;
        mach_port_set_attributes(mach_task_self(), m_port, MACH_PORT_LIMITS_INFO, reinterpret_cast<mach_port_info_t>(&limits),
                                 MACH_PORT_LIMITS_INFO_COUNT);
    }

    ~MacSurfaceImporter() override {
        if (m_port != MACH_PORT_NULL) mach_port_mod_refs(mach_task_self(), m_port, MACH_PORT_RIGHT_RECEIVE, -1);
    }

    std::string MachService() const override { return m_service; }

    uint32_t Formats() const override {
        return (1u << RCAX_FORMAT_BGRA8_UNORM) | (1u << RCAX_FORMAT_RGBA16_FLOAT) | (1u << RCAX_FORMAT_RGBA8_UNORM);
    }

    void Reset() override {
        m_received.clear();
        // What the client before still had in the queue. (The next one doesn't know its token yet.)
        for (int i = 0; i < 1024 && m_port != MACH_PORT_NULL && Receive(0, 0); i++) {
        }
    }

    RcaxSwapchainResult Import(const RcaxSwapchainRegister& info, uint64_t sessionToken,
                               std::vector<std::shared_ptr<axrb::Surface>>& images) override {
        Format format;
        if (!FormatOf(info.format, format)) return RCAX_SWAPCHAIN_BAD_FORMAT;
        if (info.transfer == RCAX_TRANSFER_MACH_PORT && !ReceiveAll(info, sessionToken)) {
            RC_LOGW("AXRB bridge: not every surface of swapchain %u arrived by Mach port", info.swapchain_id);
            return RCAX_SWAPCHAIN_BAD_SURFACE;
        }
        for (uint32_t i = 0; i < info.image_count; i++) {
            SurfaceRef surface;
            if (info.transfer == RCAX_TRANSFER_MACH_PORT) {
                auto received = m_received.extract({info.swapchain_id, i});
                if (received) surface = std::move(received.mapped());
            } else {
                surface = Own(IOSurfaceLookup(info.surface_id[i]));
            }
            if (!surface) return RCAX_SWAPCHAIN_BAD_SURFACE;
            const size_t width = IOSurfaceGetWidth(surface.get()), height = IOSurfaceGetHeight(surface.get());
            if (width < info.width || height < info.height) {
                RC_LOGW("AXRB bridge: a surface of swapchain %u is %zux%zu, not %ux%u", info.swapchain_id, width, height, info.width,
                        info.height);
                return RCAX_SWAPCHAIN_BAD_ARGUMENT;
            }
            // How the pixels are laid out must fit; the format the surface itself names need not,
            // some graphics layers leave it out.
            if (IOSurfaceGetPlaneCount(surface.get()) > 1 || IOSurfaceGetBytesPerElement(surface.get()) != format.bytes)
                return RCAX_SWAPCHAIN_BAD_FORMAT;
            if (const OSType named = IOSurfaceGetPixelFormat(surface.get()); named && named != format.surface)
                RC_LOGW("AXRB bridge: swapchain %u says format %u, its surface %08x", info.swapchain_id, info.format, unsigned(named));

            MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format.texture
                                                                                                 width:width
                                                                                                height:height
                                                                                             mipmapped:NO];
            // Its storage mode stays the default: shared on Apple's GPUs, managed on Intel Macs'.
            // Metal refuses a surface with the other one.
            descriptor.usage = MTLTextureUsageShaderRead;
            auto image = std::make_shared<MetalSurface>();
            image->texture = [SharedMetalDevice() newTextureWithDescriptor:descriptor iosurface:surface.get() plane:0];
            image->surface = std::move(surface);
            if (!image->texture) return RCAX_SWAPCHAIN_BAD_SURFACE;
            images.push_back(std::move(image));
        }
        return RCAX_SWAPCHAIN_REGISTERED;
    }

   private:
    // They were sent before SWAPCHAIN_REGISTER, so they are in the queue already; the time is for a
    // client that does it the other way round.
    bool ReceiveAll(const RcaxSwapchainRegister& info, uint64_t token) {
        if (m_port == MACH_PORT_NULL) return false;
        const int64_t end = rc::NowNs() + 500'000'000;
        for (;;) {
            uint32_t have = 0;
            for (uint32_t i = 0; i < info.image_count; i++) have += uint32_t(m_received.count({info.swapchain_id, i}));
            if (have == info.image_count) return true;
            const int64_t left = end - rc::NowNs();
            if (left <= 0 || !Receive(token, mach_msg_timeout_t(left / 1'000'000 + 1))) return false;
        }
    }

    // One message, of whatever swapchain; false when none came in time. Anybody of this user can
    // send to the service, so only messages with this connection's token count (0: none do).
    bool Receive(uint64_t token, mach_msg_timeout_t timeoutMs) {
        union {
            RcaxMachSurfaceReceive in;
            uint8_t room[1024];  // one that is a little longer is thrown away below, not left in the queue
        } buffer{};
        RcaxMachSurfaceMessage& m = buffer.in.message;
        const kern_return_t kr = mach_msg(&m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, mach_msg_size_t(sizeof(buffer)), m_port,
                                          timeoutMs, MACH_PORT_NULL);
        if (kr == MACH_RCV_TOO_LARGE) return true;  // the kernel threw it away
        if (kr != KERN_SUCCESS) return false;
        const bool surfaceMessage = m.header.msgh_id == RCAX_MACH_MESSAGE_ID && (m.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
                                    m.header.msgh_size >= sizeof(RcaxMachSurfaceMessage) && m.body.msgh_descriptor_count == 1 &&
                                    m.surface.type == MACH_MSG_PORT_DESCRIPTOR;
        if (surfaceMessage && token && m.tag.magic == RCAX_MAGIC && m.tag.version == RCAX_VERSION && m.tag.session_token == token &&
            m.tag.image_index < RCAX_MAX_SWAPCHAIN_IMAGES && m_received.size() < 256) {
            if (IOSurfaceRef surface = IOSurfaceLookupFromMachPort(m.surface.name))
                m_received[{m.tag.swapchain_id, m.tag.image_index}] = Own(surface);
        }
        mach_msg_destroy(&m.header);  // every right it carried; the surface has its own reference
        return true;
    }

    mach_port_t m_port = MACH_PORT_NULL;
    std::string m_service;
    std::map<std::pair<uint32_t, uint32_t>, SurfaceRef> m_received;  // swapchain and image, until registered
};

}  // namespace

std::unique_ptr<axrb::SurfaceImporter> axrb::CreateSurfaceImporter() { return std::make_unique<MacSurfaceImporter>(); }

}  // namespace rcs
