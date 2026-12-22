// Puts both eyes of an AXRB frame side by side and converts them to what VideoToolbox encodes,
// BT.709 limited range 4:2:0, in one pass over the frame: ColorConverter and Foveator of the
// Windows streamer in one kernel.
//
// Compiled when the streamer starts (no Metal toolchain is needed to build it); the text comes
// from here through CMake. pc/streamer/tests/shader_tests.cpp compiles the same text as C++ and
// checks the pictures it makes, so keep to what tests/metal_shim/metal_stdlib knows.
#include <metal_stdlib>
using namespace metal;

constexpr sampler kSampler(coord::pixel, address::clamp_to_edge, filter::linear);

constant float3 kY = float3(0.2126f, 0.7152f, 0.0722f);
constant float3 kU = float3(-0.1146f, -0.3854f, 0.5f);
constant float3 kV = float3(0.5f, -0.4542f, -0.0458f);

// Where position e (0..1) of the packed eye is in the eye's full picture, along one axis: [0, a)
// and [a + F, 1] are kept at density s, what's between at full density.
static float Unsqueeze(float e, float a, float F, float s) {
    float p = e * (F + (1.0f - F) * s);
    if (p < a * s) return p / s;
    if (p < a * s + F) return a + (p - a * s);
    return a + F + (p - a * s - F) / s;
}

static float SrgbEncode(float c) {
    return c <= 0.0031308f ? 12.92f * c : 1.055f * metal::pow(c, 1.0f / 2.4f) - 0.055f;
}

// One pixel of the packed eye, as sRGB-encoded values.
static float3 EyePixel(texture2d<float, access::sample> image, constant VrCompositeParams& p, uint eye, float x, float y) {
    float2 origin = float2(p.rect[eye][0], p.rect[eye][1]);
    float2 size = float2(p.rect[eye][2], p.rect[eye][3]);
    float2 at = float2((x + 0.5f) / float(p.eyeWidth), (y + 0.5f) / float(p.eyeHeight));
    // How many pixels of the image one of the packed picture covers.
    float2 covers = float2(size.x / float(p.eyeWidth), size.y / float(p.eyeHeight));
    if (p.foveaSize > 0.0f) {
        float F = p.foveaSize;
        float ax = p.fovea[eye][0], ay = p.fovea[eye][1];
        float full = F + (1.0f - F) * p.density[0], fullY = F + (1.0f - F) * p.density[1];
        at.x = Unsqueeze(at.x, ax, F, p.density[0]);
        at.y = Unsqueeze(at.y, ay, F, p.density[1]);
        covers.x *= at.x < ax || at.x >= ax + F ? full / p.density[0] : full;
        covers.y *= at.y < ay || at.y >= ay + F ? fullY / p.density[1] : fullY;
    }
    // Several pixels in one: average them, or fine detail shimmers. A quarter of the stretch
    // either side of the centre, each tap filtered.
    float2 off = float2(covers.x > 1.01f ? 0.25f * covers.x : 0.0f, covers.y > 1.01f ? 0.25f * covers.y : 0.0f);
    float2 centre = float2(origin.x + at.x * size.x, origin.y + at.y * size.y);
    // Half a pixel inside: the filter must not reach into the other eye.
    float2 low = float2(origin.x + 0.5f, origin.y + 0.5f);
    float2 high = float2(origin.x + size.x - 0.5f, origin.y + size.y - 0.5f);
    float4 c;
    if (off.x == 0.0f && off.y == 0.0f) {
        c = image.sample(kSampler, clamp(centre, low, high));
    } else {
        c = image.sample(kSampler, clamp(centre + float2(-off.x, -off.y), low, high));
        c += image.sample(kSampler, clamp(centre + float2(off.x, -off.y), low, high));
        c += image.sample(kSampler, clamp(centre + float2(-off.x, off.y), low, high));
        c += image.sample(kSampler, clamp(centre + float2(off.x, off.y), low, high));
        c = c * 0.25f;
    }
    float3 rgb = float3(clamp(c.x, 0.0f, 1.0f), clamp(c.y, 0.0f, 1.0f), clamp(c.z, 0.0f, 1.0f));
    if (p.linear[eye] != 0) rgb = float3(SrgbEncode(rgb.x), SrgbEncode(rgb.y), SrgbEncode(rgb.z));
    return rgb;
}

// A limited-range 8-bit code (16..240, with fractions) as the plane's texture takes it. 10-bit
// samples sit in the high bits of 16.
static float Plane(float code, uint tenBit) {
    return tenBit != 0 ? metal::floor(code * 4.0f + 0.5f) * 64.0f / 65535.0f : code / 255.0f;
}

// Once for every 2x2 block: four luma samples and the chroma in their middle.
kernel void VrComposite(texture2d<float, access::sample> left [[texture(0)]],
                        texture2d<float, access::sample> right [[texture(1)]],
                        texture2d<float, access::write> luma [[texture(2)]],
                        texture2d<float, access::write> chroma [[texture(3)]],
                        constant VrCompositeParams& p [[buffer(0)]],
                        uint2 block [[thread_position_in_grid]]) {
    if (block.x >= p.eyeWidth || block.y * 2 >= p.eyeHeight) return;
    uint eye = block.x * 2 < p.eyeWidth ? 0 : 1;
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    for (uint dy = 0; dy < 2; dy++) {
        for (uint dx = 0; dx < 2; dx++) {
            uint2 pixel = uint2(block.x * 2 + dx, block.y * 2 + dy);
            float x = float(pixel.x - eye * p.eyeWidth), y = float(pixel.y);
            float3 rgb = eye == 0 ? EyePixel(left, p, 0, x, y) : EyePixel(right, p, 1, x, y);
            luma.write(float4(Plane(dot(rgb, kY) * 219.0f + 16.0f, p.tenBit), 0.0f, 0.0f, 1.0f), pixel);
            sum += rgb;
        }
    }
    float3 mean = sum * 0.25f;
    chroma.write(float4(Plane(dot(mean, kU) * 224.0f + 128.0f, p.tenBit), Plane(dot(mean, kV) * 224.0f + 128.0f, p.tenBit), 0.0f, 1.0f), block);
}
