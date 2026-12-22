// What the compositor tells vr_composite.metal about a frame. The same text is compiled as C++ and
// as Metal: 4-byte values only, so both lay it out alike.
#ifndef RINCAST_VR_COMPOSITE_PARAMS_H
#define RINCAST_VR_COMPOSITE_PARAMS_H

#ifndef __METAL_VERSION__
#include <cstdint>
#endif

struct VrCompositeParams {
    float rect[2][4];     // each eye's rectangle in its image: x, y, width, height in pixels
    float fovea[2][2];    // where each eye's full-density square starts (rc::VrFoveationMetadata)
    float foveaSize;      // its share of the eye's picture; 0: not foveated
    float density[2];     // of the rest, along x and y
    uint32_t eyeWidth;    // of the packed picture, per eye; even
    uint32_t eyeHeight;   // even
    uint32_t linear[2];   // the eye's image holds linear light (RGBA16F), not sRGB-encoded values
    uint32_t tenBit;      // 'x420' instead of '420v'
};

#endif
