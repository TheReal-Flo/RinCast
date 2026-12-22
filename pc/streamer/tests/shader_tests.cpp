// Runs the compositor's Metal kernel (platform/mac/vr_composite.metal) on the CPU: the text the
// Mac compiles, as C++ with the few Metal types it uses (metal_shim/metal_stdlib).
#include <functional>

#include "check.h"
#include "metal_stdlib"  // here, so that the kernel's own #include does nothing inside the namespace
#include "platform/mac/vr_composite_params.h"

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 5030 5222)  // [[texture(0)]] means nothing in C++
#elif defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-attributes"
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#endif
namespace {
#include "platform/mac/vr_composite.metal"
}  // namespace
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#elif defined(__clang__)
#pragma clang diagnostic pop
#else
#pragma GCC diagnostic pop
#endif
#undef kernel
#undef constant

namespace {

struct Result {
    Image luma, chroma;
};

VrCompositeParams Params(uint32_t eyeWidth, uint32_t eyeHeight, float imageWidth, float imageHeight) {
    VrCompositeParams p{};
    for (int eye = 0; eye < 2; eye++) {
        p.rect[eye][2] = imageWidth;
        p.rect[eye][3] = imageHeight;
    }
    p.density[0] = p.density[1] = 1;
    p.eyeWidth = eyeWidth;
    p.eyeHeight = eyeHeight;
    return p;
}

Result Run(Image& left, Image& right, const VrCompositeParams& p) {
    Result r{Image(p.eyeWidth * 2, p.eyeHeight), Image(p.eyeWidth, p.eyeHeight / 2)};
    // Whole threadgroups: some blocks lie outside the picture.
    for (uint y = 0; y < p.eyeHeight / 2 + 5; y++)
        for (uint x = 0; x < p.eyeWidth + 7; x++)
            VrComposite({&left}, {&right}, {&r.luma}, {&r.chroma}, p, {x, y});
    for (const int n : r.luma.writes) CHECK(n == 1);
    for (const int n : r.chroma.writes) CHECK(n == 1);
    return r;
}

Image Fill(uint w, uint h, const std::function<float4(uint, uint)>& f) {
    Image image(w, h);
    for (uint y = 0; y < h; y++)
        for (uint x = 0; x < w; x++) image.At(x, y) = f(x, y);
    return image;
}
Image Flat(uint w, uint h, float r, float g, float b) {
    return Fill(w, h, [&](uint, uint) { return float4(r, g, b, 1); });
}

void TestColours() {
    const struct {
        float r, g, b, y, u, v;  // BT.709 limited range, 8-bit
    } known[] = {
        {0, 0, 0, 16, 128, 128},         {1, 1, 1, 235, 128, 128},
        {1, 0, 0, 62.56f, 102.33f, 240}, {0, 1, 0, 172.63f, 41.67f, 26.26f},
        {0, 0, 1, 31.81f, 240, 117.74f}, {0.5f, 0.5f, 0.5f, 125.5f, 128, 128},
    };
    for (const auto& k : known) {
        Image left = Flat(8, 4, k.r, k.g, k.b), right = Flat(8, 4, 0, 0, 0);
        auto p = Params(8, 4, 8, 4);
        auto r = Run(left, right, p);
        CHECK_NEAR(r.luma.At(3, 2).x * 255, k.y, 0.02);
        CHECK_NEAR(r.chroma.At(1, 1).x * 255, k.u, 0.02);
        CHECK_NEAR(r.chroma.At(1, 1).y * 255, k.v, 0.02);
        CHECK_NEAR(r.luma.At(12, 1).x * 255, 16, 0.02);  // the right eye beside it
        // 10-bit: whole codes, in the high bits of 16.
        p.tenBit = 1;
        r = Run(left, right, p);
        const float raw = r.luma.At(3, 2).x * 65535;
        CHECK_NEAR(raw / 64, std::floor(k.y * 4 + 0.5f), 0.51);
        CHECK_NEAR(std::fmod(raw + 0.01f, 64.f), 0, 0.05);
        CHECK_NEAR(r.chroma.At(1, 1).y * 65535 / 64, k.v * 4, 0.6);
    }
    // Linear light is encoded, also above 1.
    Image linear = Flat(4, 4, 0.5f, 0.5f, 0.5f), bright = Flat(4, 4, 7, 7, 7);
    auto p = Params(4, 4, 4, 4);
    p.linear[0] = p.linear[1] = 1;
    const auto r = Run(linear, bright, p);
    CHECK_NEAR(r.luma.At(0, 0).x * 255, 0.735357 * 219 + 16, 0.02);
    CHECK_NEAR(r.luma.At(4, 0).x * 255, 235, 0.02);
}

// Every pixel tells where it came from: red along x, green along y.
void TestPlacement() {
    constexpr uint kW = 64, kH = 32;
    // Both eyes in one image, with something else around them.
    Image both = Fill(200, 60, [](uint x, uint y) {
        const bool l = x >= 10 && x < 10 + kW && y >= 5 && y < 5 + kH, r = x >= 100 && x < 100 + kW && y >= 20 && y < 20 + kH;
        if (l) return float4(float(x - 10) / 255, float(y - 5) / 255, 0, 1);
        if (r) return float4(0, float(y - 20) / 255, float(x - 100) / 255, 1);
        return float4(1, 1, 1, 1);
    });
    auto p = Params(kW, kH, kW, kH);
    p.rect[0][0] = 10, p.rect[0][1] = 5;
    p.rect[1][0] = 100, p.rect[1][1] = 20;
    auto r = Run(both, both, p);
    for (uint y = 0; y < kH; y++)
        for (uint x = 0; x < kW; x++) {
            // Same size: every pixel as it is, and nothing of what's next to the rectangle.
            const float yl = (0.2126f * float(x) + 0.7152f * float(y)) / 255 * 219 + 16;
            const float yr = (0.0722f * float(x) + 0.7152f * float(y)) / 255 * 219 + 16;
            if (std::fabs(r.luma.At(x, y).x * 255 - yl) > 0.01f || std::fabs(r.luma.At(kW + x, y).x * 255 - yr) > 0.01f) {
                CHECK(!"a pixel is in the wrong place");
                return;
            }
        }
    // At another size: still nothing from outside.
    for (const uint32_t size : {24u, 48u, 100u}) {
        Image frame = Fill(80, 80, [](uint x, uint y) {
            const bool in = x >= 8 && x < 72 && y >= 8 && y < 72;
            return in ? float4(0, 0, 0, 1) : float4(1, 1, 1, 1);
        });
        auto q = Params(size, size, 64, 64);
        for (int eye = 0; eye < 2; eye++) q.rect[eye][0] = q.rect[eye][1] = 8;
        const auto s = Run(frame, frame, q);
        for (const auto& c : s.luma.pixels) CHECK_NEAR(c.x * 255, 16, 0.01);
    }
    // Twice the size, in a one-pixel checkerboard: grey, not a pattern of its own.
    Image fine = Fill(128, 128, [](uint x, uint y) {
        const float v = float((x + y) & 1);
        return float4(v, v, v, 1);
    });
    const auto grey = Run(fine, fine, Params(64, 64, 128, 128));
    for (const auto& c : grey.luma.pixels) CHECK_NEAR(c.x * 255, 125.5, 1);
}

void TestFoveation() {
    // A ramp along each axis: the picture shows which part of the eye each pixel holds.
    constexpr uint kFull = 1000, kPacked = 700;
    Image ramp = Fill(kFull, 8, [](uint x, uint) { return float4((float(x) + 0.5f) / kFull, 0, 0, 1); });
    auto p = Params(kPacked, 8, kFull, 8);
    p.foveaSize = 0.45f;
    p.density[0] = (float(kPacked) / kFull - p.foveaSize) / (1 - p.foveaSize);
    p.fovea[0][0] = 0.2f;
    p.fovea[1][0] = 0.4f;
    p.fovea[0][1] = p.fovea[1][1] = 0.3f;
    const auto r = Run(ramp, ramp, p);
    for (int eye = 0; eye < 2; eye++) {
        // rc::VrFoveationMetadata, from the headset's side: where a part of the eye is in the picture.
        const float a = p.fovea[eye][0], F = p.foveaSize, s = p.density[0];
        const auto squeeze = [&](float u) {
            const float at = u < a ? u * s : u < a + F ? a * s + (u - a) : a * s + F + (u - a - F) * s;
            return at / (F + (1 - F) * s);
        };
        for (uint x = 4; x < kPacked - 4; x++) {
            const float u = (r.luma.At(uint(eye) * kPacked + x, 4).x * 255 - 16) / 219 / 0.2126f;
            CHECK_NEAR(squeeze(u) * kPacked, float(x) + 0.5f, 0.6);
        }
    }
    // Inside the square every pixel of the eye has one of its own.
    const uint middle = uint((0.4f * p.density[0] + 0.2f) / (p.foveaSize + (1 - p.foveaSize) * p.density[0]) * kPacked);
    const float step = r.luma.At(kPacked + middle + 1, 4).x - r.luma.At(kPacked + middle, 4).x;
    CHECK_NEAR(step * 255 / 219 / 0.2126 * kFull, 1, 0.02);
}

}  // namespace

void RunShaderTests() {
    TestColours();
    TestPlacement();
    TestFoveation();
    std::printf("compositor's kernel done\n");
}
