// Where a decoded picture is within its texture. Hardware decoders pad their buffers (1080 rows
// become 1088, widths go up to the GPU's alignment), and the texture covers all of a buffer.
#pragma once

namespace rv {

struct VideoCrop {
    // Texture coordinate of a point of the picture: offset + (0..1 across the picture) * scale.
    // Exactly the picture's size: each of its pixels then falls on one pixel of a layer of the
    // same size. (Up to 1.2.x the scale was half a pixel short next to padding, which kept the
    // padding out but shrank the whole picture by that half pixel. Every pixel of the layer was
    // a mix of two, more so towards the padded edge: 1080 rows blurred from top to bottom.)
    float offset[2] = {0, 0}, scale[2] = {1, 1};
    // What keeps the padding out instead: no sample is taken beyond these, half a pixel inside
    // the picture, where bilinear filtering can't reach past its edge.
    float least[2] = {0, 0}, most[2] = {1, 1};
    // One pixel of the picture, in texture coordinates. 0 while that isn't known.
    float texel[2] = {0, 0};

    // From the buffer's size and the visible rectangle within it, in pixels.
    void Set(float bufferW, float bufferH, float left, float top, float right, float bottom) {
        offset[0] = left / bufferW;
        offset[1] = top / bufferH;
        scale[0] = (right - left) / bufferW;
        scale[1] = (bottom - top) / bufferH;
        least[0] = (left + 0.5f) / bufferW;
        least[1] = (top + 0.5f) / bufferH;
        most[0] = (right - 0.5f) / bufferW;
        most[1] = (bottom - 0.5f) / bufferH;
        texel[0] = 1.f / bufferW;
        texel[1] = 1.f / bufferH;
    }
    bool operator==(const VideoCrop& o) const {
        for (int i = 0; i < 2; i++)
            if (offset[i] != o.offset[i] || scale[i] != o.scale[i] || texel[i] != o.texel[i]) return false;
        return true;
    }
};

}  // namespace rv
