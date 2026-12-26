// Foveated encoding: squeezes a VR frame (both eyes side by side) so that a square around where
// the eyes look keeps every pixel and the rest keeps half of them in each direction. The headset
// stretches it back (rc::VrFoveationMetadata describes the layout). About half the pixels to
// encode, send and decode, taken where the eye can't see detail anyway.
#pragma once

#ifdef _WIN32
#include <d3d11_4.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "../util.h"

namespace rcs {

class Foveator {
   public:
    // The share of each eye (along both axes) that keeps every pixel: around where the eyes
    // look, or, on a headset that doesn't track them, fixed where the lens is sharpest. Larger
    // then: the eyes move within the fixed square, and pancake lenses are sharp far out.
    static constexpr float kFoveaSize = 0.45f;
    static constexpr float kFixedFoveaSize = 0.6f;
    // The fixed square for a stream `scale` times the panel's size: the larger the stream, the
    // smaller the square, so the pixels go into the middle's detail instead. Not below half:
    // without eye tracking the eyes would then reach its edge.
    static float FixedFoveaSize(double scale) {
        return float(std::clamp(2.0 / std::max(scale, 0.1) - 1.0, 0.5, double(kFixedFoveaSize)));
    }
    // The squeezed eye size for a full one: the fovea, and the rest at `density` (half, usually).
    static uint32_t EncodedSize(uint32_t full, float fovea, float density = 0.5f) {
        const double size = full * (fovea + (1.0 - fovea) * density);
        return std::max<uint32_t>(64, uint32_t(std::lround(size / 16)) * 16);
    }
    // Where the fovea may start along one axis (0..1 of the eye), nearest to `start`: where its
    // pixels are whole pixels of the squeezed frame too. Anywhere else every pixel of the fovea
    // is a mix of two, once squeezing and once more when the headset stretches the frame back,
    // and the part that was to keep all its detail is the one that loses it.
    static float SnapStart(float start, uint32_t full, uint32_t encoded, float fovea) {
        const double density = (double(encoded) / full - fovea) / (1.0 - fovea);
        const double unit = full * (1.0 - density);  // the fovea shifts by start * unit pixels
        if (unit < 1.0) return start;
        const double most = std::floor((1.0 - fovea) * unit) / unit;
        return float(std::clamp(std::round(start * unit) / unit, 0.0, most));
    }

#ifdef _WIN32
    // eyeWidth x eyeHeight per eye in, encodedEyeWidth x encodedEyeHeight per eye out.
    bool Init(ID3D11Device* device, uint32_t eyeWidth, uint32_t eyeHeight, uint32_t encodedEyeWidth,
              uint32_t encodedEyeHeight, float fovea);
    // foveaStart: per eye, where the full-density square starts (x, y from the top, 0..1).
    bool Squeeze(ID3D11DeviceContext* ctx, ID3D11Texture2D* frame, const float foveaStart[2][2]);
    ID3D11Texture2D* Output() const { return m_output.Get(); }

   private:
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11Texture2D> m_output;
    ComPtr<ID3D11RenderTargetView> m_rtv;
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_ps;
    ComPtr<ID3D11SamplerState> m_sampler;
    ComPtr<ID3D11Buffer> m_params;
    ID3D11Texture2D* m_lastInput = nullptr;
    ComPtr<ID3D11ShaderResourceView> m_inputSrv;
    uint32_t m_eyeWidth = 0, m_eyeHeight = 0, m_encodedWidth = 0, m_encodedHeight = 0;
    float m_fovea = kFoveaSize;
#endif
};

}  // namespace rcs
