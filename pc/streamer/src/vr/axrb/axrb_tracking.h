// The headset's tracking and display, in the AXRB bridge's terms, and back: which head pose a
// frame was rendered with, in the headset's own space, so that it can reproject it.
//
// The bridge's "stage" space is the headset's floor-level space until the user recenters. Then it
// is that space turned and moved so the user stands in the middle, looking ahead (-Z), and the
// recenter epoch counts up. Frames name their epoch, so the ones rendered before a recenter still
// find their way back.
#pragma once

#include <cstdint>
#include <string>

#include "rc/protocol.h"
#include "rincast_axrb_bridge.h"
#include "vr_bridge.h"

namespace rcs::axrb {

// What the headset needs to show a frame (rc::VrFrameMetadata).
struct RenderView {
    uint64_t headsetTargetNs = 0;  // the headset's display time the poses were predicted for
    rcvr::BridgePose head{};       // in the headset's space
    float fovTan[2][4] = {};       // positive tangents: left, right, up, down
    float ipd = 0;
};

// Clocks at the time of a sample.
struct Timing {
    int64_t clockOffsetNs = 0;  // the bridge's clock minus the streamer's (rc::NowNs)
    int64_t nowNs = 0;          // the streamer's clock
    int64_t vsyncEpochNs = 0;   // the rhythm frames should come in (VrBridgeHost steers it); 0: unknown
    int64_t periodNs = 0;       // between two frames; 0: unknown
};

class Tracker {
   public:
    Tracker();

    void SetIpd(float metres) { m_ipd = metres; }
    // The next sample with a head pose starts a new epoch.
    void Recenter() { m_recenter = true; }

    RcaxTrackingState Convert(const rcvr::TrackingSnapshot& sample, const rcvr::HandSnapshot hands[2], const Timing& timing);
    // Nothing is tracked (no headset). Continues the sample and epoch counters.
    RcaxTrackingState Idle(int64_t nowNs);

    RenderView Locate(const RcaxFrameSubmit& frame) const;

   private:
    // Where an epoch's stage space is in the headset's space: turned about the vertical, then moved.
    struct Space {
        uint32_t epoch = 0;
        rc::Pose stage{{0, 0, 0, 1}, {0, 0, 0}};
    };
    struct Sample {
        uint64_t id = 0;
        uint64_t headsetTargetNs = 0;
        int64_t displayNs = 0;  // the bridge's clock
    };

    RcaxTrackingState Empty();
    const Space& SpaceOf(uint32_t epoch) const;
    int64_t NextDisplay(int64_t targetNs, const Timing& timing);

    static constexpr uint32_t kSpaces = 8;
    static constexpr uint64_t kSamples = 512;  // seconds of them at any rate a headset sends
    Space m_spaces[kSpaces];
    uint32_t m_epoch = 1;  // 0 in a frame means the client doesn't know
    Sample m_samples[kSamples];
    uint64_t m_sampleId = 0;
    rcvr::BridgePose m_lastHead{};
    bool m_haveHead = false;
    bool m_recenter = false;
    float m_ipd = 0.063f;
    int64_t m_displayLeadNs = 0;  // of the announced display time over the sample's own
};

// CONFIG for a headset's display; `name` is the headset's product name ("Quest 3", "PICO 4"). The
// connection's own fields stay empty (Session fills them in).
RcaxConfig BuildConfig(const rcvr::DisplayConfig& display, const std::string& name, bool connected);
RcaxHeadsetModel HeadsetModel(const std::string& name);

}  // namespace rcs::axrb
