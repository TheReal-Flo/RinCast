// AXRB's images on macOS: IOSurfaces, opened as Metal textures. No pixel is copied.
#pragma once

#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

#include <memory>
#include <type_traits>

#include "vr/axrb/axrb_session.h"

namespace rcs {

struct MetalSurface : axrb::Surface {
    std::shared_ptr<std::remove_pointer_t<IOSurfaceRef>> surface;
    id<MTLTexture> texture = nil;
};

}  // namespace rcs
