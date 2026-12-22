#include "axrb_tracking.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "axrb_session.h"
#include "rc/hand_skeleton.h"

namespace rcs::axrb {

namespace {

using namespace rc::hand_detail;

constexpr int64_t kHandAliveNs = 200'000'000;  // as the SteamVR driver: older bones are a hand that's gone

V Add(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V Cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V Vec(const float v[3]) { return {v[0], v[1], v[2]}; }
void Put(float out[3], V v) { out[0] = v.x, out[1] = v.y, out[2] = v.z; }

rc::Pose Compose(const rc::Pose& a, const rc::Pose& b) {
    return Make(Mul(GetQ(a), GetQ(b)), Add(GetV(a), Rotate(GetQ(a), GetV(b))));
}
rc::Pose Inverse(const rc::Pose& p) {
    const Q q = Conj(GetQ(p));
    const V v = Rotate(q, GetV(p));
    return Make(q, {-v.x, -v.y, -v.z});
}

rc::Pose FromBridge(const rcvr::BridgePose& p) {
    rc::Pose out;
    std::memcpy(out.orientation, p.orientation, sizeof(out.orientation));
    std::memcpy(out.position, p.position, sizeof(out.position));
    return out;
}
rc::Pose FromRcax(const RcaxPose& p) {
    rc::Pose out;
    std::memcpy(out.orientation, p.orientation, sizeof(out.orientation));
    std::memcpy(out.position, p.position, sizeof(out.position));
    return out;
}
RcaxPose ToRcax(const rc::Pose& p) {
    RcaxPose out;
    std::memcpy(out.orientation, p.orientation, sizeof(out.orientation));
    std::memcpy(out.position, p.position, sizeof(out.position));
    return out;
}
RcaxPose Identity() { return {{0, 0, 0, 1}, {0, 0, 0}}; }

constexpr uint32_t kPoseValid = RCAX_POSE_ORIENTATION_VALID | RCAX_POSE_POSITION_VALID;
constexpr uint32_t kPoseTracked = kPoseValid | RCAX_POSE_ORIENTATION_TRACKED | RCAX_POSE_POSITION_TRACKED;
constexpr uint32_t kVelocities = RCAX_POSE_LINEAR_VELOCITY_VALID | RCAX_POSE_ANGULAR_VELOCITY_VALID;

// Where the aim is relative to the grip on a Touch controller: the pose SteamVR calls the
// controller's own (GripToDevice in the driver). For headset apps that don't send an aim pose.
rc::Pose AimInGrip(int hand) {
    return Inverse(Make(Rx(20.6f), {hand == 0 ? 0.007f : -0.007f, -0.00182941f, 0.1019482f}));
}
// OpenXR's grip in the palm of an empty hand: +X through the palm, -Z from the little finger to
// the thumb.
Q GripInPalm(int hand) { return hand == 0 ? Q{0.5f, -0.5f, -0.5f, 0.5f} : Q{0.5f, 0.5f, 0.5f, 0.5f}; }

// Radii of an average hand, in XrHandJointEXT's order.
constexpr float kJointRadius[rc::kHandJointCount] = {
    0.020f, 0.022f,                          // palm, wrist
    0.019f, 0.014f, 0.012f, 0.010f,          // thumb
    0.018f, 0.012f, 0.009f, 0.008f, 0.007f,  // index
    0.018f, 0.012f, 0.009f, 0.008f, 0.007f,  // middle
    0.017f, 0.011f, 0.009f, 0.008f, 0.007f,  // ring
    0.016f, 0.010f, 0.008f, 0.007f, 0.006f,  // little
};

float Battery(const rcvr::BridgeBattery& b) { return b.flags & rc::kBatteryValid ? std::clamp(b.level, 0.f, 1.f) : -1.f; }
bool Charging(const rcvr::BridgeBattery& b) {
    return (b.flags & rc::kBatteryChargingKnown) && (b.flags & rc::kBatteryCharging);
}

struct ButtonPair {
    uint32_t rincast, bridge;
};
void Buttons(int hand, uint32_t from, uint32_t& pressed, uint32_t& touched) {
    const bool left = hand == 0;
    const ButtonPair press[] = {
        {rc::kBtnTrigger, RCAX_BUTTON_TRIGGER},
        {rc::kBtnGrip, RCAX_BUTTON_SQUEEZE},
        {rc::kBtnThumbstick, RCAX_BUTTON_THUMBSTICK},
        {left ? rc::kBtnX : rc::kBtnA, RCAX_BUTTON_PRIMARY},
        {left ? rc::kBtnY : rc::kBtnB, RCAX_BUTTON_SECONDARY},
        {rc::kBtnMenu, RCAX_BUTTON_MENU},
        {rc::kBtnSystem, RCAX_BUTTON_SYSTEM},
    };
    const ButtonPair touch[] = {
        {rc::kTouchTrigger, RCAX_BUTTON_TRIGGER},
        {rc::kTouchThumbstick, RCAX_BUTTON_THUMBSTICK},
        {left ? rc::kTouchX : rc::kTouchA, RCAX_BUTTON_PRIMARY},
        {left ? rc::kTouchY : rc::kTouchB, RCAX_BUTTON_SECONDARY},
        {rc::kTouchThumbrest, RCAX_BUTTON_THUMBREST},
    };
    pressed = touched = 0;
    for (const auto& b : press)
        if (from & b.rincast) pressed |= b.bridge;
    for (const auto& b : touch)
        if (from & b.rincast) touched |= b.bridge;
    touched |= pressed;  // nobody presses a button without touching it
    if (touched & (RCAX_BUTTON_THUMBSTICK | RCAX_BUTTON_PRIMARY | RCAX_BUTTON_SECONDARY | RCAX_BUTTON_THUMBREST))
        touched |= RCAX_BUTTON_THUMB_PROXIMITY;
    if (touched & RCAX_BUTTON_TRIGGER) touched |= RCAX_BUTTON_TRIGGER_PROXIMITY;
}

float Axis(float value, float low) { return std::isfinite(value) ? std::clamp(value, low, 1.f) : 0.f; }

}  // namespace

Tracker::Tracker() { m_spaces[m_epoch % kSpaces].epoch = m_epoch; }

const Tracker::Space& Tracker::SpaceOf(uint32_t epoch) const {
    const Space& space = m_spaces[epoch % kSpaces];
    return epoch && space.epoch == epoch ? space : m_spaces[m_epoch % kSpaces];
}

// Display times on the rhythm the headset steers (VrBridgeHost's vsyncs), so a client that paces
// by them submits its frames when they are wanted. The one next to the time the poses are for;
// it keeps its distance to that while the two drift, rather than jumping back and forth when it
// is right between two.
int64_t Tracker::NextDisplay(int64_t targetNs, const Timing& timing) {
    const int64_t period = timing.periodNs;
    if (period <= 0 || !timing.vsyncEpochNs) return targetNs;
    const auto onGrid = [&](int64_t wanted) {
        const int64_t since = wanted - timing.vsyncEpochNs + period / 2;
        const int64_t k = since >= 0 ? since / period : (since - period + 1) / period;
        return timing.vsyncEpochNs + k * period;
    };
    int64_t display = onGrid(targetNs + m_displayLeadNs);
    if (std::llabs(display - targetNs) > period * 3 / 4) display = onGrid(targetNs);
    m_displayLeadNs = display - targetNs;
    return display;
}

RcaxTrackingState Tracker::Empty() {
    RcaxTrackingState out{};
    out.sample_id = ++m_sampleId;
    out.recenter_epoch = m_epoch;
    out.ipd = m_ipd;
    out.battery = -1;
    out.hmd.pose = Identity();
    for (auto& c : out.controller) {
        c.battery = -1;
        c.grip.pose = c.aim.pose = Identity();
    }
    for (auto& h : out.hand)
        for (auto& j : h.joints) j.pose = Identity();
    return out;
}

RcaxTrackingState Tracker::Idle(int64_t nowNs) {
    m_haveHead = false;
    RcaxTrackingState out = Empty();
    out.sample_time_ns = nowNs;
    return out;
}

RcaxTrackingState Tracker::Convert(const rcvr::TrackingSnapshot& s, const rcvr::HandSnapshot hands[2], const Timing& timing) {
    const bool headValid = s.flags & rc::kTrackHmdValid;
    if (headValid) {
        m_lastHead = s.hmd;
        m_haveHead = true;
    }
    if (m_recenter && headValid) {
        m_recenter = false;
        // Ahead is where the head looks, levelled; the floor stays the floor. Looking straight up
        // or down, ahead is where the top of the head points or the chin.
        const Q q = GetQ(FromBridge(s.hmd));
        V ahead = Rotate(q, {0, 0, -1});
        if (ahead.x * ahead.x + ahead.z * ahead.z < 0.05f) {
            const V up = Rotate(q, {0, 1, 0});
            ahead = ahead.y < 0 ? up : V{-up.x, 0, -up.z};
        }
        const float half = std::atan2(-ahead.x, -ahead.z) / 2;
        Space& space = m_spaces[++m_epoch % kSpaces];
        space.epoch = m_epoch;
        space.stage = Make({0, std::sin(half), 0, std::cos(half)}, {s.hmd.position[0], 0, s.hmd.position[2]});
    }
    const rc::Pose toStage = Inverse(m_spaces[m_epoch % kSpaces].stage);
    const Q turn = GetQ(toStage);

    RcaxTrackingState out = Empty();
    out.sample_time_ns = s.targetDisplayPcNs + timing.clockOffsetNs;
    Timing bridge = timing;
    if (bridge.vsyncEpochNs) bridge.vsyncEpochNs += timing.clockOffsetNs;
    out.predicted_display_time_ns = NextDisplay(out.sample_time_ns, bridge);
    out.display_period_ns = timing.periodNs;
    out.battery = Battery(s.battery[0]);
    if (Charging(s.battery[0])) out.flags |= RCAX_TRACKING_HMD_CHARGING;

    const auto motion = [&](const rcvr::BridgePose& pose, uint32_t flags) {
        RcaxMotion m{};
        m.pose = ToRcax(Compose(toStage, FromBridge(pose)));
        m.flags = flags;
        if (flags & kVelocities) {
            Put(m.linear_velocity, Rotate(turn, Vec(pose.linearVelocity)));
            Put(m.angular_velocity, Rotate(turn, Vec(pose.angularVelocity)));
        }
        return m;
    };
    if (headValid) {
        out.hmd = motion(s.hmd, kPoseTracked | kVelocities);
    } else if (m_haveHead) {
        out.hmd = motion(m_lastHead, kPoseValid);  // tracking lost: where it was last seen
    }

    // The headset app doesn't say whether it is worn; one that tracks is. Not cleared when tracking is
    // lost for a moment: AXRB would take the controllers away from the game.
    if (m_haveHead) out.flags |= RCAX_TRACKING_USER_PRESENT;

    for (int h = 0; h < 2; h++) {
        const rcvr::BridgeController& from = s.controllers[h];
        RcaxController& to = out.controller[h];
        const bool connected = from.flags & rc::kCtrlConnected, valid = from.flags & rc::kCtrlPoseValid;
        const bool byHand = from.flags & rc::kCtrlHandTracked;
        const int64_t handAge = timing.nowNs - hands[h].receivedPcNs;
        const bool bones = hands[h].receivedPcNs > 0 && handAge >= 0 && handAge < kHandAliveNs;
        to.battery = Battery(s.battery[1 + h]);
        // An empty hand that isn't playing (the headset sends no bones for it) holds nothing.
        if (!connected || (byHand && !bones)) continue;

        // What SteamVR takes for the controller's pose, which the bones are relative to. For an
        // empty hand the headset sends exactly that; for a controller it sends the grip.
        const rc::Pose sent = FromBridge(from.pose);
        const rc::Pose device = byHand ? sent : Compose(sent, AimInGrip(h));
        rc::Pose joints[rc::kHandJointCount];
        if (bones && valid) {
            rc::Pose local[rc::kHandBoneCount];
            for (int i = 0; i < rc::kHandBoneCount; i++) local[i] = FromBridge(hands[h].bones[i]);
            rc::HandBonesToJoints(h, device, local, joints);
            out.hand[h].flags = RCAX_HAND_ACTIVE;
            for (int i = 0; i < rc::kHandJointCount; i++) {
                out.hand[h].joints[i].pose = ToRcax(Compose(toStage, joints[i]));
                out.hand[h].joints[i].radius = kJointRadius[i];
            }
        }

        to.flags = RCAX_CONTROLLER_ACTIVE;
        if (Charging(s.battery[1 + h])) to.flags |= RCAX_CONTROLLER_CHARGING;
        Buttons(h, from.buttons, to.buttons, to.touches);
        to.trigger = Axis(from.trigger, 0);
        to.squeeze = Axis(from.grip, 0);
        to.thumbstick[0] = Axis(from.thumbstick[0], -1);
        to.thumbstick[1] = Axis(from.thumbstick[1], -1);
        if (!valid) continue;

        rcvr::BridgePose grip = from.pose, aim = from.aim;
        if (byHand) {
            const rc::Pose held = Make(Mul(GetQ(joints[0]), GripInPalm(h)), GetV(joints[0]));
            std::memcpy(grip.orientation, held.orientation, sizeof(grip.orientation));
            std::memcpy(grip.position, held.position, sizeof(grip.position));
        }
        if (!from.aimValid) {
            std::memcpy(aim.orientation, device.orientation, sizeof(aim.orientation));
            std::memcpy(aim.position, device.position, sizeof(aim.position));
        }
        // The headset gives the grip's velocities; the aim is further along the same rigid body.
        const V arm = Sub(Vec(aim.position), Vec(grip.position)), spin = Vec(grip.angularVelocity);
        Put(aim.linearVelocity, Add(Vec(grip.linearVelocity), Cross(spin, arm)));
        Put(aim.angularVelocity, spin);
        to.grip = motion(grip, kPoseTracked | kVelocities);
        to.aim = motion(aim, (from.aimValid || byHand ? kPoseTracked : kPoseValid) | kVelocities);
    }

    Sample& kept = m_samples[out.sample_id % kSamples];
    kept.id = out.sample_id;
    kept.headsetTargetNs = s.headsetTargetNs;
    kept.displayNs = out.sample_time_ns;
    return out;
}

RenderView Tracker::Locate(const RcaxFrameSubmit& frame) const {
    RenderView view;
    // The headset looks its own display time up in what it sent, so it has to be one of those:
    // of the sample the client names, or of the one made for the time next to the frame's.
    const Sample* sample = &m_samples[frame.tracking_sample_id % kSamples];
    if (!frame.tracking_sample_id || sample->id != frame.tracking_sample_id) {
        const auto distance = [&](const Sample& s) { return std::llabs(s.displayNs - frame.predicted_display_time_ns); };
        sample = nullptr;
        for (const Sample& s : m_samples)
            if (s.id && (!sample || distance(s) < distance(*sample))) sample = &s;
    }
    if (sample) view.headsetTargetNs = sample->headsetTargetNs;

    for (int eye = 0; eye < 2; eye++) {
        const RcaxFov& fov = frame.eye[eye].fov;
        view.fovTan[eye][0] = -std::tan(fov.left);
        view.fovTan[eye][1] = std::tan(fov.right);
        view.fovTan[eye][2] = std::tan(fov.up);
        view.fovTan[eye][3] = -std::tan(fov.down);
    }

    // The head between the eyes the images were rendered for. That is what the picture shows,
    // also when the application rendered for other poses than the head's newest.
    RcaxPose eyes[2] = {frame.eye[0].pose, frame.eye[1].pose}, head = frame.head;
    view.ipd = m_ipd;
    if (NormalizePose(eyes[0]) && NormalizePose(eyes[1])) {
        const V apart = Sub(GetV(FromRcax(eyes[1])), GetV(FromRcax(eyes[0])));
        const float distance = std::sqrt(apart.x * apart.x + apart.y * apart.y + apart.z * apart.z);
        Q a = GetQ(FromRcax(eyes[0])), b = GetQ(FromRcax(eyes[1]));
        if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) b = {-b.x, -b.y, -b.z, -b.w};
        if (distance < 0.1f) {
            for (int i = 0; i < 3; i++) head.position[i] = (eyes[0].position[i] + eyes[1].position[i]) / 2;
            const float q[4] = {a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
            std::memcpy(head.orientation, q, sizeof(q));
            const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            for (float& v : head.orientation) v /= length;
            if (distance > 0.04f) view.ipd = distance;  // closer: one image for both eyes
        }
    }
    const rc::Pose pose = Compose(SpaceOf(frame.recenter_epoch).stage, FromRcax(head));
    std::memcpy(view.head.orientation, pose.orientation, sizeof(pose.orientation));
    std::memcpy(view.head.position, pose.position, sizeof(pose.position));
    return view;
}

RcaxHeadsetModel HeadsetModel(const std::string& name) {
    std::string m = name;
    std::transform(m.begin(), m.end(), m.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    const auto has = [&](const char* part) { return m.find(part) != std::string::npos; };
    if (has("quest 3s")) return RCAX_HEADSET_QUEST_3S;
    if (has("quest 3")) return RCAX_HEADSET_QUEST_3;
    if (has("quest 2")) return RCAX_HEADSET_QUEST_2;
    if (has("quest pro")) return RCAX_HEADSET_QUEST_PRO;
    if (has("neo3") || has("neo 3")) return RCAX_HEADSET_PICO_NEO3;
    if (has("pico 4 ultra")) return RCAX_HEADSET_PICO_4_ULTRA;
    if (has("pico 4") || has("pico4")) return RCAX_HEADSET_PICO_4;
    return RCAX_HEADSET_UNKNOWN;
}

RcaxConfig BuildConfig(const rcvr::DisplayConfig& display, const std::string& name, bool connected) {
    RcaxConfig c{};
    c.protocol_version = RCAX_VERSION;
    const RcaxHeadsetModel model = HeadsetModel(name);
    if (connected) c.flags |= RCAX_CONFIG_HEADSET_CONNECTED;
    if (model != RCAX_HEADSET_PICO_NEO3) c.flags |= RCAX_CONFIG_HAND_TRACKING;
    c.headset_model = model;
    // Before the first headset ever: a Quest 3's.
    const bool known = display.eyeWidth && display.eyeHeight;
    c.eye_width = known ? display.eyeWidth : 2064;
    c.eye_height = known ? display.eyeHeight : 2208;
    c.preferred_format = RCAX_FORMAT_BGRA8_UNORM;
    c.image_count = 3;  // one rendered, one waiting, one read
    c.refresh_rate = display.refreshRate > 1 ? display.refreshRate : 90.f;
    c.ipd = display.ipd > 0.04f && display.ipd < 0.09f ? display.ipd : 0.063f;
    const float usual[2][4] = {{1.376f, 0.839f, 0.966f, 1.191f}, {0.839f, 1.376f, 0.966f, 1.191f}};
    for (int eye = 0; eye < 2; eye++) {
        const float* t = display.fovTan[eye];
        if (!(t[0] + t[1] > 0.1f && t[2] + t[3] > 0.1f)) t = usual[eye];
        c.fov[eye] = {-std::atan(t[0]), std::atan(t[1]), std::atan(t[2]), -std::atan(t[3])};
        c.eye_in_head[eye] = Identity();
        c.eye_in_head[eye].position[0] = (eye == 0 ? -0.5f : 0.5f) * c.ipd;
    }
    std::snprintf(c.headset_name, sizeof(c.headset_name), "%s%s", name.rfind("Quest", 0) == 0 ? "Meta " : "", name.c_str());
    return c;
}

}  // namespace rcs::axrb
