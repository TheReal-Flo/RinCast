#include "vt_encoder.h"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>

#include <climits>

#include "encode/bitstream.h"
#include "rc/platform.h"

namespace rcs {

namespace {

void SetInt(VTCompressionSessionRef s, CFStringRef key, int64_t value) {
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &value);
    VTSessionSetProperty(s, key, n);
    CFRelease(n);
}

void SetDouble(VTCompressionSessionRef s, CFStringRef key, double value) {
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &value);
    VTSessionSetProperty(s, key, n);
    CFRelease(n);
}

CMVideoCodecType CodecType(rc::VideoCodec codec) {
    switch (codec) {
        case rc::VideoCodec::H264: return kCMVideoCodecType_H264;
        case rc::VideoCodec::HEVC: return kCMVideoCodecType_HEVC;
        case rc::VideoCodec::AV1: return 'av01';  // kCMVideoCodecType_AV1, which older SDKs don't have
    }
    return 0;
}

bool TenBit(const EncoderConfig& c) { return c.tenBit && c.codec == rc::VideoCodec::HEVC; }

OSStatus SetProfile(VTCompressionSessionRef session, const EncoderConfig& c) {
    if (c.codec == rc::VideoCodec::AV1) return noErr;  // it has only one that matters here
    return VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel,
                                c.codec == rc::VideoCodec::H264 ? kVTProfileLevel_H264_High_AutoLevel
                                : TenBit(c)                     ? kVTProfileLevel_HEVC_Main10_AutoLevel
                                                                : kVTProfileLevel_HEVC_Main_AutoLevel);
}

// A hardware session, low-latency rate control first (one frame in, one out, the bitrate held
// per frame), plain hardware where the Mac doesn't offer that for the codec.
VTCompressionSessionRef CreateSession(const EncoderConfig& c, VTCompressionOutputCallback cb, void* self) {
    NSDictionary* source = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(c.pixelFormat ? OSType(c.pixelFormat) : kCVPixelFormatType_32BGRA),
        (id)kCVPixelBufferWidthKey: @(c.width),
        (id)kCVPixelBufferHeightKey: @(c.height),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        NSMutableDictionary* spec = [@{(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES} mutableCopy];
        if (attempt == 0) {
            if (@available(macOS 11.3, *)) spec[(id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
            else continue;
        }
        VTCompressionSessionRef session = nullptr;
        const OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, int32_t(c.width), int32_t(c.height), CodecType(c.codec),
                                                           (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)source,
                                                           kCFAllocatorDefault, cb, self, &session);
        if (status == noErr && session) {
            // 10 bits are asked for with the profile, and a session may say no to them only then.
            const OSStatus profile = SetProfile(session, c);
            if (profile == noErr || !TenBit(c)) {
                RC_LOGI("VideoToolbox: %s session%s", CodecName(c.codec), attempt == 0 ? " with low-latency rate control" : "");
                return session;
            }
            RC_LOGI("VideoToolbox: no 10 bits%s (%d)", attempt == 0 ? " with low-latency rate control" : "", int(profile));
            VTCompressionSessionInvalidate(session);
            CFRelease(session);
            continue;
        }
        RC_LOGI("VideoToolbox: %s session %s failed (%d)", CodecName(c.codec),
                attempt == 0 ? "with low-latency rate control" : "in hardware", int(status));
    }
    return nullptr;
}

void AppendParameterSets(CMFormatDescriptionRef format, bool h264, std::vector<uint8_t>& out) {
    const auto get = h264 ? CMVideoFormatDescriptionGetH264ParameterSetAtIndex : CMVideoFormatDescriptionGetHEVCParameterSetAtIndex;
    size_t count = 0;
    if (get(format, 0, nullptr, nullptr, &count, nullptr) != noErr) return;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* set = nullptr;
        size_t size = 0;
        if (get(format, i, &set, &size, nullptr, nullptr) == noErr) bitstream::AppendNal(set, size, out);
    }
}

}  // namespace

VtEncoder::~VtEncoder() { Shutdown(); }

bool VtEncoder::Init(const EncoderConfig& config) {
    Shutdown();
    m_config = config;
    m_session = CreateSession(config, &VtEncoder::Output, this);
    if (!m_session) return false;

    VTSessionSetProperty(m_session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(m_session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);  // no B-frames
    VTSessionSetProperty(m_session, kVTCompressionPropertyKey_AllowOpenGOP, kCFBooleanFalse);  // nothing refers past a keyframe
    SetInt(m_session, kVTCompressionPropertyKey_MaxFrameDelayCount, 0);
    // BT.709, as the Windows encoders write it, so the headset decodes the colours the same way.
    VTSessionSetProperty(m_session, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
    VTSessionSetProperty(m_session, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2);
    VTSessionSetProperty(m_session, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    // Desktops: sharp text matters more than the last millisecond (the Windows encoders' two
    // passes and slower preset).
    if (@available(macOS 13.0, *)) {
        VTSessionSetProperty(m_session, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                             config.desktop ? kCFBooleanFalse : kCFBooleanTrue);
    }
    SetDouble(m_session, kVTCompressionPropertyKey_ExpectedFrameRate, config.fps);
    // Keyframes only when the headset needs one (start, loss), as on Windows: a periodic one
    // would be a burst several times a frame's size.
    SetInt(m_session, kVTCompressionPropertyKey_MaxKeyFrameInterval, INT_MAX);
    SetDouble(m_session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 0);  // no limit
    SetBitrate(config.bitrateKbps);

    const OSStatus status = VTCompressionSessionPrepareToEncodeFrames(m_session);
    if (status != noErr) {
        RC_LOGE("VideoToolbox: preparing the session failed (%d)", int(status));
        Shutdown();
        return false;
    }
    RC_LOGI("VideoToolbox: %ux%u @ %.0f fps, %u kbps%s", config.width, config.height, config.fps, config.bitrateKbps,
            TenBit(config) ? ", 10-bit" : "");
    return true;
}

void VtEncoder::Shutdown() {
    if (!m_session) return;
    VTCompressionSessionInvalidate(m_session);
    CFRelease(m_session);
    m_session = nullptr;
}

void VtEncoder::SetBitrate(uint32_t kbps) {
    m_config.bitrateKbps = kbps;
    if (!m_session) return;
    SetInt(m_session, kVTCompressionPropertyKey_AverageBitRate, int64_t(kbps) * 1000);
    // At most one and a half times the rate in any second: a scroll may take more for a moment,
    // but not so much that it floods the link.
    const int64_t bytes = int64_t(kbps) * 1000 * 3 / 2 / 8;
    const double seconds = 1.0;
    CFNumberRef b = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &bytes);
    CFNumberRef s = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &seconds);
    const void* values[2] = {b, s};
    CFArrayRef limits = CFArrayCreate(kCFAllocatorDefault, values, 2, &kCFTypeArrayCallBacks);
    VTSessionSetProperty(m_session, kVTCompressionPropertyKey_DataRateLimits, limits);
    CFRelease(limits);
    CFRelease(b);
    CFRelease(s);
}

bool VtEncoder::Encode(CVPixelBufferRef input, bool forceKeyframe, EncodedFrame& out) {
    if (!m_session || !input) return false;
    m_haveOutput = false;
    // VR: always one frame's time apart, however the game keeps up. The sender counts on the
    // bitrate being shared out over config.fps frames, and doubles it when it sends half of them.
    const CMTime pts = m_config.desktop ? CMTimeMake(m_frame, 1000000)
                                        : CMTimeMake(int64_t(double(m_frame) * 1e9 / m_config.fps), 1000000000);
    m_frame++;
    NSDictionary* props = forceKeyframe ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
    const OSStatus status =
        VTCompressionSessionEncodeFrame(m_session, input, pts, kCMTimeInvalid, (__bridge CFDictionaryRef)props, nullptr, nullptr);
    if (status != noErr) {
        RC_LOGW("VideoToolbox: encoding failed (%d)", int(status));
        return false;
    }
    VTCompressionSessionCompleteFrames(m_session, pts);  // the output callback has run
    if (!m_haveOutput) return false;
    m_out.timestamp = uint64_t(m_frame);
    out = std::move(m_out);
    m_out = {};
    return true;
}

void VtEncoder::Output(void* self, void*, OSStatus status, VTEncodeInfoFlags, CMSampleBufferRef sample) {
    static_cast<VtEncoder*>(self)->OnOutput(status, sample);
}

// What VideoToolbox stores as an MP4 file would, as the headset's decoder takes it (bitstream.h).
void VtEncoder::OnOutput(OSStatus status, CMSampleBufferRef sample) {
    if (status != noErr || !sample) return;
    m_out.data.clear();
    bool keyframe = true;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        auto dict = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
        auto notSync = static_cast<CFBooleanRef>(CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync));
        keyframe = !(notSync && CFBooleanGetValue(notSync));
    }
    m_out.keyframe = keyframe;

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    if (!block) return;
    // The pointer covers the whole frame only when it lies in one piece.
    CMBlockBufferRef whole = nullptr;
    if (CMBlockBufferIsRangeContiguous(block, 0, 0)) whole = static_cast<CMBlockBufferRef>(const_cast<void*>(CFRetain(block)));
    else if (CMBlockBufferCreateContiguous(kCFAllocatorDefault, block, nullptr, nullptr, 0, 0, 0, &whole) != noErr) return;
    size_t total = 0;
    char* bytes = nullptr;
    if (CMBlockBufferGetDataPointer(whole, 0, nullptr, &total, &bytes) == noErr && bytes) {
        const auto* data = reinterpret_cast<const uint8_t*>(bytes);
        CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
        if (m_config.codec == rc::VideoCodec::AV1) {
            CFDataRef av1c = nullptr;  // the 'av1C' box, which holds the sequence header
            auto atoms = format ? static_cast<CFDictionaryRef>(CMFormatDescriptionGetExtension(
                                      format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms))
                                : nullptr;
            if (atoms) av1c = static_cast<CFDataRef>(CFDictionaryGetValue(atoms, CFSTR("av1C")));
            if (av1c && CFGetTypeID(av1c) != CFDataGetTypeID()) av1c = nullptr;
            if (!bitstream::AppendAv1TemporalUnit(data, total, av1c ? CFDataGetBytePtr(av1c) : nullptr,
                                                  av1c ? size_t(CFDataGetLength(av1c)) : 0, keyframe, m_out.data))
                m_out.data.clear();
        } else {
            if (keyframe && format) AppendParameterSets(format, m_config.codec == rc::VideoCodec::H264, m_out.data);
            if (!bitstream::AppendAnnexB(data, total, 4, m_out.data)) m_out.data.clear();
        }
    }
    CFRelease(whole);
    m_haveOutput = !m_out.data.empty();
}

EncoderCaps ProbeVtCaps() {
    EncoderCaps caps;
    caps.backend = "videotoolbox";
    // A session that can be made is a codec the Mac encodes in hardware.
    auto can = [](rc::VideoCodec codec, bool tenBit, uint32_t width = 1920, uint32_t height = 1080) {
        EncoderConfig c;
        c.codec = codec;
        c.width = width;
        c.height = height;
        c.tenBit = tenBit;
        VtEncoder e;
        return e.Init(c);
    };
    caps.h264 = can(rc::VideoCodec::H264, false);
    caps.hevc = can(rc::VideoCodec::HEVC, false);
    caps.hevc10 = caps.hevc && can(rc::VideoCodec::HEVC, true);
    // Asked for, never assumed: Macs so far decode AV1 (M3 and later), and none is known to encode
    // it. A 10-bit AV1 session couldn't be told from an 8-bit one, so that isn't offered.
    caps.av1 = can(rc::VideoCodec::AV1, false);
    // Both eyes side by side are wider than 4096 at the Quest 3's own resolution.
    caps.maxWidth = caps.maxHeight = 4096;
    if (caps.hevc && can(rc::VideoCodec::HEVC, false, 8192, 4096)) caps.maxWidth = 8192;
    RC_LOGI("VideoToolbox: H.264 %s, HEVC %s%s, AV1 %s, up to %ux%u", caps.h264 ? "yes" : "no", caps.hevc ? "yes" : "no",
            caps.hevc10 ? " (10-bit too)" : "", caps.av1 ? "yes" : "no", caps.maxWidth, caps.maxHeight);
    return caps;
}

}  // namespace rcs

namespace rcs {

EncoderCaps ProbeEncoderCaps(UINT) { return ProbeVtCaps(); }

}  // namespace rcs
