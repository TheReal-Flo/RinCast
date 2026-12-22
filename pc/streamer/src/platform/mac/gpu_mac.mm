// The GPU on macOS, from Metal: the one the system prefers, which is what VideoToolbox uses.
#include "gpu.h"

#include "platform/mac/metal_device.h"

namespace rcs {

id<MTLDevice> SharedMetalDevice() {
    static const id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    return device;
}

GpuInfo DescribeGpu() {
    GpuInfo info;
    @autoreleasepool {
        id<MTLDevice> device = SharedMetalDevice();
        info.name = device ? device.name.UTF8String : "GPU";
        if (device) info.dedicatedVram = device.hasUnifiedMemory ? 0 : device.recommendedMaxWorkingSetSize;
    }
    return info;
}

}  // namespace rcs
