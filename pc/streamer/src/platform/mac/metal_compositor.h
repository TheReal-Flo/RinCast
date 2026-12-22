// Puts both eyes of a frame side by side into the picture VideoToolbox encodes ('420v', or 'x420'
// for 10 bits), on the GPU and without copying the frame: the eyes are read from the client's
// IOSurfaces and the picture is an IOSurface too, which the encoder reads.
#pragma once

#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>

#include <cstdint>

namespace rcs {

class MetalCompositor {
   public:
    struct Layout {
        uint32_t eyeWidth = 0, eyeHeight = 0;  // of the picture, per eye; even
        bool tenBit = false;
        // Foveated (see Foveator): the full-density share of each eye, and the size an eye has
        // unsqueezed. 0: not foveated.
        float foveaSize = 0;
        uint32_t fullEyeWidth = 0, fullEyeHeight = 0;
    };
    struct Eye {
        id<MTLTexture> texture = nil;
        float rect[4] = {};   // x, y, width, height in the texture; y = 0 is the top row
        bool linear = false;  // linear light instead of sRGB-encoded values
    };

    MetalCompositor() = default;
    ~MetalCompositor();
    MetalCompositor(const MetalCompositor&) = delete;
    MetalCompositor& operator=(const MetalCompositor&) = delete;

    bool Init(const Layout& layout);
    // The finished picture, to be released by the caller; null when it failed. The GPU no longer
    // reads the eyes when this returns. fovea: per eye, where the full-density square starts.
    CVPixelBufferRef Compose(const Eye eyes[2], const float fovea[2][2]) CF_RETURNS_RETAINED;
    OSType PixelFormat() const {
        return m_layout.tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    }

   private:
    void Clear();
    CVMetalTextureRef Plane(CVPixelBufferRef picture, size_t plane, MTLPixelFormat format) CF_RETURNS_RETAINED;

    Layout m_layout;
    id<MTLCommandQueue> m_queue = nil;
    id<MTLComputePipelineState> m_pipeline = nil;
    CVMetalTextureCacheRef m_cache = nullptr;
    CVPixelBufferPoolRef m_pool = nullptr;
};

}  // namespace rcs
