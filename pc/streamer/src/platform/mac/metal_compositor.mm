#include "platform/mac/metal_compositor.h"

#import <Foundation/Foundation.h>

#include <cstring>

#include "platform/mac/metal_device.h"
#include "platform/mac/vr_composite_params.h"
#include "rc/platform.h"
#include "vr_composite_metal.h"  // made from vr_composite.metal by pc/mac/CMakeLists.txt

namespace rcs {

MetalCompositor::~MetalCompositor() { Clear(); }

void MetalCompositor::Clear() {
    if (m_cache) CFRelease(m_cache);
    if (m_pool) CVPixelBufferPoolRelease(m_pool);
    m_cache = nullptr;
    m_pool = nullptr;
    m_pipeline = nil;
    m_queue = nil;
}

bool MetalCompositor::Init(const Layout& layout) {
    Clear();
    m_layout = layout;
    id<MTLDevice> device = SharedMetalDevice();
    if (!device || !layout.eyeWidth || !layout.eyeHeight) return false;
    m_queue = [device newCommandQueue];

    // Compiled here rather than when RinCast is built: that takes Xcode's Metal toolchain, which
    // the command line tools don't have. It takes a moment, before the first frame.
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:@(kVrCompositeMetal) options:nil error:&error];
    id<MTLFunction> function = [library newFunctionWithName:@"VrComposite"];
    if (function) m_pipeline = [device newComputePipelineStateWithFunction:function error:&error];
    if (!m_pipeline) {
        RC_LOGE("VR: the compositor's kernel didn't compile: %s", error ? error.localizedDescription.UTF8String : "no such function");
        return false;
    }

    NSDictionary* written = @{(id)kCVMetalTextureUsage: @(MTLTextureUsageShaderWrite)};
    if (CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, (__bridge CFDictionaryRef)written, &m_cache) != kCVReturnSuccess) {
        RC_LOGE("VR: no Metal texture cache");
        return false;
    }
    NSDictionary* pictures = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(PixelFormat()),
        (id)kCVPixelBufferWidthKey: @(layout.eyeWidth * 2),
        (id)kCVPixelBufferHeightKey: @(layout.eyeHeight),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
    };
    // One being composited, one waiting, one being encoded.
    NSDictionary* pool = @{(id)kCVPixelBufferPoolMinimumBufferCountKey: @3};
    if (CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)pool, (__bridge CFDictionaryRef)pictures, &m_pool) !=
        kCVReturnSuccess) {
        RC_LOGE("VR: no pictures of %ux%u", layout.eyeWidth * 2, layout.eyeHeight);
        return false;
    }
    return true;
}

CVMetalTextureRef MetalCompositor::Plane(CVPixelBufferRef picture, size_t plane, MTLPixelFormat format) {
    CVMetalTextureRef texture = nullptr;
    const CVReturn made = CVMetalTextureCacheCreateTextureFromImage(
        kCFAllocatorDefault, m_cache, picture, nullptr, format, CVPixelBufferGetWidthOfPlane(picture, plane),
        CVPixelBufferGetHeightOfPlane(picture, plane), plane, &texture);
    return made == kCVReturnSuccess ? texture : nullptr;
}

CVPixelBufferRef MetalCompositor::Compose(const Eye eyes[2], const float fovea[2][2]) {
    if (!m_pipeline || !m_pool || !eyes[0].texture || !eyes[1].texture) return nullptr;
    VrCompositeParams params{};
    params.eyeWidth = m_layout.eyeWidth;
    params.eyeHeight = m_layout.eyeHeight;
    params.tenBit = m_layout.tenBit;
    params.density[0] = params.density[1] = 1;
    if (m_layout.foveaSize > 0) {
        const float F = m_layout.foveaSize;
        params.foveaSize = F;
        params.density[0] = (float(m_layout.eyeWidth) / float(m_layout.fullEyeWidth) - F) / (1 - F);
        params.density[1] = (float(m_layout.eyeHeight) / float(m_layout.fullEyeHeight) - F) / (1 - F);
        std::memcpy(params.fovea, fovea, sizeof(params.fovea));
    }
    for (int eye = 0; eye < 2; eye++) {
        std::memcpy(params.rect[eye], eyes[eye].rect, sizeof(params.rect[eye]));
        params.linear[eye] = eyes[eye].linear;
    }

    CVPixelBufferRef picture = nullptr;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, m_pool, &picture) != kCVReturnSuccess || !picture) return nullptr;
    // What the kernel makes, and what the encoder is told to write: so it converts nothing.
    CVBufferSetAttachment(picture, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(picture, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(picture, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);

    CVMetalTextureRef luma = Plane(picture, 0, m_layout.tenBit ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm);
    CVMetalTextureRef chroma = Plane(picture, 1, m_layout.tenBit ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm);
    bool done = false;
    if (luma && chroma) {
        id<MTLCommandBuffer> commands = [m_queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:m_pipeline];
        [encoder setTexture:eyes[0].texture atIndex:0];
        [encoder setTexture:eyes[1].texture atIndex:1];
        [encoder setTexture:CVMetalTextureGetTexture(luma) atIndex:2];
        [encoder setTexture:CVMetalTextureGetTexture(chroma) atIndex:3];
        [encoder setBytes:&params length:sizeof(params) atIndex:0];
        // Whole threadgroups, which every GPU takes; the kernel ignores what's past the edges.
        const NSUInteger w = m_pipeline.threadExecutionWidth, h = m_pipeline.maxTotalThreadsPerThreadgroup / w;
        const NSUInteger across = m_layout.eyeWidth, down = m_layout.eyeHeight / 2;  // blocks of 2x2
        [encoder dispatchThreadgroups:MTLSizeMake((across + w - 1) / w, (down + h - 1) / h, 1) threadsPerThreadgroup:MTLSizeMake(w, h, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        done = commands.status == MTLCommandBufferStatusCompleted;
        if (!done)
            RC_LOGW("VR: compositing failed: %s", commands.error ? commands.error.localizedDescription.UTF8String : "no reason given");
    }
    if (luma) CFRelease(luma);
    if (chroma) CFRelease(chroma);
    if (!done) {
        CVPixelBufferRelease(picture);
        return nullptr;
    }
    return picture;
}

}  // namespace rcs
