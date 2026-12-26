// The shader the SteamVR driver copies a layer (the game's picture of an eye, an overlay) into
// the stream's frame with. Here so that tools/clarity-bench measures the very same one.
#pragma once

#include <cmath>

namespace rcvr {

// SteamVR rarely renders at the stream's size: its resolution setting scales the game's
// picture (150% on a fast GPU by itself), and it rounds sizes its own way. How that picture
// is resized decides how sharp the stream is:
//   - one bilinear sample per pixel mixes neighbouring pixels whenever the sizes differ, even
//     by a few pixels (measured: 2 dB below a picture copied as it is), and skips pixels of a
//     much larger one, whose detail then shimmers;
//   - averaging everything a pixel covers is steady but soft, softer than a game rendering
//     at the stream's size to begin with (again 2 dB, at 150%);
//   - a Lanczos filter keeps what the picture's new size can hold and drops only the rest:
//     at 150% it comes out like a game rendering at the stream's size (0.05 dB below) and
//     shimmers a little less, from 225% it is sharper, and a picture that has to be enlarged
//     is 1.5 dB closer than with the bilinear sample.
// So: copied as it is at the same size (ps), and through Lanczos otherwise, one axis at a time
// (psResize across, then down, through a picture in between): 12 to 24 samples a pixel
// instead of the 64 to 144 one pass would take.
//
// Three lobes, stretched to just under the ratio: swept with tools/clarity-bench (--lobes,
// --kernel) for how close the picture is and how much it shimmers while the head turns. Two
// lobes were 0.3 dB short at every ratio. A kernel stretched less is sharper in a still
// frame but lets through detail the smaller picture can't hold, which crawls in motion.
//
// rect: uMin, vMin, uMax, vMax of the source. filter: the axis (1,0 or 0,1) and how far the
// kernel is stretched, in source pixels. edge: the least and the most a sample's coordinate
// may be along that axis, so one eye never takes from the other beside it in the same texture.
inline constexpr const char* kLayerBlitShader = R"(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
cbuffer Layer : register(b0) { float4 rect; float4 filter; float4 edge; };
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 c = float2((id << 1) & 2, id & 2);
    V o; o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = lerp(rect.xy, rect.zw, c); return o;
}
float4 ps(V i) : SV_Target { return tex.Sample(samp, i.uv); }
float Lanczos(float x, float lobes) {
    x = abs(x);
    if (x < 1e-4) return 1;
    if (x >= lobes) return 0;
    const float p = 3.14159265 * x;
    return lobes * sin(p) * sin(p / lobes) / (p * p);
}
float4 psResize(V i) : SV_Target {
    float w, h;
    tex.GetDimensions(w, h);
    const float size = dot(float2(w, h), filter.xy);
    const float at = dot(i.uv, filter.xy) * size;  // along the axis, in source pixels
    const float lobes = filter.w > 0 ? filter.w : 3;
    const int radius = min(8, int(ceil(lobes * filter.z)));
    const float first = floor(at - 0.5) - radius + 1.5;  // the centre of the first pixel taken
    float4 sum = 0;
    float weights = 0;
    for (int k = 0; k < 2 * radius; k++) {
        const float p = first + k;
        const float weight = Lanczos((p - at) / filter.z, lobes);
        // Exactly on a pixel's centre along the axis; across it, where this pixel is.
        const float along = clamp(p / size, edge.x, edge.y);
        sum += tex.SampleLevel(samp, i.uv * (1 - filter.xy) + along * filter.xy, 0) * weight;
        weights += weight;
    }
    return sum / weights;
}
)";

// How far psResize's kernel is stretched for a picture shrunk `ratio` times along an axis (1
// for one that is enlarged).
inline float ResizeKernel(float ratio) { return ratio * 0.95f > 1.f ? ratio * 0.95f : 1.f; }
// Whether `source` pixels become `target` pixels one for one.
inline bool SameSize(float source, float target) { return std::fabs(source - target) < 0.5f; }

}  // namespace rcvr
