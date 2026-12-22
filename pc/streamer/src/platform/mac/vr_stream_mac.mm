// VR streaming on macOS: takes the frames AXRB hands over (vr/axrb), composites them with Metal and
// has VideoToolbox encode them. The rest of VrStream is in stream/vr_stream_common.cpp.
#include "stream/vr_stream.h"

#include <cstring>
#include <string>

#include "platform/mac/axrb_surfaces_mac.h"
#include "platform/mac/metal_compositor.h"
#include "platform/mac/vt_encoder.h"
#include "rc/platform.h"
#include "stream/stream_priority.h"
#include "vr/axrb/axrb_server.h"
#include "vr/vr_bridge_host.h"

namespace rcs {

void VrStream::Run() {
    StreamPriority priority;
    m_sender.SetPacing(m_config.pace);
    axrb::Server* bridge = m_bridge->Axrb();
    if (!bridge) {
        RC_LOGW("VR: no AXRB bridge, so no game can send frames");
        m_onState("waiting", "", "");
        return;
    }
    axrb::Session& frames = bridge->Frames();
    // The game may have been there before the headset.
    bool connected = frames.Client().connected;
    std::string app = frames.Client().application;
    const auto producer = [&] { return ProducerName(connected ? rcvr::ProducerKind::OpenXR : rcvr::ProducerKind::None); };
    m_onState("waiting", producer(), app);

    const bool foveated = m_config.foveatedEyeWidth && m_config.foveatedEyeHeight;
    MetalCompositor::Layout layout;
    layout.eyeWidth = foveated ? m_config.foveatedEyeWidth : m_config.eyeWidth;
    layout.eyeHeight = foveated ? m_config.foveatedEyeHeight : m_config.eyeHeight;
    layout.tenBit = m_config.tenBit;
    layout.foveaSize = foveated ? m_config.foveaSize : 0;
    layout.fullEyeWidth = m_config.eyeWidth;
    layout.fullEyeHeight = m_config.eyeHeight;
    MetalCompositor compositor;
    if (!compositor.Init(layout)) {
        RC_LOGE("VR: the compositor didn't start; frames are dropped");
        return;
    }

    constexpr double kHalfRateBelowBpp = 0.03, kFullRateAboveBpp = 0.05;  // as on Windows
    bool halfRate = false, skipNext = false;
    bool streaming = false, firstFrameLogged = false;
    int64_t convertAvgNs = 0;
    const auto running = [&] {
        if (streaming) return;
        streaming = true;
        m_streaming = true;
        m_onState("running", producer(), app);
    };

    frames.AddConsumer();
    while (m_running) @autoreleasepool {
        const bool pending = frames.WaitFrame(50);
        // Not before the encoder is about to want it: a newer one may come until then.
        if (pending && streaming && !m_paused) WaitForEncoder(convertAvgNs);
        if (streaming && !m_paused) LogFrameFlow(rc::NowNs());

        const axrb::ClientInfo client = frames.Client();
        // Until the game pauses, quits or dies; not when it sends no frames for a while, as many do
        // while they load. SteamVR draws something then, AXRB has nobody who would: the headset keeps
        // showing the last frame, and would leave VR if it was told that the stream waits.
        if (streaming && !client.running) {
            streaming = false;
            m_streaming = false;
            connected = client.connected;
            app = client.application;
            m_onState("waiting", producer(), app);
        }
        if (client.connected != connected || client.application != app) {
            connected = client.connected;
            app = client.application;
            m_onState(streaming ? "running" : "waiting", producer(), app);
        }

        axrb::Frame frame;
        if (!frames.TakeFrame(frame)) continue;
        if (m_paused) {
            frames.Release(frame, RCAX_FRAME_DROPPED);
            running();
            continue;
        }
        m_flowGiven += 1 + frame.replaced;
        m_flowReplacedBridge += frame.replaced;

        // On a narrow path a clean image at half the frames beats a smeared one at all of
        // them: the headset keeps reprojecting the last frame to the current head pose.
        const double bitsPerPixel =
            m_sender.TargetBitrateKbps() * 1000.0 / (double(layout.eyeWidth) * 2 * layout.eyeHeight * m_config.fps);
        if (bitsPerPixel < kHalfRateBelowBpp) halfRate = true;
        else if (bitsPerPixel > kFullRateAboveBpp) halfRate = false;
        skipNext = halfRate && !skipNext;
        if (skipNext) {
            frames.Release(frame, RCAX_FRAME_DROPPED);
            continue;
        }

        const int64_t convertStart = rc::NowNs();
        const axrb::RenderView view = bridge->Locate(frame);
        MetalCompositor::Eye eyes[2];
        for (int eye = 0; eye < 2; eye++) {
            const RcaxFrameEye& from = frame.submit.eye[eye];
            eyes[eye].texture = static_cast<const MetalSurface&>(*frame.image[eye]).texture;
            eyes[eye].rect[0] = float(from.x);
            eyes[eye].rect[1] = float(from.y);
            eyes[eye].rect[2] = float(from.width);
            eyes[eye].rect[3] = float(from.height);
            eyes[eye].linear = frame.format[eye] == RCAX_FORMAT_RGBA16_FLOAT;
        }
        if (!firstFrameLogged) {
            firstFrameLogged = true;
            RC_LOGI("VR: first frame from %s (%ux%u per eye, format %u), streaming %ux%u per eye", client.application.c_str(),
                    frame.submit.eye[0].width, frame.submit.eye[0].height, frame.format[0], layout.eyeWidth, layout.eyeHeight);
        }

        EncodeJob job;
        if (foveated) PlaceFovea(view.fovTan, job.foveaStart);
        CVPixelBufferRef picture = compositor.Compose(eyes, job.foveaStart);
        for (auto& eye : eyes) eye.texture = nil;
        // The client may render into its images again; the picture is ours.
        frames.Release(frame, picture ? RCAX_FRAME_ENCODED : RCAX_FRAME_DROPPED);
        if (!picture) {
            WarnEvery5s("VR frame dropped: compositing failed");
            continue;
        }
        job.yuv = std::shared_ptr<void>(picture, [](void* p) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(p)); });
        job.format = compositor.PixelFormat();
        job.width = layout.eyeWidth * 2;
        job.height = layout.eyeHeight;
        job.srcWidth = m_config.eyeWidth * 2;
        job.srcHeight = m_config.eyeHeight;
        job.halfRate = halfRate;
        job.foveated = foveated;
        job.frameIndex = frame.submit.frame_id;
        job.headsetTargetNs = view.headsetTargetNs;
        job.submitPcNs = frame.submit.submit_time_ns - axrb::Server::ClockOffsetNs();
        std::memcpy(job.renderOrientation, view.head.orientation, sizeof(job.renderOrientation));
        std::memcpy(job.renderPosition, view.head.position, sizeof(job.renderPosition));
        std::memcpy(job.fovTan, view.fovTan, sizeof(job.fovTan));
        job.ipd = view.ipd;
        const int64_t convertNs = rc::NowNs() - convertStart;
        m_flowConvertNs += convertNs;
        convertAvgNs = convertAvgNs ? (convertAvgNs * 7 + convertNs) / 8 : convertNs;
        {
            std::lock_guard lock(m_jobMutex);
            if (m_job) m_flowReplacedQueue++;  // the encoder hasn't taken the one before
            m_job = std::move(job);
        }
        m_jobReady.notify_one();
        running();
    }
    frames.RemoveConsumer();
}

std::unique_ptr<VideoEncoder> VrStream::MakeEncoder(const EncodeJob& job, EncoderConfig config) {
    config.pixelFormat = job.format;
    auto encoder = std::make_unique<VtEncoder>();
    if (!encoder->Init(config)) return nullptr;
    return encoder;
}

bool VrStream::EncodePicture(VideoEncoder& encoder, const EncodeJob& job, bool keyframe, EncodedFrame& out) {
    @autoreleasepool {
        return static_cast<VtEncoder&>(encoder).Encode(static_cast<CVPixelBufferRef>(job.yuv.get()), keyframe, out);
    }
}

}  // namespace rcs
