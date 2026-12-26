// Hardware video encoder abstraction (NVENC, AMF, Media Foundation; FFmpeg on Linux, VideoToolbox
// on macOS).
#pragma once

#ifdef _WIN32
#include <d3d11_4.h>
#endif

#include <memory>
#include <string>
#include <vector>

#include "../util.h"
#include "rc/protocol.h"

namespace rcs {

struct EncoderConfig {
    rc::VideoCodec codec = rc::VideoCodec::HEVC;
    uint32_t width = 0;
    uint32_t height = 0;
    float fps = 90;
    uint32_t bitrateKbps = 100000;
    bool tenBit = false;
    // Desktop content: favour sharpness (more bits for I-frames, slower preset).
    bool desktop = false;
#ifdef _WIN32
    DXGI_FORMAT inputFormat = DXGI_FORMAT_B8G8R8A8_UNORM;  // or R8G8B8A8_UNORM
#endif
    // VR: spend fewer bits towards the lens edges, where the Quest's optics blur the
    // image anyway (needs SetFoveation; NVENC only).
    bool foveated = false;
    // Use every NVENC engine for one frame on GPUs that have more than one (HEVC/AV1).
    bool splitFrame = true;
    // More bits for flat areas (skies, walls), where blocking shows first; fewer for busy
    // detail that hides it. NVENC and AMF.
    bool adaptiveQuant = true;
    // A quick first pass over the frame before the real one, so rate control knows where
    // the detail is. Costs encode time. NVENC and AMF; in VR only NVENC with H.264 and HEVC,
    // where it's worth it (measured: AV1 and AMF gain nothing).
    bool twoPass = false;
    // The encoder didn't keep up: leave out whatever costs time for quality (two passes, AMF's
    // balanced preset).
    bool fast = false;
    // NVENC: the preset, 1 (fastest) to 7 (best); 0 leaves the choice to the encoder.
    int preset = 0;
};

// How a squeezed (foveated) frame is laid out, so the lens-based bit budget still knows where
// each block is in the view. Along each axis of an eye, `size` of it is at full density from
// `start` on and the rest at `density` (rc::VrFoveationMetadata, Foveator).
struct FoveaLayout {
    float size = 0;  // 0 = the frame isn't squeezed
    float density[2] = {1, 1};
    float start[2][2] = {};  // per eye x, y from the top
    bool gaze = false;       // the square follows the eyes: count angles from its middle
    bool operator==(const FoveaLayout&) const = default;

    // Where a point of the squeezed eye (0..1) is in the full one.
    float Full(float p, int eye, int axis) const {
        if (size <= 0) return p;
        const float a = start[eye][axis], s = density[axis];
        p *= size + (1 - size) * s;
        if (p < a * s) return p / s;
        if (p < a * s + size) return a + (p - a * s);
        return a + size + (p - a * s - size) / s;
    }
};

struct EncodedFrame {
    std::vector<uint8_t> data;
    bool keyframe = false;
    uint64_t timestamp = 0;  // encoder-side id, for InvalidateAfter
};

class VideoEncoder {
   public:
    virtual ~VideoEncoder() = default;
#ifdef _WIN32
    virtual bool Init(ID3D11Device* device, const EncoderConfig& config) = 0;
    // Encodes `input` (same size/format as configured). Synchronous: returns
    // once the bitstream is available.
    virtual bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out) = 0;
#endif
    virtual void SetBitrate(uint32_t kbps) = 0;
    virtual const char* Name() const = 0;
    // Loss recovery without a keyframe: marks every frame encoded after `timestamp`
    // as unusable, so the next frame only references `timestamp` or older. Returns
    // false if that isn't possible (the caller then forces a keyframe).
    virtual bool InvalidateAfter(uint64_t /*timestamp*/) { return false; }
    // Side-by-side VR eyes: per-eye left, right, up, down tangents of the field of view.
    // layout: for a squeezed frame, where its blocks are in the full one.
    virtual void SetFoveation(const float /*fovTan*/[2][4], const FoveaLayout& /*layout*/ = {}) {}
    // Whether it spends time on quality that EncoderConfig::fast would save.
    virtual bool CanGoFaster() const { return false; }
    const EncoderConfig& Config() const { return m_config; }

   protected:
    EncoderConfig m_config;
};

struct EncoderCaps {
    std::string backend;  // nvenc | amf | mf; Linux: vaapi | nvenc | software; macOS: videotoolbox
    bool h264 = false;
    bool hevc = false;
    bool av1 = false;
    bool hevc10 = false;
    bool av110 = false;
    uint32_t maxWidth = 4096;
    uint32_t maxHeight = 4096;
};

#ifdef _WIN32
// Probes what the adapter's hardware encoder supports.
EncoderCaps ProbeEncoderCaps(ID3D11Device* device, UINT vendorId);

// Creates the best encoder for the adapter: NVENC on NVIDIA, AMF on AMD,
// Media Foundation (Intel QSV and fallback) otherwise.
std::unique_ptr<VideoEncoder> CreateEncoder(ID3D11Device* device, UINT vendorId, const EncoderConfig& config);

std::unique_ptr<VideoEncoder> CreateNvencEncoder();
std::unique_ptr<VideoEncoder> CreateAmfEncoder();
std::unique_ptr<VideoEncoder> CreateMfEncoder();
bool NvencProbe(ID3D11Device* device, EncoderCaps& caps);
bool AmfProbe(ID3D11Device* device, EncoderCaps& caps);
bool MfProbe(ID3D11Device* device, EncoderCaps& caps);
#else
// What this GPU can encode: FFmpeg on Linux (VAAPI, NVENC; software as the last resort),
// VideoToolbox on macOS.
EncoderCaps ProbeEncoderCaps(UINT vendorId);
#endif

inline const char* CodecName(rc::VideoCodec codec) {
    switch (codec) {
        case rc::VideoCodec::H264: return "H.264";
        case rc::VideoCodec::HEVC: return "HEVC";
        case rc::VideoCodec::AV1: return "AV1";
    }
    return "?";
}

}  // namespace rcs
