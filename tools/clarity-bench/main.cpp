// clarity-bench: how much of a game's detail reaches the headset's display, and where it is lost.
//
// Draws a test scene (text, fine lines, a resolution star, texture) the way a game would at the
// stream's resolution, runs it through the streamer's own steps (the driver's scaling, foveated
// encoding, colour conversion, the encoder), decodes it with ffmpeg, and then does what the
// headset does: stretches a foveated frame back and resamples the picture for the display, as
// the headset's compositor does behind the lenses. The result is compared with the same scene
// drawn straight at the display's pixels.
//
//   clarity-bench [--scale 1.0 | --eye 2080x2208] [--ss 1.0] [--foveated [--fovea 0.6] [--density 0.5]]
//                 [--no-snap] [--old-shrink] [--codec hevc|av1|h264] [--mbps 150] [--fps 90] [--frames 45]
//                 [--preset N] [--no-split] [--no-aq] [--two-pass] [--ten-bit] [--no-lens-qp]
//                 [--no-encode] [--padded] [--old-crop] [--sharpen 0.5] [--layer 1.5] [--gsr]
//                 [--speed 20 | --step 1,1] [--ppd 25] [--brief]
//                 [--out <folder>] [--label <text>]
//
// --scale    the stream's size per eye against the panel (2064x2208, a Quest 3)
// --ss       what the game renders at, against the stream (SteamVR's resolution setting)
// --no-snap, --old-shrink  as up to 1.2.x: the fovea wherever the lens centre falls, and a game
//            picture of another size than the stream's averaged down, or stretched with one
//            bilinear sample a pixel
// --no-encode  skips the encoder: what scaling and chroma subsampling alone cost
// --padded   the headset's decoder pads its buffers (as it does for 1080 rows); --old-crop
//            samples them the way the headset did up to 1.2.x
// --sharpen  the headset's sharpening, 0..1
// --layer    the headset's Upscaling: its layer's size against the stream's (--gsr: with the
//            upscaler it had up to 1.2.x)
// --step     the scene moves by whole display pixels a frame, and shimmer is measured: how
//            much the error at one place of the scene changes from frame to frame
// --speed    how fast the head turns, in degrees a second (0: a still picture)
//
// Prints one line per window of the display that is compared: its centre (straight ahead), 22
// degrees to the side and 40 degrees to the side. PSNR and SSIM say how close the picture is;
// "detail" is how much fine contrast is left (100% = all of it, more = oversharpened).
// Needs ffmpeg on the PATH.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../../pc/streamer/src/encode/color_convert.h"
#include "../../pc/streamer/src/encode/encoder.h"
#include "../../pc/streamer/src/gpu.h"
#include "../../pc/streamer/src/stream/foveator.h"
#include "layer_blit.h"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb/stb_truetype.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb/stb_image_write.h"
#include "rc/platform.h"

using namespace rcs;

namespace {

constexpr int kTile = 1024;        // the scene repeats every kTile master pixels
constexpr float kMasterPerDisplay = 2.f;  // master pixels per display pixel, at the centre

// ---------------------------------------------------------------------------------------------
// The scene: one tile, repeated. Gamma-encoded RGBA.
// ---------------------------------------------------------------------------------------------

struct Tile {
    std::vector<uint8_t> px = std::vector<uint8_t>(size_t(kTile) * kTile * 4, 255);
    void Set(int x, int y, float r, float g, float b, float a = 1) {
        if (x < 0 || y < 0 || x >= kTile || y >= kTile) return;
        uint8_t* p = &px[(size_t(y) * kTile + x) * 4];
        const float c[3] = {r, g, b};
        for (int i = 0; i < 3; i++) p[i] = uint8_t(std::clamp(p[i] * (1 - a) + c[i] * 255 * a, 0.f, 255.f) + 0.5f);
    }
};

float Hash(int x, int y, int seed) {
    uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(seed) * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xFFFF) / 65535.f;
}

// Value noise that repeats every `period` cells.
float Noise(float x, float y, int period, int seed) {
    const int xi = int(std::floor(x)), yi = int(std::floor(y));
    const float fx = x - xi, fy = y - yi;
    const float sx = fx * fx * (3 - 2 * fx), sy = fy * fy * (3 - 2 * fy);
    const auto at = [&](int ix, int iy) { return Hash(((ix % period) + period) % period, ((iy % period) + period) % period, seed); };
    const float a = at(xi, yi) + (at(xi + 1, yi) - at(xi, yi)) * sx;
    const float b = at(xi, yi + 1) + (at(xi + 1, yi + 1) - at(xi, yi + 1)) * sx;
    return a + (b - a) * sy;
}

void DrawText(Tile& t, const stbtt_fontinfo& font, const char* text, float x, float y, float pixelHeight, float r, float g,
              float b) {
    const float scale = stbtt_ScaleForPixelHeight(&font, pixelHeight);
    int ascent, descent, gap;
    stbtt_GetFontVMetrics(&font, &ascent, &descent, &gap);
    float pen = x;
    for (const char* c = text; *c; c++) {
        int advance, bearing, w, h, ox, oy;
        stbtt_GetCodepointHMetrics(&font, *c, &advance, &bearing);
        const float shift = pen - std::floor(pen);
        unsigned char* bmp = stbtt_GetCodepointBitmapSubpixel(&font, scale, scale, shift, 0, *c, &w, &h, &ox, &oy);
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++)
                t.Set(int(std::floor(pen)) + ox + i, int(y + ascent * scale) + oy + j, r, g, b, bmp[j * w + i] / 255.f);
        stbtt_FreeBitmap(bmp, nullptr);
        pen += advance * scale;
    }
}

bool MakeTile(Tile& t, const std::string& fontPath) {
    // A textured surface: several octaves, some colour.
    for (int y = 0; y < kTile; y++) {
        for (int x = 0; x < kTile; x++) {
            float n = 0, amp = 0.5f;
            for (int o = 0, cells = 8; o < 7; o++, cells *= 2, amp *= 0.62f)
                n += (Noise(x * float(cells) / kTile, y * float(cells) / kTile, cells, o) - 0.5f) * amp;
            const float v = std::clamp(0.45f + n * 0.9f, 0.f, 1.f);
            const float tint = Noise(x * 4.f / kTile, y * 4.f / kTile, 4, 99);
            uint8_t* p = &t.px[(size_t(y) * kTile + x) * 4];
            p[0] = uint8_t(std::clamp(v * (0.85f + 0.3f * tint), 0.f, 1.f) * 255);
            p[1] = uint8_t(v * 255);
            p[2] = uint8_t(std::clamp(v * (1.15f - 0.3f * tint), 0.f, 1.f) * 255);
            p[3] = 255;
        }
    }
    std::ifstream f(fontPath, std::ios::binary);
    std::vector<unsigned char> ttf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    stbtt_fontinfo font;
    if (ttf.empty() || !stbtt_InitFont(&font, ttf.data(), 0)) {
        std::printf("can't read the font %s\n", fontPath.c_str());
        return false;
    }
    // Text panels. Heights are in display pixels (a master pixel is half of one).
    const auto panel = [&](int x0, int y0, int w, int h, float r, float g, float b) {
        for (int y = y0; y < y0 + h; y++)
            for (int x = x0; x < x0 + w; x++) t.Set(x, y, r, g, b);
    };
    static const float kHeights[] = {9, 11, 13, 16, 20, 26, 34};
    static const char* kLines[] = {"The quick brown fox jumps over the lazy dog 0123456789",
                                   "Sphinx of black quartz, judge my vow: 48,215 m",
                                   "Health 87  Ammo 24/120  Objective 350 m", "Pack my box with five dozen jugs",
                                   "Settings  Inventory  Map", "RinCast 1.3", "Clarity"};
    panel(24, 24, 480, 470, 0.92f, 0.92f, 0.9f);
    panel(520, 24, 480, 470, 0.06f, 0.07f, 0.09f);
    float y = 34;
    for (int i = 0; i < 7; i++) {
        const float h = kHeights[i] * kMasterPerDisplay;
        DrawText(t, font, kLines[i], 34, y, h, 0.05f, 0.05f, 0.06f);
        // Light on dark, and the last three in colours that only differ in chroma or mostly so.
        const float c[3] = {i == 4 ? 1.f : i == 6 ? 0.2f : 0.93f, i == 4 ? 0.25f : i == 6 ? 0.9f : 0.93f, i == 4 ? 0.2f : i == 6 ? 0.4f : 0.9f};
        DrawText(t, font, kLines[i], 530, y, h, c[0], c[1], c[2]);
        y += h * 1.25f;
    }
    // A resolution star: 48 spokes, finer towards the middle.
    const float cx = 256, cy = 768, radius = 215;
    for (int py = int(cy - radius); py <= int(cy + radius); py++) {
        for (int px = int(cx - radius); px <= int(cx + radius); px++) {
            const float dx = px + 0.5f - cx, dy = py + 0.5f - cy, r = std::sqrt(dx * dx + dy * dy);
            if (r > radius) continue;
            const float s = 0.5f + 0.5f * std::sin(std::atan2(dy, dx) * 48);
            // Below the finest a master pixel can hold, grey.
            const float fade = std::clamp((r - 10) / 20, 0.f, 1.f);
            const float v = 0.5f + (s - 0.5f) * fade;
            t.Set(px, py, v, v, v);
        }
    }
    // Thin lines, like wires and edges of far geometry: 1 and 2 display pixels wide, at angles.
    panel(520, 520, 480, 480, 0.55f, 0.62f, 0.72f);
    for (int k = 0; k < 14; k++) {
        const float angle = (k * 13 + 2) * 3.14159265f / 180, width = (k % 2 ? 1.f : 2.f) * kMasterPerDisplay;
        const float ox = 760 + (k - 7) * 30.f, oy = 760;
        const float nx = std::cos(angle), ny = std::sin(angle);
        for (int py = 530; py < 990; py++)
            for (int px = 530; px < 990; px++) {
                const float d = std::fabs((px + 0.5f - ox) * nx + (py + 0.5f - oy) * ny);
                const float a = std::clamp(width / 2 - d + 0.5f, 0.f, 1.f);
                if (a > 0) t.Set(px, py, k % 3 == 0 ? 0.95f : 0.08f, k % 3 == 0 ? 0.95f : 0.08f, k % 3 == 0 ? 0.9f : 0.1f, a);
            }
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Shaders
// ---------------------------------------------------------------------------------------------

bool g_tenBit = false;  // --ten-bit: TEN_BIT in the shaders
const char* kShaders = R"(
#ifndef TEN_BIT
#define TEN_BIT 0
#endif
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 c = float2((id << 1) & 2, id & 2);
    V o; o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = c; return o;
}
SamplerState clampLinear : register(s0);
SamplerState wrapLinear : register(s1);
cbuffer C : register(b0) {
    float4 a;
    float4 b;
    float4 c;
    float4 d;
};

// The scene, as seen through pixels of any size: every pixel averages what it covers.
// a: tangent of pixel (0,0)'s corner (xy), tangent per pixel (zw). b: the scene's shift (xy),
// tile repeats per tangent (z), samples per side (w).
Texture2D master : register(t0);
float4 psScene(V i) : SV_Target {
    const float2 corner = a.xy + (i.pos.xy - 0.5) * a.zw;
    const int n = int(b.w);
    float4 sum = 0;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            sum += master.SampleLevel(wrapLinear, (corner + (float2(x, y) + 0.5) / n * a.zw + b.xy) * b.z, 0);
    return sum / (n * n);
}

// The SteamVR driver's copy of the game's picture into the stream's frame as it was up to 1.2.x,
// averaging what a pixel covers (--old-shrink). The one in use is rcvr::kLayerBlitShader.
Texture2D tex : register(t0);
float4 psDriverOld(V i) : SV_Target {
    float w, h;
    tex.GetDimensions(w, h);
    const float2 covered = float2(abs(ddx(i.uv.x)) * w, abs(ddy(i.uv.y)) * h);
    if (covered.x <= 1.05 && covered.y <= 1.05) return tex.Sample(clampLinear, i.uv);
    const float2 step = max(covered, 1.0) / (4.0 * float2(w, h));
    float4 sum = 0;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            sum += tex.SampleLevel(clampLinear, i.uv + (float2(x, y) - 1.5) * step, 0);
    return sum / 16;
}

// The headset drawing a decoded frame into its layer (kBlitExtFs there).
// a: fovea start (left x, y, right x, y). b: fovea size, density x, y, foveated. c: crop offset
// (xy) and scale (zw). d: 1 / visible size in texels (xy), ten-bit (z), sharpening (w).
Texture2D<float> texY : register(t0);
Texture2D<float2> texUV : register(t1);
float FoveaAxis(float u, float s0, float s) {
    float F = b.x;
    float e = u < s0 ? u * s : u < s0 + F ? s0 * s + (u - s0) : s0 * s + F + (u - s0 - F) * s;
    return e / (F + (1.0 - F) * s);
}
float2 Foveate(float2 uv) {
    if (b.w == 0) return uv;
    float eye = uv.x < 0.5 ? 0.0 : 1.0;
    float2 s0 = eye < 0.5 ? a.xy : a.zw;
    float x = FoveaAxis(uv.x * 2.0 - eye, s0.x, b.y);
    return float2((x + eye) * 0.5, FoveaAxis(uv.y, s0.y, b.z));
}
float3 Video(float2 uv) {
    // Never into the padding: half a texel inside the picture, a whole one for chroma.
    const float2 texel = d.xy * c.zw, t = c.xy + uv * c.zw;
    float y = texY.SampleLevel(clampLinear, clamp(t, c.xy + 0.5 * texel, c.xy + c.zw - 0.5 * texel), 0);
    float2 cbcr = texUV.SampleLevel(clampLinear, clamp(t, c.xy + texel, c.xy + c.zw - texel), 0);
    if (TEN_BIT) {  // P010: 10-bit codes in the upper bits, 64..940 and 512 +- 448
        y = (y * 65535.0 / 64.0 - 64.0) / 876.0;
        cbcr = (cbcr * 65535.0 / 64.0 - 512.0) / 896.0;
    } else {
        y = (y - 16.0 / 255.0) * (255.0 / 219.0);
        cbcr = (cbcr - 128.0 / 255.0) * (255.0 / 224.0);
    }
    return saturate(float3(y + 1.5748 * cbcr.y, y - 0.1873 * cbcr.x - 0.4681 * cbcr.y, y + 1.8556 * cbcr.x));
}
// Whether the frame has every pixel of this point (FullDetail in the headset's scene.cpp).
bool FullDetail(float2 uv) {
    if (b.w == 0) return true;
    float eye = uv.x < 0.5 ? 0.0 : 1.0;
    float2 s0 = eye < 0.5 ? a.xy : a.zw;
    float2 p = float2(uv.x * 2.0 - eye, uv.y);
    return all(p >= s0) && all(p < s0 + b.x);
}
float CatmullRom(float x) {
    x = abs(x);
    return x < 1 ? 1.5 * x * x * x - 2.5 * x * x + 1 : x < 2 ? -0.5 * x * x * x + 2.5 * x * x - 4 * x + 2 : 0;
}
float4 psHeadset(V i) : SV_Target {
    const float2 uv = Foveate(i.uv);
    // Where a foveated frame was squeezed (VideoStretched on the headset): one bilinear sample
    // and no sharpening, or with Upscaling (d.z) a Catmull-Rom filter.
    if (!FullDetail(i.uv)) {
        if (d.z == 0) return float4(Video(uv), 1);
        const float2 at = uv / d.xy - 0.5, base = floor(at), f = at - base;
        float3 sum = 0;
        for (int y = -1; y <= 2; y++)
            for (int x = -1; x <= 2; x++) sum += Video((base + float2(x, y) + 0.5) * d.xy) * CatmullRom(x - f.x) * CatmullRom(y - f.y);
        return float4(saturate(sum), 1);
    }
    float3 g = Video(uv);
    if (d.w > 0) {
        // Contrast-adaptive sharpening (see kSharpenFs in the headset's scene.cpp).
        const float3 n = Video(uv + float2(0, -d.y)), s = Video(uv + float2(0, d.y));
        const float3 w = Video(uv + float2(-d.x, 0)), e = Video(uv + float2(d.x, 0));
        const float3 lo = min(g, min(min(n, s), min(w, e))), hi = max(g, max(max(n, s), max(w, e)));
        const float3 amount = sqrt(saturate(min(lo, 1.0 - hi) / max(hi, 1e-4)));
        const float3 k = amount * -(d.w * 0.2);
        g = saturate((g + (n + s + w + e) * k) / (1.0 + 4.0 * k));
    }
    return float4(g, 1);
}

// The headset's upscaler up to 1.2.x (--gsr): Snapdragon Game Super Resolution 1, Copyright (c)
// 2025 Qualcomm Innovation Center, Inc., BSD-3-Clause, from the picture kept at its own size.
// a: 1 / width, 1 / height, width, height of that picture.
Texture2D kept : register(t0);
float fastLanczos2(float x) {
    float wA = x - 4.0;
    float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}
float2 weightY(float dx, float dy, float cc, float sd) {
    float x = ((dx * dx) + (dy * dy)) * 0.55 + saturate(abs(cc) * sd);
    float w = fastLanczos2(x);
    return float2(w, w * cc);
}
float4 psGsr(V i) : SV_Target {
    const float edgeThreshold = 8.0 / 255.0, edgeSharpness = 2.0;
    float4 color;
    color.xyz = kept.SampleLevel(clampLinear, i.uv, 0).xyz;
    color.w = 0;
    float2 imgCoord = (i.uv * a.zw) + float2(-0.5, 0.5);
    float2 imgCoordPixel = floor(imgCoord);
    float2 coord = imgCoordPixel * a.xy;
    float2 pl = imgCoord - imgCoordPixel;
    float4 left = kept.GatherGreen(clampLinear, coord);
    float edgeVote = abs(left.z - left.y) + abs(color.y - left.y) + abs(color.y - left.z);
    if (edgeVote > edgeThreshold) {
        coord.x += a.x;
        float4 right = kept.GatherGreen(clampLinear, coord + float2(a.x, 0.0));
        float4 upDown;
        upDown.xy = kept.GatherGreen(clampLinear, coord + float2(0.0, -a.y)).wz;
        upDown.zw = kept.GatherGreen(clampLinear, coord + float2(0.0, a.y)).yx;
        float mean = (left.y + left.z + right.x + right.w) * 0.25;
        left = left - mean;
        right = right - mean;
        upDown = upDown - mean;
        color.w = color.y - mean;
        float sum = abs(left.x) + abs(left.y) + abs(left.z) + abs(left.w) + abs(right.x) + abs(right.y) + abs(right.z) +
                    abs(right.w) + abs(upDown.x) + abs(upDown.y) + abs(upDown.z) + abs(upDown.w);
        float sd = 2.181818 / sum;
        float2 aWY = weightY(pl.x, pl.y + 1.0, upDown.x, sd);
        aWY += weightY(pl.x - 1.0, pl.y + 1.0, upDown.y, sd);
        aWY += weightY(pl.x - 1.0, pl.y - 2.0, upDown.z, sd);
        aWY += weightY(pl.x, pl.y - 2.0, upDown.w, sd);
        aWY += weightY(pl.x + 1.0, pl.y - 1.0, left.x, sd);
        aWY += weightY(pl.x, pl.y - 1.0, left.y, sd);
        aWY += weightY(pl.x, pl.y, left.z, sd);
        aWY += weightY(pl.x + 1.0, pl.y, left.w, sd);
        aWY += weightY(pl.x - 1.0, pl.y - 1.0, right.x, sd);
        aWY += weightY(pl.x - 2.0, pl.y - 1.0, right.y, sd);
        aWY += weightY(pl.x - 2.0, pl.y, right.z, sd);
        aWY += weightY(pl.x - 1.0, pl.y, right.w, sd);
        float finalY = aWY.y / aWY.x;
        float maxY = max(max(left.y, left.z), max(right.x, right.w));
        float minY = min(min(left.y, left.z), min(right.x, right.w));
        finalY = clamp(edgeSharpness * finalY, minY, maxY);
        float deltaY = clamp(finalY - color.w, -23.0 / 255.0, 23.0 / 255.0);
        color.xyz = saturate(color.xyz + deltaY);
    }
    return float4(color.xyz, 1);
}
// The upscaler as it is now: Catmull-Rom (kEnlargeFs in scene.cpp).
float4 psCubic(V i) : SV_Target {
    const float2 at = i.uv * a.zw - 0.5, base = floor(at), f = at - base;
    float3 sum = 0;
    for (int y = -1; y <= 2; y++)
        for (int x = -1; x <= 2; x++)
            sum += kept.SampleLevel(clampLinear, (base + float2(x, y) + 0.5) * a.xy, 0).xyz * CatmullRom(x - f.x) * CatmullRom(y - f.y);
    return float4(saturate(sum), 1);
}

// The headset's compositor: the layer, seen through the display's pixels.
// a: tangent of display pixel (0,0)'s corner (xy), tangent per display pixel (zw).
// b: the eye's field of view (left, right, up, down tangents). c.x: the eye (0 or 1).
Texture2D layer : register(t0);
// c.y: sharpening at this stage, as a compositor would do it (--display-sharpen), with
// neighbours one pixel of the layer away (c.zw).
float4 psDisplay(V i) : SV_Target {
    const float2 t = a.xy + i.pos.xy * a.zw;
    const float2 uv = float2((t.x + b.x) / (b.x + b.y), (t.y + b.z) / (b.z + b.w));
    const float2 at = float2((uv.x + c.x) * 0.5, uv.y);
    float4 g = layer.SampleLevel(clampLinear, at, 0);
    if (c.y > 0) {
        const float4 n = layer.SampleLevel(clampLinear, at - float2(0, c.w), 0), s = layer.SampleLevel(clampLinear, at + float2(0, c.w), 0);
        const float4 w = layer.SampleLevel(clampLinear, at - float2(c.z, 0), 0), e = layer.SampleLevel(clampLinear, at + float2(c.z, 0), 0);
        const float4 lo = min(g, min(min(n, s), min(w, e))), hi = max(g, max(max(n, s), max(w, e)));
        const float4 k = sqrt(saturate(min(lo, 1.0 - hi) / max(hi, 1e-4))) * -(c.y * 0.2);
        g = saturate((g + (n + s + w + e) * k) / (1.0 + 4.0 * k));
    }
    return g;
}
)";

struct Gpu {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11SamplerState> clampLinear, wrapLinear;
    ComPtr<ID3D11Buffer> cb;

    ComPtr<ID3D11PixelShader> Pixel(const char* entry) {
        const std::string source = std::string("#define TEN_BIT ") + (g_tenBit ? "1\n" : "0\n") + kShaders;
        auto blob = CompileShader(source.c_str(), entry, "ps_5_0");
        ComPtr<ID3D11PixelShader> ps;
        if (blob) dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &ps);
        if (!ps) {
            std::printf("shader %s didn't compile\n", entry);
            std::exit(1);
        }
        return ps;
    }
    bool Init() {
        auto blob = CompileShader(kShaders, "vs", "vs_5_0");
        if (!blob) return false;
        dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &vs);
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        dev->CreateSamplerState(&sd, &clampLinear);
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        dev->CreateSamplerState(&sd, &wrapLinear);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 64;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &cb));
    }
    ComPtr<ID3D11Texture2D> Texture(UINT w, UINT h, DXGI_FORMAT format, UINT bind, const void* data = nullptr, UINT pitch = 0) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA init{data, pitch, 0};
        ComPtr<ID3D11Texture2D> t;
        if (FAILED(dev->CreateTexture2D(&td, data ? &init : nullptr, &t))) {
            std::printf("texture %ux%u (format %u) failed\n", w, h, unsigned(format));
            std::exit(1);
        }
        return t;
    }
    ComPtr<ID3D11ShaderResourceView> View(ID3D11Texture2D* t, DXGI_FORMAT format) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> v;
        dev->CreateShaderResourceView(t, &sd, &v);
        return v;
    }
    ComPtr<ID3D11RenderTargetView> Target(ID3D11Texture2D* t, DXGI_FORMAT format) {
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = format;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> v;
        dev->CreateRenderTargetView(t, &rd, &v);
        return v;
    }
    // One full-screen pass into `viewport` of the target.
    void Pass(ID3D11PixelShader* ps, ID3D11RenderTargetView* rtv, const D3D11_VIEWPORT& vp, const float constants[16],
              ID3D11ShaderResourceView* t0, ID3D11ShaderResourceView* t1 = nullptr, ID3D11VertexShader* vertex = nullptr) {
        ctx->UpdateSubresource(cb.Get(), 0, nullptr, constants, 0, 0);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(nullptr);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(nullptr, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vertex ? vertex : vs.Get(), nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
        ctx->PSSetShader(ps, nullptr, 0);
        ID3D11ShaderResourceView* views[2] = {t0, t1};
        ctx->PSSetShaderResources(0, 2, views);
        ID3D11SamplerState* samplers[2] = {clampLinear.Get(), wrapLinear.Get()};
        ctx->PSSetSamplers(0, 2, samplers);
        ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* none[2] = {};
        ctx->PSSetShaderResources(0, 2, none);
        ID3D11RenderTargetView* noTarget = nullptr;
        ctx->OMSetRenderTargets(1, &noTarget, nullptr);
    }
    // Rows of a texture's first plane (and for NV12 / P010 the second), tightly packed.
    std::vector<uint8_t> Read(ID3D11Texture2D* t, UINT bytesPerPixel, bool withChroma = false) {
        D3D11_TEXTURE2D_DESC td;
        t->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.MiscFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        dev->CreateTexture2D(&td, nullptr, &staging);
        ctx->CopyResource(staging.Get(), t);
        D3D11_MAPPED_SUBRESOURCE m{};
        ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m);
        const UINT rows = withChroma ? td.Height * 3 / 2 : td.Height;
        std::vector<uint8_t> out(size_t(td.Width) * bytesPerPixel * rows);
        for (UINT r = 0; r < rows; r++)
            std::memcpy(&out[size_t(r) * td.Width * bytesPerPixel], static_cast<const uint8_t*>(m.pData) + size_t(r) * m.RowPitch,
                        size_t(td.Width) * bytesPerPixel);
        ctx->Unmap(staging.Get(), 0);
        return out;
    }
};

// ---------------------------------------------------------------------------------------------
// Comparison
// ---------------------------------------------------------------------------------------------

struct Scores {
    double psnr = 0, ssim = 0, detail = 0;
};

std::vector<float> Luma(const std::vector<uint8_t>& rgba) {
    std::vector<float> y(rgba.size() / 4);
    for (size_t i = 0; i < y.size(); i++) y[i] = 0.2126f * rgba[i * 4] + 0.7152f * rgba[i * 4 + 1] + 0.0722f * rgba[i * 4 + 2];
    return y;
}

Scores Compare(const std::vector<uint8_t>& shown, const std::vector<uint8_t>& truth, int n) {
    const std::vector<float> a = Luma(shown), b = Luma(truth);
    Scores s;
    double se = 0;
    for (size_t i = 0; i < a.size(); i++) se += double(a[i] - b[i]) * (a[i] - b[i]);
    s.psnr = 10 * std::log10(255.0 * 255.0 / std::max(1e-9, se / double(a.size())));
    // Fine contrast: differences between neighbouring pixels.
    double ga = 0, gb = 0;
    for (int y = 0; y < n - 1; y++)
        for (int x = 0; x < n - 1; x++) {
            const size_t i = size_t(y) * n + x;
            ga += std::pow(a[i + 1] - a[i], 2) + std::pow(a[i + n] - a[i], 2);
            gb += std::pow(b[i + 1] - b[i], 2) + std::pow(b[i + n] - b[i], 2);
        }
    s.detail = 100 * std::sqrt(ga / std::max(1e-9, gb));
    // SSIM over 8x8 windows, every 4 pixels.
    double sum = 0;
    int count = 0;
    for (int y = 0; y + 8 <= n; y += 4)
        for (int x = 0; x + 8 <= n; x += 4) {
            double ma = 0, mb = 0, va = 0, vb = 0, cov = 0;
            for (int j = 0; j < 8; j++)
                for (int i = 0; i < 8; i++) {
                    ma += a[size_t(y + j) * n + x + i];
                    mb += b[size_t(y + j) * n + x + i];
                }
            ma /= 64;
            mb /= 64;
            for (int j = 0; j < 8; j++)
                for (int i = 0; i < 8; i++) {
                    const double da = a[size_t(y + j) * n + x + i] - ma, db = b[size_t(y + j) * n + x + i] - mb;
                    va += da * da;
                    vb += db * db;
                    cov += da * db;
                }
            va /= 63;
            vb /= 63;
            cov /= 63;
            const double c1 = 6.5025, c2 = 58.5225;
            sum += (2 * ma * mb + c1) * (2 * cov + c2) / ((ma * ma + mb * mb + c1) * (va + vb + c2));
            count++;
        }
    s.ssim = sum / count;
    return s;
}

uint32_t Align32(double v) { return std::max<uint32_t>(32, uint32_t((v + 16) / 32) * 32); }

}  // namespace

int main(int argc, char** argv) {
    // A Quest 3: panel, field of view (left, right, up, down tangents of the left eye), and
    // how many display pixels a degree gets at the centre.
    const uint32_t panelW = 2064, panelH = 2208;
    const float fovLeft[4] = {1.376f, 0.839f, 0.966f, 1.428f};
    double ppd = 25;
    double scale = 1.0, ss = 1.0;
    uint32_t eyeW = 0, eyeH = 0;
    bool foveated = false, snap = true, encode = true, padded = false, oldCrop = false, lensQp = true;
    float fovea = Foveator::kFixedFoveaSize, density = 0.5f, sharpen = 0;
    double speed = 20;
    int frames = 45;
    bool oldShrink = false, brief = false;
    // The headset's Upscaling: its layer's size against the stream's. Earlier behaviour: GSR as
    // the upscaler, one bilinear sample where a foveated frame is stretched back.
    float layerScale = 1;
    bool gsr = false;
    // Experiments: the driver's resize kernel (its stretch against the ratio, its lobes), and
    // sharpening at the compositor's stage, which a Quest does itself.
    float kernel = 0, lobes = 0, displaySharpen = 0;
    int stepX = 0, stepY = 0;  // --step: the scene moves by whole display pixels a frame (and shimmer is measured)
    EncoderConfig ec;
    ec.codec = rc::VideoCodec::HEVC;
    ec.fps = 90;
    ec.bitrateKbps = 150000;
    std::string outDir, label, fontPath = "third_party/fonts/Inter-Medium.ttf";
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--scale") scale = std::stod(next());
        else if (a == "--eye") std::sscanf(next().c_str(), "%ux%u", &eyeW, &eyeH);
        else if (a == "--ss") ss = std::stod(next());
        else if (a == "--foveated") foveated = true;
        else if (a == "--fovea") fovea = std::stof(next());
        else if (a == "--density") density = std::stof(next());
        else if (a == "--no-snap") snap = false;
        else if (a == "--old-shrink") oldShrink = true;
        else if (a == "--brief") brief = true;
        else if (a == "--step") std::sscanf(next().c_str(), "%d,%d", &stepX, &stepY);
        else if (a == "--kernel") kernel = std::stof(next());
        else if (a == "--lobes") lobes = std::stof(next());
        else if (a == "--layer") layerScale = std::stof(next());
        else if (a == "--gsr") gsr = true;
        else if (a == "--display-sharpen") displaySharpen = std::stof(next());
        else if (a == "--codec") {
            const std::string c = next();
            ec.codec = c == "av1" ? rc::VideoCodec::AV1 : c == "h264" ? rc::VideoCodec::H264 : rc::VideoCodec::HEVC;
        } else if (a == "--mbps") ec.bitrateKbps = uint32_t(std::stoi(next()) * 1000);
        else if (a == "--fps") ec.fps = std::stof(next());
        else if (a == "--frames") frames = std::stoi(next());
        else if (a == "--preset") ec.preset = std::stoi(next());
        else if (a == "--no-split") ec.splitFrame = false;
        else if (a == "--no-aq") ec.adaptiveQuant = false;
        else if (a == "--two-pass") ec.twoPass = true;
        else if (a == "--ten-bit") g_tenBit = ec.tenBit = true;
        else if (a == "--no-lens-qp") lensQp = false;
        else if (a == "--no-encode") encode = false;
        else if (a == "--padded") padded = true;
        else if (a == "--old-crop") oldCrop = true;
        else if (a == "--sharpen") sharpen = std::stof(next());
        else if (a == "--speed") speed = std::stod(next());
        else if (a == "--ppd") ppd = std::stod(next());
        else if (a == "--out") outDir = next();
        else if (a == "--label") label = next();
        else if (a == "--font") fontPath = next();
        else {
            std::printf("unknown option %s\n", a.c_str());
            return 2;
        }
    }
    if (!eyeW) {
        eyeW = Align32(panelW * scale);
        eyeH = Align32(panelH * scale);
    }
    const uint32_t gameW = uint32_t(eyeW * ss + 0.5) & ~1u, gameH = uint32_t(eyeH * ss + 0.5) & ~1u;
    const uint32_t encEyeW = foveated ? Foveator::EncodedSize(eyeW, fovea, density) : eyeW;
    const uint32_t encEyeH = foveated ? Foveator::EncodedSize(eyeH, fovea, density) : eyeH;
    const uint32_t encW = encEyeW * 2, encH = encEyeH;

    Tile tile;
    if (!MakeTile(tile, fontPath)) return 1;

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Gpu g;
    auto adapter = PreferredAdapter();
    DXGI_ADAPTER_DESC ad{};
    adapter->GetDesc(&ad);
    g.dev = CreateDevice(adapter.Get(), &g.ctx);
    if (!g.dev || !g.Init()) return 1;
    auto psScene = g.Pixel("psScene"), psDriverOld = g.Pixel("psDriverOld"), psHeadset = g.Pixel("psHeadset"),
         psDisplay = g.Pixel("psDisplay"), psGsr = g.Pixel("psGsr"), psCubic = g.Pixel("psCubic");
    // The driver's own shader.
    ComPtr<ID3D11VertexShader> layerVs;
    ComPtr<ID3D11PixelShader> layerPs, layerResize;
    {
        auto v = CompileShader(rcvr::kLayerBlitShader, "vs", "vs_5_0"), p = CompileShader(rcvr::kLayerBlitShader, "ps", "ps_5_0"),
             sh = CompileShader(rcvr::kLayerBlitShader, "psResize", "ps_5_0");
        if (!v || !p || !sh) return 1;
        g.dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &layerVs);
        g.dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &layerPs);
        g.dev->CreatePixelShader(sh->GetBufferPointer(), sh->GetBufferSize(), nullptr, &layerResize);
    }

    const UINT kTarget = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    auto master = g.Texture(kTile, kTile, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D11_BIND_SHADER_RESOURCE, tile.px.data(), kTile * 4);
    auto masterView = g.View(master.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    // The game's eye picture, the stream's frame (both eyes) as the driver hands it over, the
    // headset's layer.
    auto game = g.Texture(gameW, gameH, DXGI_FORMAT_R8G8B8A8_TYPELESS, kTarget);
    auto gameTarget = g.Target(game.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    auto gameView = g.View(game.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    auto slot = g.Texture(eyeW * 2, eyeH, DXGI_FORMAT_R8G8B8A8_TYPELESS, kTarget);
    auto slotTarget = g.Target(slot.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    // Resizing takes two steps: across into this, then down into the frame (DrawLayer in the driver).
    auto between = g.Texture(eyeW, gameH, DXGI_FORMAT_R16G16B16A16_FLOAT, kTarget);
    auto betweenTarget = g.Target(between.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
    auto betweenView = g.View(between.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
    const uint32_t layerW = uint32_t(eyeW * layerScale + 0.5f) * 2, layerH = uint32_t(eyeH * layerScale + 0.5f);
    auto layer = g.Texture(layerW, layerH, DXGI_FORMAT_R8G8B8A8_TYPELESS, kTarget);
    auto layerTarget = g.Target(layer.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
    // Upscaling (--layer): the picture at its own size first (KeepVideo on the headset).
    auto kept = g.Texture(eyeW * 2, eyeH, DXGI_FORMAT_R8G8B8A8_UNORM, kTarget);
    auto keptTarget = g.Target(kept.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
    auto keptView = g.View(kept.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
    auto layerView = g.View(layer.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);

    // The display: tangent per pixel at the centre, and the windows of it that are compared.
    const double displayPerTan = ppd * 57.29578;
    const float masterPerTan = float(displayPerTan * kMasterPerDisplay);
    constexpr int kWindow = 512;
    struct Window {
        const char* name;
        float tx, ty;  // its centre, as tangents (x to the right, y down)
    };
    const Window windows[] = {{"centre", 0, 0}, {"22 deg", -0.36f, 0.18f}, {"40 deg", -0.84f, 0.1f}};
    auto window = g.Texture(kWindow, kWindow, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, kTarget);
    auto windowTarget = g.Target(window.Get(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);

    Foveator foveator;
    float foveaStart[2][2] = {};
    if (foveated) {
        if (!foveator.Init(g.dev.Get(), eyeW, eyeH, encEyeW, encEyeH, fovea)) return 1;
        const float fov[2][4] = {{fovLeft[0], fovLeft[1], fovLeft[2], fovLeft[3]}, {fovLeft[1], fovLeft[0], fovLeft[2], fovLeft[3]}};
        for (int eye = 0; eye < 2; eye++) {
            const float u = fov[eye][0] / (fov[eye][0] + fov[eye][1]), v = fov[eye][2] / (fov[eye][2] + fov[eye][3]);
            foveaStart[eye][0] = std::clamp(u - fovea / 2, 0.f, 1.f - fovea);
            foveaStart[eye][1] = std::clamp(v - fovea / 2, 0.f, 1.f - fovea);
            if (snap) {
                foveaStart[eye][0] = Foveator::SnapStart(foveaStart[eye][0], eyeW, encEyeW, fovea);
                foveaStart[eye][1] = Foveator::SnapStart(foveaStart[eye][1], eyeH, encEyeH, fovea);
            }
        }
    }
    ColorConverter converter;
    if (!converter.Init(g.dev.Get(), encW, encH, ec.tenBit)) return 1;
    std::unique_ptr<VideoEncoder> encoder;
    ec.width = encW;
    ec.height = encH;
    ec.inputFormat = converter.Format();
    ec.foveated = lensQp;
    if (encode) {
        encoder = CreateEncoder(g.dev.Get(), ad.VendorId, ec);
        if (!encoder) return 1;
        const float fov[2][4] = {{fovLeft[0], fovLeft[1], fovLeft[2], fovLeft[3]}, {fovLeft[1], fovLeft[0], fovLeft[2], fovLeft[3]}};
        FoveaLayout layout;
        if (foveated) {
            layout.size = fovea;
            layout.density[0] = (float(encEyeW) / eyeW - fovea) / (1 - fovea);
            layout.density[1] = (float(encEyeH) / eyeH - fovea) / (1 - fovea);
            std::memcpy(layout.start, foveaStart, sizeof(layout.start));
        }
        encoder->SetFoveation(fov, layout);
    }

    // Draws frame `n` of the scene into `target`, through pixels starting at tangent (x0, y0).
    const auto pan = [&](int n, float out[2]) {
        if (stepX || stepY) {  // --step: whole display pixels a frame
            out[0] = float(n * stepX / displayPerTan);
            out[1] = float(n * stepY / displayPerTan);
            return;
        }
        const double t = n / double(ec.fps), turn = speed * 3.14159265 / 180;
        out[0] = float(turn * t * 0.83);
        out[1] = float(turn * t * 0.56);
    };
    const auto drawScene = [&](ID3D11RenderTargetView* target, UINT w, UINT h, float x0, float y0, float perPixelX,
                               float perPixelY, int n) {
        float shift[2];
        pan(n, shift);
        const int samples = std::clamp(int(std::ceil(std::max(perPixelX, perPixelY) * masterPerTan * 2)), 2, 12);
        const float c[16] = {x0, y0, perPixelX, perPixelY, shift[0], shift[1], masterPerTan / kTile, float(samples)};
        g.Pass(psScene.Get(), target, {0, 0, float(w), float(h), 0, 1}, c, masterView.Get());
    };

    const std::string tmp = (std::filesystem::temp_directory_path() / "clarity-bench").string();
    std::filesystem::create_directories(tmp);
    const std::string streamPath = tmp + (ec.codec == rc::VideoCodec::AV1 ? "/stream.ivf" : ec.codec == rc::VideoCodec::H264 ? "/stream.h264" : "/stream.h265");
    const std::string yuvPath = tmp + "/decoded.yuv";
    std::ofstream stream;
    const int compared = std::min(frames, 8);  // the last frames are the ones compared
    const UINT bytes = ec.tenBit ? 2 : 1;
    const size_t frameBytes = size_t(encW) * encH * 3 / 2 * bytes;
    std::vector<std::vector<uint8_t>> direct;  // --no-encode: the converter's output for those frames
    if (encode) {
        stream.open(streamPath, std::ios::binary);
        if (ec.codec == rc::VideoCodec::AV1) {
            // IVF, which ffmpeg reads: a file header, then a 12-byte header before every frame.
            uint8_t h[32] = {'D', 'K', 'I', 'F', 0, 0, 32, 0, 'A', 'V', '0', '1'};
            h[12] = uint8_t(encW);
            h[13] = uint8_t(encW >> 8);
            h[14] = uint8_t(encH);
            h[15] = uint8_t(encH >> 8);
            h[16] = uint8_t(ec.fps);
            h[20] = 1;
            h[24] = uint8_t(frames);
            stream.write(reinterpret_cast<const char*>(h), 32);
        }
    }
    std::vector<double> encodeMs, driverMs;
    ComPtr<ID3D11Query> disjoint, stampA, stampB;
    {
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        g.dev->CreateQuery(&qd, &disjoint);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        g.dev->CreateQuery(&qd, &stampA);
        g.dev->CreateQuery(&qd, &stampB);
    }
    size_t encodedBytes = 0;
    EncodedFrame ef;
    for (int n = 0; n < frames; n++) {
        // The game, at its own size; the driver, into both halves of the stream's frame.
        drawScene(gameTarget.Get(), gameW, gameH, -fovLeft[0], -fovLeft[2], (fovLeft[0] + fovLeft[1]) / gameW,
                  (fovLeft[2] + fovLeft[3]) / gameH, n);
        const float ratioX = float(gameW) / eyeW, ratioY = float(gameH) / eyeH;
        g.ctx->Begin(disjoint.Get());
        g.ctx->End(stampA.Get());
        for (int eye = 0; eye < 2; eye++) {
            const D3D11_VIEWPORT half{float(eye * eyeW), 0, float(eyeW), float(eyeH), 0, 1};
            const float plain[16] = {0, 0, 1, 1};
            if (oldShrink) {
                g.Pass(psDriverOld.Get(), slotTarget.Get(), half, plain, gameView.Get());
            } else if (rcvr::SameSize(float(gameW), float(eyeW)) && rcvr::SameSize(float(gameH), float(eyeH))) {
                g.Pass(layerPs.Get(), slotTarget.Get(), half, plain, gameView.Get(), nullptr, layerVs.Get());
            } else {
                const float kx = kernel > 0 ? std::max(1.f, ratioX * kernel) : rcvr::ResizeKernel(ratioX);
                const float ky = kernel > 0 ? std::max(1.f, ratioY * kernel) : rcvr::ResizeKernel(ratioY);
                const float across[16] = {0, 0, 1, 1, 1, 0, kx, lobes, 0.5f / gameW, 1 - 0.5f / gameW};
                g.Pass(layerResize.Get(), betweenTarget.Get(), {0, 0, float(eyeW), float(gameH), 0, 1}, across, gameView.Get(), nullptr, layerVs.Get());
                const float down[16] = {0, 0, 1, 1, 0, 1, ky, lobes, 0.5f / gameH, 1 - 0.5f / gameH};
                g.Pass(layerResize.Get(), slotTarget.Get(), half, down, betweenView.Get(), nullptr, layerVs.Get());
            }
        }
        g.ctx->End(stampB.Get());
        g.ctx->End(disjoint.Get());
        {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
            UINT64 ta = 0, tb = 0;
            while (g.ctx->GetData(disjoint.Get(), &dj, sizeof(dj), 0) == S_FALSE) Sleep(0);
            g.ctx->GetData(stampA.Get(), &ta, sizeof(ta), 0);
            g.ctx->GetData(stampB.Get(), &tb, sizeof(tb), 0);
            if (!dj.Disjoint && n >= 5) driverMs.push_back(double(tb - ta) / double(dj.Frequency) * 1000);
        }
        if (foveated && !foveator.Squeeze(g.ctx.Get(), slot.Get(), foveaStart)) return 1;
        if (!converter.Convert(g.ctx.Get(), foveated ? foveator.Output() : slot.Get())) return 1;
        if (!encode) {
            if (n >= frames - compared) direct.push_back(g.Read(converter.Output(), bytes, true));
            continue;
        }
        const int64_t t0 = rc::NowNs();
        if (!encoder->Encode(converter.Output(), n == 0, ef)) {
            std::printf("encoding failed at frame %d\n", n);
            return 1;
        }
        encodeMs.push_back(rc::NsToMs(rc::NowNs() - t0));
        if (n >= 10) encodedBytes += ef.data.size();
        if (ec.codec == rc::VideoCodec::AV1) {
            uint8_t h[12] = {};
            const uint32_t size = uint32_t(ef.data.size());
            std::memcpy(h, &size, 4);
            h[4] = uint8_t(n);
            stream.write(reinterpret_cast<const char*>(h), 12);
        }
        stream.write(reinterpret_cast<const char*>(ef.data.data()), std::streamsize(ef.data.size()));
    }
    std::vector<uint8_t> decoded;
    if (encode) {
        stream.close();
        encoder.reset();
        const std::string cmd = "ffmpeg -y -v error -i \"" + streamPath + "\" -vf \"select=gte(n\\," + std::to_string(frames - compared) +
                                ")\" -fps_mode passthrough -pix_fmt " + (ec.tenBit ? "p010le" : "nv12") + " -f rawvideo \"" + yuvPath + "\"";
        if (std::system(cmd.c_str()) != 0) {
            std::printf("ffmpeg failed: %s\n", cmd.c_str());
            return 1;
        }
        std::ifstream in(yuvPath, std::ios::binary);
        decoded.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        // A few hundred megabytes: not left behind.
        in.close();
        std::error_code gone;
        std::filesystem::remove(yuvPath, gone);
        std::filesystem::remove(streamPath, gone);
        if (decoded.size() < frameBytes * size_t(compared)) {
            std::printf("ffmpeg decoded %zu bytes, expected %zu\n", decoded.size(), frameBytes * size_t(compared));
            return 1;
        }
    }

    // The headset. Its decoder's buffer: padded to 64 rows and columns, or just the picture.
    const uint32_t bufW = padded ? (encW + 63) / 64 * 64 + (encW % 64 ? 0 : 64) : encW;
    const uint32_t bufH = padded ? (encH + 63) / 64 * 64 + (encH % 64 ? 0 : 64) : encH;
    float crop[4] = {0, 0, float(encW) / bufW, float(encH) / bufH};
    if (oldCrop) {
        // Up to 1.2.x: the edge next to padding pulled in by half a texel, shrinking the whole picture.
        if (bufW > encW) crop[2] = (encW - 0.5f) / bufW;
        if (bufH > encH) crop[3] = (encH - 0.5f) / bufH;
    }
    std::vector<uint8_t> plane(size_t(bufW) * bufH * 3 / 2 * bytes, uint8_t(ec.tenBit ? 0 : 0));
    Scores total[3];
    std::vector<std::vector<float>> errors;  // --step: shown minus truth in the middle window, per frame
    for (int k = 0; k < compared; k++) {
        const int n = frames - compared + k;
        const uint8_t* src = encode ? &decoded[frameBytes * size_t(k)] : direct[size_t(k)].data();
        // Into the padded buffer: luma rows, then chroma rows.
        const size_t rowBytes = size_t(encW) * bytes, bufRow = size_t(bufW) * bytes;
        for (uint32_t r = 0; r < encH; r++) std::memcpy(&plane[r * bufRow], src + r * rowBytes, rowBytes);
        const uint8_t* chroma = src + size_t(encH) * rowBytes;
        const size_t chromaAt = size_t(bufH) * bufRow;
        for (uint32_t r = 0; r < encH / 2; r++) std::memcpy(&plane[chromaAt + r * bufRow], chroma + r * rowBytes, rowBytes);
        auto texY = g.Texture(bufW, bufH, ec.tenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE,
                              plane.data(), UINT(bufRow));
        auto texUV = g.Texture(bufW / 2, bufH / 2, ec.tenBit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM,
                               D3D11_BIND_SHADER_RESOURCE, &plane[chromaAt], UINT(bufRow));
        auto viewY = g.View(texY.Get(), ec.tenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM);
        auto viewUV = g.View(texUV.Get(), ec.tenBit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM);
        const float sx = foveated ? (float(encEyeW) / eyeW - fovea) / (1 - fovea) : 1, sy = foveated ? (float(encEyeH) / eyeH - fovea) / (1 - fovea) : 1;
        const float h[16] = {foveaStart[0][0], foveaStart[0][1], foveaStart[1][0], foveaStart[1][1],
                             fovea, sx, sy, foveated ? 1.f : 0.f,
                             crop[0], crop[1], crop[2], crop[3],
                             1.f / encW, 1.f / encH, layerScale > 1.001f ? 1.f : 0.f, sharpen};
        if (layerScale > 1.001f) {
            g.Pass(psHeadset.Get(), keptTarget.Get(), {0, 0, float(eyeW * 2), float(eyeH), 0, 1}, h, viewY.Get(), viewUV.Get());
            const float up[16] = {1.f / (eyeW * 2), 1.f / eyeH, float(eyeW * 2), float(eyeH)};
            g.Pass(gsr ? psGsr.Get() : psCubic.Get(), layerTarget.Get(), {0, 0, float(layerW), float(layerH), 0, 1}, up, keptView.Get());
        } else {
            g.Pass(psHeadset.Get(), layerTarget.Get(), {0, 0, float(layerW), float(layerH), 0, 1}, h, viewY.Get(), viewUV.Get());
        }

        for (int w = 0; w < 3; w++) {
            // A window of the display, not lined up with the stream's pixels.
            const float perPixel = float(1 / displayPerTan);
            const float x0 = windows[w].tx - (kWindow / 2 + 0.37f) * perPixel, y0 = windows[w].ty - (kWindow / 2 + 0.61f) * perPixel;
            const float d[16] = {x0, y0, perPixel, perPixel, fovLeft[0], fovLeft[1], fovLeft[2], fovLeft[3],
                                 0, displaySharpen, 1.f / layerW, 1.f / layerH};
            g.Pass(psDisplay.Get(), windowTarget.Get(), {0, 0, float(kWindow), float(kWindow), 0, 1}, d, layerView.Get());
            const std::vector<uint8_t> shown = g.Read(window.Get(), 4);
            drawScene(windowTarget.Get(), kWindow, kWindow, x0, y0, perPixel, perPixel, n);
            const std::vector<uint8_t> truth = g.Read(window.Get(), 4);
            const Scores s = Compare(shown, truth, kWindow);
            if (w == 0 && (stepX || stepY)) {
                const std::vector<float> a = Luma(shown), b = Luma(truth);
                std::vector<float> e(a.size());
                for (size_t i = 0; i < e.size(); i++) e[i] = a[i] - b[i];
                errors.push_back(std::move(e));
            }
            total[w].psnr += s.psnr / compared;
            total[w].ssim += s.ssim / compared;
            total[w].detail += s.detail / compared;
            if (!outDir.empty() && k == compared - 1) {
                std::filesystem::create_directories(outDir);
                const std::string base = outDir + "/" + (label.empty() ? std::string("run") : label) + "-" + std::to_string(w);
                // The middle of the window, enlarged 2x so single display pixels can be told apart.
                constexpr int kCrop = 256;
                const auto save = [&](const std::vector<uint8_t>& img, const std::string& path) {
                    std::vector<uint8_t> big(size_t(kCrop) * 2 * kCrop * 2 * 3);
                    for (int y = 0; y < kCrop * 2; y++)
                        for (int x = 0; x < kCrop * 2; x++)
                            std::memcpy(&big[(size_t(y) * kCrop * 2 + x) * 3],
                                        &img[(size_t(y / 2 + (kWindow - kCrop) / 2) * kWindow + x / 2 + (kWindow - kCrop) / 2) * 4], 3);
                    stbi_write_png(path.c_str(), kCrop * 2, kCrop * 2, 3, big.data(), kCrop * 2 * 3);
                };
                save(shown, base + ".png");
                save(truth, outDir + "/truth-" + std::to_string(w) + ".png");
            }
        }
    }

    // Shimmer: the scene moves by (stepX, stepY) display pixels a frame, so what was at x in
    // one frame is at x - step in the next. An eye following the scene sees the error at one
    // place of it change from frame to frame; this is how much (standard deviation, in 8-bit
    // steps). Blur stays put on the scene and counts little; aliasing crawls and counts fully.
    double shimmer = -1;
    if (errors.size() >= 2) {
        const int margin = int(errors.size()) * std::max(std::abs(stepX), std::abs(stepY)) + 2;
        double sum = 0;
        size_t count = 0;
        for (int y = margin; y < kWindow - margin; y++)
            for (int x = margin; x < kWindow - margin; x++) {
                double m = 0, m2 = 0;
                for (size_t k = 0; k < errors.size(); k++) {
                    const double v = errors[k][size_t(y - int(k) * stepY) * kWindow + size_t(x - int(k) * stepX)];
                    m += v;
                    m2 += v * v;
                }
                m /= double(errors.size());
                sum += m2 / double(errors.size()) - m * m;
                count++;
            }
        shimmer = std::sqrt(sum / double(count));
    }
    if (brief) {
        // For sweeps: PSNR in the three windows, fine contrast in the middle, the encoder's time.
        std::sort(encodeMs.begin(), encodeMs.end());
        std::printf("%-34s %6.2f %6.2f %6.2f  %5.1f%%  %4.1f ms  %4.0f KB", label.c_str(), total[0].psnr, total[1].psnr, total[2].psnr,
                    total[0].detail, encodeMs.empty() ? 0.0 : encodeMs[encodeMs.size() / 2],
                    frames > 10 ? double(encodedBytes) / (frames - 10) / 1024 : 0.0);
        if (shimmer >= 0) std::printf("  shimmer %.2f", shimmer);
        std::printf("\n");
        return 0;
    }
    std::printf("%s%sstream %ux%u per eye", label.c_str(), label.empty() ? "" : ": ", eyeW, eyeH);
    if (ss != 1.0) {
        std::sort(driverMs.begin(), driverMs.end());
        std::printf(", game %ux%u (scaled in %.2f ms)", gameW, gameH, driverMs.empty() ? 0.0 : driverMs[driverMs.size() / 2]);
    }
    if (foveated) std::printf(", foveated %ux%u (fovea %.2f%s)", encEyeW, encEyeH, fovea, snap ? "" : ", not snapped");
    if (encode) {
        std::sort(encodeMs.begin(), encodeMs.end());
        std::printf(", %s %u Mbps, encode %.1f ms (p95 %.1f), %.0f KB a frame", CodecName(ec.codec), ec.bitrateKbps / 1000,
                    encodeMs[encodeMs.size() / 2], encodeMs[encodeMs.size() * 95 / 100],
                    frames > 10 ? double(encodedBytes) / (frames - 10) / 1024 : 0.0);
    } else {
        std::printf(", not encoded");
    }
    if (padded) std::printf(", padded buffer%s", oldCrop ? " (old crop)" : "");
    if (sharpen > 0) std::printf(", sharpening %.2f", sharpen);
    std::printf("\n");
    for (int w = 0; w < 3; w++)
        std::printf("  %-7s PSNR %5.2f dB  SSIM %.4f  detail %5.1f%%\n", windows[w].name, total[w].psnr, total[w].ssim, total[w].detail);
    if (shimmer >= 0) std::printf("  shimmer %.2f (how much the error at one place of the moving scene changes between frames, of 255)\n", shimmer);
    return 0;
}
