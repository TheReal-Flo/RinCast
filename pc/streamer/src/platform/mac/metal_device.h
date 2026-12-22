// The GPU that AXRB's images are opened on and frames are composited on: textures of one device
// object can't be used with another's.
#pragma once

#import <Metal/Metal.h>

namespace rcs {

id<MTLDevice> SharedMetalDevice();  // gpu_mac.mm

}  // namespace rcs
