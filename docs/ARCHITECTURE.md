# Architecture

```
 Quest 3 (headset app)                         Windows PC
 ┌──────────────────────────┐   UDP 38711    ┌───────────────────────────────────────────┐
 │ OpenXR + GLES 3.2        │◄──────────────►│ RinCast Streamer                          │
 │  windows / sky / warp    │  encrypted     │  StreamServer ─ ClientSession             │
 │  MediaCodec → OES tex    │  control,video │   ├ DesktopStream × monitors              │
 │  AAudio  ↔ Opus          │  audio,track   │   │   DXGI duplication → NV12/P010 → enc  │
 │  quad/cylinder layers    │                │   ├ VrStream ◄── VR bridge (shared mem)   │
 │  projection layer (VR)   │   UDP 38710    │   ├ Audio: WASAPI loopback / mic render   │
 │  Discovery ──────────────┼── broadcast ──►│   ├ Input: SendInput                      │
 │  Cloud (device sign-in)  │                │   └ CloudClient (presence, long-poll)     │
 └───────────┬──────────────┘                └──────┬─────────────────────┬──────────────┘
             │ HTTPS + UDP 38720                    │ shared textures     │ shared textures
             ▼                                      ▼                     ▼
      RinCast server (Go)                     driver_rincast.dll    rincast-openxr.dll
      accounts · devices · rendezvous         (SteamVR)             + rincast-ovr64_1.dll (RinCast XR)
```

## PC side

### Streamer (`pc/streamer`)
- **UI.** WebView2 with a Mica backdrop and a tray icon, single instance. The page is in `ui/`. It talks to `App` through JSON `postMessage` (`getState`, `setSettings`, `approve`, `signIn`, …). Open `ui/index.html?demo=connected` in a browser to see a mock of the UI.
- **Capture** (`capture/`). Uses one `IDXGIOutputDuplication` per monitor and composites the cursor on the GPU. If a monitor is asleep, it wakes it (`input::WakeDisplays`) before duplicating.
- **Encode** (`encode/`). A shader converts BT.709 limited-range RGB to NV12 (8-bit) or P010 (10-bit). The encoder backends are:
  - **NVENC** (SDK 13.1, loaded at runtime) supports H.264, HEVC and AV1 on RTX 40 and newer.
  - **AMF** supports H.264, HEVC and AV1 on RX 7000 and newer.
  - **Media Foundation** is the fallback, used for Intel and anything else.

  All of them run in low-latency, infinite-GOP CBR mode with a VBV of one frame (two for desktop), so a frame never takes much longer than a frame interval to send. On NVENC:
  - **Split-frame encoding.** On GPUs with two or more NVENC engines, frames of 2560×1440 and larger (HEVC, AV1) are encoded by all engines together, in strips. On an RTX 5070 Ti, a 3664×1920 VR frame takes 2.1 ms instead of 3.5 ms.
  - **Loss recovery.** HEVC and AV1 keep 8 reference frames. When the headset reports a loss, the streamer invalidates every frame after the last one the headset decoded (`NvEncInvalidateRefFrames`). The next frame is then a normal P-frame flagged `kVideoRecovery`, not a keyframe. AV1 can bridge 3 lost frames this way and HEVC 7; past that, NVENC falls back to an intra frame. AMF does the same for HEVC in VR with long-term references: every frame is kept in one of four slots, so it bridges up to 3 lost frames. Other encoders, H.264, and AV1 on AMF send a keyframe. Repeated requests are ignored while an answer is already on its way.
  - **Foveated encoding** (VR, on by default). A per-block QP offset, computed from each eye's field of view, raises the quantizer from 15° off the lens axis up to 45° and beyond. Rate control keeps the frame size, so those bits go to the centre. A squeezed frame (`Foveator`) gets it too, by where each block ends up in the view (`FoveaLayout`), counted from the gaze when the eyes are tracked.
  - **Two passes in VR** (H.264, HEVC; on by default). They make the encoder stop well short of its bitrate, so the streamer measures what comes out and asks for more, or less, until the frames use what was meant (`SpendBudget`). When encoding takes more than 80 % of a frame's time for 120 frames, the stream goes on without them.

  AMF never adds CBR filler data, enforces the VBV and moves it with bitrate changes, uses the balanced preset (the speed preset for AV1 in VR, and when encoding is too slow), and waits on `QueryOutput` instead of polling.
- **VideoSender.** Splits frames into fragments sized to the MTU and adds XOR parity packets (FEC), spread over the whole frame when the headset can take that ([Interleaved parity](PROTOCOL.md#interleaved-parity)). A VR frame may use up to 1.5 times its share of the bitrate when the game draws slower than the display refreshes (`FrameBudget`), and is then sent that much faster. The bitrate follows the queueing delay the headset measures (how much longer frames take to arrive than the quickest ones recently): when the stream is faster than the path, it cuts the bitrate below the rate that actually arrives before the router queue grows into a lag, then probes upward again. See [Bitrate control](PROTOCOL.md#bitrate-control).
- **VR** (`vr/`, `stream/vr_stream`). The SteamVR driver or RinCast XR fills a ring of three shared D3D11 textures, protected by keyed mutexes, in the VR bridge (`pc/common/vr_bridge.h`). Each frame carries the pose it was rendered with, and that pose is sent to the headset with the frame. Tracking flows the other way through a seqlock in the same shared memory. The bridge survives a producer crash: abandoned mutexes are reclaimed and stuck slots are reset.
- **SteamVR control.** Registers the driver with `vrpathreg`, launches SteamVR, switches the active OpenXR runtime (SteamVR or RinCast XR), and lists installed VR games from Steam's `appmanifest`/`localconfig.vdf` files.
- **Audio.** The **Audio devices** setting picks a virtual device set: RinCast ("RinCast Speaker" and "RinCast Microphone"), Steam ("Steam Streaming Speakers" and "Steam Streaming Microphone"), Automatic (RinCast if installed, otherwise Steam) or the default devices. While a headset is connected, the streamer can make the chosen devices the Windows defaults and restores the previous ones on disconnect. It captures the speaker (or the default device) with WASAPI loopback and encodes it with Opus at 48 kHz in 10 ms frames. Microphone audio from the headset is decoded and rendered to the virtual microphone's render side ("RinCast Microphone Feed", or the render endpoint of "Steam Streaming Microphone"), and the driver loops it into the capture endpoint that apps record from. Virtual microphones copy raw audio from their render side to their capture side without converting, so the streamer gives both sides the same default format (48 kHz stereo) when they differ. Steam's ships as stereo 48 kHz / mono 44.1 kHz, which played the voice at less than half its pitch with 400+ ms of growing delay. `tools/audio-check` lists the devices and can verify that loopback.

### SteamVR driver (`pc/driver-openvr`)
Implements `IServerTrackedDeviceProvider` with an HMD (`IVRDisplayComponent` + `IVRDriverDirectModeComponent`) and input devices reported by the headset.
- **Controller identity.** The headset reports its active OpenXR interaction profile separately for each hand in `client.info` and periodic `controller.profiles` messages. Native mode selects resources from these profiles, independently of the HMD name. Quest supports Touch, Touch Pro and Touch Plus; Pico 4 and Ultra use a native `pico_controller` profile without Touch simulation. The common Touch profile does not distinguish hardware generations, so the Quest HMD name only refines its visual model. Missing or unknown profiles are not substituted; Neo3 currently needs explicit Touch compatibility mode.
- **Registration.** A controller is added only after a live VR connection supplies a fresh, connected, valid controller pose. Tracked-hand devices additionally require fresh skeletal data. Controller identities are not restored from the display cache; disconnect invalidates cached profiles and tracking. Snapshot reads protect the full shared configuration from partial updates. The shared-memory ABI is version 6; rebuild both PC components together.
- **Compatibility.** The Streamer's SteamVR page offers Native / Oculus Touch. The saved `controllerMode` takes effect when SteamVR restarts, keeping the HMD and controller identities consistent throughout the session. Old headset builds without profile reporting require Touch mode; native mode needs the updated headset app.
- **Native Pico resources.** Geometry, textures and icons come from SteamVR's built-in `vrlink` resources, not PICO Connect. A local resource-only driver, `rincast_native`, holds private calibrated copies under `%LOCALAPPDATA%\RinCast\native-controller-resources`. Grip and aim components are derived from the headset data before registration. Cache entries are published only after copying completes and are keyed by calibration and source asset metadata. Valve's installed assets remain unchanged and are not redistributed in RinCast releases. The Pico profile, remapping and dashboard bindings are RinCast resources.
- **Direct mode.** SteamVR renders each layer (the game's eyes, overlays such as the dashboard) into textures the driver creates, and submits them with the head pose each was rendered with. `Present` composites the layers side by side into a bridge slot and tags it with the tracking sample whose pose matches. The headset reprojects every frame from that pose, so it must be exact. The virtual display interface this replaced didn't say which pose a frame used, and the tag was one sample off on most frames: jitter while turning the head.
- **Pacing.** The tracking thread hands SteamVR the newest pose 1 ms before each (virtual) vsync and then sends `VsyncEvent`; `PostPresent` blocks until the next vsync. The vsyncs fall on a grid the streamer sets (`vsyncEpochNs`), which the headset steers with `vr.phase` so frames are decoded just before its late latch instead of at a random point of its frame.
- **Controller pose.** Touch retains its SteamVR frame (`openxr_grip`: 10.2 cm, 20.6 degrees). Native Pico uses the model's `handgrip` frame (9.7 cm, 5.037 degrees). Its cached `grip`, `handgrip`, `openxr_grip`, `tip` and `openxr_aim` components agree with measured grip and aim, and the driver also updates the corresponding pose components. Wrist and auxiliary bones are rebased to preserve their world-space poses; linear velocity includes the angular contribution at the shifted device origin. Invalid or missing aim data does not overwrite model calibration.
- **Controllers** are labelled with the time SteamVR predicts for (two vsyncs after the one following the pose update, plus 2 ms, measured with `pose-probe`), so SteamVR's own extrapolation cancels out and games render the headset's prediction. Labelled with the real display time, SteamVR rewound them and games drew the hands up to the stream latency behind.
- **Haptics** are sent back through the bridge.

### RinCast XR (`pc/runtime-openxr`)
A fork of VDXR. VDXR translates OpenXR to LibOVR. RinCast supplies its own LibOVR runtime, `rincast-ovr64_1.dll` (`ovr-backend/`), which reads tracking from the bridge and composites projection and quad layers into bridge slots. So OpenXR games stream without SteamVR. The runtime manifest `rincast-openxr.json` is registered under `HKLM\SOFTWARE\Khronos\OpenXR\1\AvailableRuntimes`.

### Oculus bridge (`pc/runtime-oculus`)
Games written for Meta's Oculus PC SDK ask for `LibOVRRT64_1.dll`, Meta's runtime. The bridge, `RiftLiftOpenXR64.dll`, is built unchanged from RiftLift (derived from Revive): it implements that DLL's API on OpenXR, so the game runs on whichever OpenXR runtime is active, RinCast XR or SteamVR. `rincast-oculus-launch.exe` starts the game with the bridge loaded into it (Detours); inside, the bridge answers the game's loads of Meta's runtime with itself.

The streamer lists the games in the libraries of Meta's PC app (`games/oculus_games.cpp`: the `Libraries` registry key, then each library's `Manifests\*.json.mini`) next to the Steam ones and starts them through the launcher. Meta's app still has to be installed: games check their entitlement with its service. Only 64-bit games run.

With RinCast XR active the path is game → bridge (LibOVR to OpenXR) → RinCast XR (OpenXR to LibOVR) → `rincast-ovr64_1.dll` → VR bridge. The backend has its own file name because the bridge intercepts every load of `LibOVRRT64_1.dll` in the game's process, the runtime's included.

### Where the picture's detail goes
A stream at 100% has the panel's pixel count, but the lenses magnify the middle of the picture:
a Quest 3 shows about 25 pixels a degree there, and a 100% stream has 16. The headset's
compositor stretches the difference, so the middle of the view is the softest part of an
otherwise correct picture (`tools/clarity-bench` measures it: each step of resolution is worth
2 dB or more). That holds while the encoder keeps up. In its simple scene it costs under 0.5 dB
at 150 Mbps; in moving foliage it is the bigger loss by far.
What the pipeline does about it:

- Every step that could resample the picture does so only when it must. The game's picture is
  copied pixel for pixel when SteamVR renders at the stream's size (always, when the stream
  matches SteamVR's resolution: it then takes exactly SteamVR's size), and resized with a
  Lanczos filter when it doesn't (`pc/common/layer_blit.h`). A foveated frame's full-detail
  square starts on whole pixels of both the full and the squeezed frame
  (`Foveator::SnapStart`). The headset draws the decoded picture into a layer of exactly its
  size (`VideoCrop`).
- Foveated encoding makes a higher resolution affordable: at 150% it encodes fewer pixels than
  a plain 125% stream, with the middle of the view within 0.3 dB of a plain 150% one.
- The headset sharpens the picture before the compositor stretches it (`kVideoFs` in
  `scene.cpp`). Sharpening where the stretching happens would do far more (measured: 1.8 dB
  against 0.3), but that is the compositor's stage; on a Quest the app asks it to.
- With "Upscaling" on, the headset does most of the stretching itself: it enlarges the picture
  into a layer of about 150% of the panel with a Catmull-Rom filter (`kEnlargeFs`), a far
  better one than the compositor's single bilinear sample. A 100% stream comes out 1.3 dB
  closer and shimmers less. It is off by default because it costs the headset's GPU.

What the encoder is asked for matters in busy scenes. Measured on moving foliage at the same
frame size (RTX 5070 Ti), two passes with the bitrate they leave unused asked back, and the
steeper lens-based bit budget, are together worth 2.3 dB at 80 Mbps and 3.3 dB at 150 in the
middle of the view with HEVC, for 0.3 to 1.5 dB less from about 25° above and below it and
0.8 ms more encoding. AV1 gains nothing from two passes and 1.1 dB from the budget. Preset,
split encoding and adaptive quantization change the picture by less than 0.1 dB.

### Audio driver (`pc/audio-driver`)
A PortCls/WaveRT kernel driver derived from Microsoft's SimpleAudioSample. It is root-enumerated (`ROOT\RinCastAudio`) and exposes three endpoints:

| Endpoint | Direction | Purpose |
|---|---|---|
| RinCast Speaker | render | PC audio routed to the headset |
| RinCast Microphone | capture | what apps such as Discord and games record |
| RinCast Microphone Feed | render (internal) | the streamer writes the headset mic here; a kernel ring buffer loops it into RinCast Microphone |

## Headset app (`headset/app/src/main/cpp`)

- `xr/`: instance, session and swapchains, on OpenGL ES (`XR_KHR_opengl_es_enable`) or on Vulkan
  (`XR_KHR_vulkan_enable2`, or `XR_KHR_vulkan_enable` where a runtime has only that). Which one
  is decided when the app starts (`XrContext::Init`): the "Graphics" setting, or left to itself
  OpenGL ES where the runtime takes it and Vulkan where it doesn't or the runtime is SteamVR; if
  the first doesn't start, the other is tried. A choice made in the settings is on trial until
  it has drawn for five seconds: if the app ended before that, the next start goes back to
  choosing by itself (`App::Init`). For a developer, `adb shell setprop debug.rincast.graphics
  vulkan` (or `gles`) picks one whatever the setting says. It uses these extensions:
  - `XR_FB_composition_layer_settings` for sharpening
  - `XR_KHR_composition_layer_cylinder`
  - `XR_FB_display_refresh_rate`
  - `XR_FB_passthrough`
  - `XR_KHR_convert_timespec_time`

  Controller input is bound to the profiles of the headset's family (below).
- `headsets/`: what differs between headsets. One APK runs on all of them; `Headset::Create`
  picks the family from the OpenXR runtime's name, and every family's extensions are turned on
  where the runtime has them. The rest of the app only sees the `Headset` interface.
  - `quest/`: Touch controllers, body tracking (`XR_FB_body_tracking`) and face and eye
    tracking (`XR_FB_face_tracking2`, `XR_FB_eye_tracking_social`).
  - `pico/`: PICO 4, 4 Ultra and Neo3 controllers (`XR_BD_controller_interaction`,
    `XR_BD_ultra_controller_interaction`); the Motion Trackers, each as it is through PICO's
    `XR_BD_motion_tracking`, or the whole body through `XR_BD_body_tracking`; and face tracking
    (`XR_BD_facial_simulation`), whose 52 expressions are sent as the Quest's 70. On PICO the app
    uses the stage space, where the trackers are, and works velocities out from poses.
  - Anything else gets plain OpenXR and Touch bindings. A new family is a `Headset` subclass and
    a line in `Headset::Create`.
- `media/`: `AMediaCodec` decodes into an `AImageReader` surface. The images are wrapped as `EGLImage` and sampled as external OES textures. AAudio handles playback and microphone capture.
- `net/`: UDP discovery, the stream client (handshake, connection and reassembly) and the cloud client (device-code sign-in and connect requests).
- `gfx/`: procedural skies and the hyperspace tunnel. Also the 2D UI renderer (SDF text and icons, rounded rects, shadows) and the 3D scene (panels, laser pointers).
- `gfx/vk/`: Vulkan. The renderers above draw with OpenGL ES calls on both graphics APIs. Every
  call they make goes through a table (`gfx/gl_api.h`) that points at the OpenGL ES library or at
  `vkgl`, which carries the same calls out on Vulkan: textures become images, framebuffers render
  passes, programs and the state set between draws pipelines. The shaders are the renderers' own
  OpenGL ES sources, rewritten for Vulkan when a program is built and compiled with glslang
  (`vk_shader.h` says how). One set of renderers and shaders is what keeps the two alike; what
  differs is confined to `gfx/vk`, the session and swapchains in `xr/`, and how a decoded picture
  becomes a texture in `media/` (an `AHardwareBuffer` or dmabuf imported as a Vulkan image with a
  YCbCr conversion, instead of an `EGLImage`). An OpenGL ES call the table doesn't list would go
  nowhere on Vulkan: `gfx-parity sources` checks for those, and `gfx-parity` draws with both and
  compares (see [BUILDING.md](BUILDING.md)).

  Two things are the other way round on Vulkan and are taken care of in `vkgl`, not in the
  renderers. Rows: OpenGL's first row of an image is the picture's bottom, Vulkan's the top.
  Images the app draws to and samples itself keep OpenGL's order; an OpenXR swapchain's are
  drawn to flipped, with the viewport. Depth: clip space is rewritten from OpenGL's -1..1 to
  Vulkan's 0..1 at the end of each vertex shader.
- `ui/`: an immediate-mode widget toolkit and the 3D `WindowManager`. Windows can be moved by grabbing their handle bar, pushed and pulled with the thumbstick, and resized from the corners. They render into per-window render targets that are redrawn only when dirty.
- `app/`: the `App` state machine (`Home → Connecting → Desktop ⇄ LaunchingVr → Vr`) and the window contents (`screens.cpp`).

### Passthrough hands and arms

The Environment settings can enable a projected passthrough overlay on Quest
(`XR_FB_passthrough` + `XR_FB_triangle_mesh`). The runtime's hand mesh is skinned into
app space; optional tapered arm capsules follow the body tracker's shoulder, elbow and
wrist positions. The mutable mask is updated at the predicted display time and submitted
above all video and UI layers, so it also works during PC VR without rendering an extra eye
layer. It is a geometric approximation, not camera segmentation: sleeves and tracking/camera
misalignment can expose some of the room at the edges. Missing tracking removes the affected
geometry; an empty mask pauses its passthrough layer.

Arm tracking uses the same Quest body tracker as the SteamVR body feature, but can run
without a connected PC and works with the upper-body API alone. It requests body tracking
permission when enabled and excludes simultaneous controller/finger tracking. Defaults are
off. The capsule bounds and index offsets have host tests in `headset/tests`, run in Windows CI.

### Monitors
Each monitor is a separate video stream. It is shown as an `XrCompositionLayerQuad` or `XrCompositionLayerCylinderKHR`, so text stays sharp, and placed under the eye buffer with a hole punched through the eye buffer. With "Sharp text" off, monitors are drawn as textured meshes instead.

### Launching SteamVR
1. All windows fade out.
2. The hyperspace tunnel fades in and speeds up.
3. The PC launches SteamVR or the chosen game and reports `vr.state`.
4. Once the first VR frame decodes, the tunnel slows and the projection layer of the stream crossfades in.

The `vr.state` messages go `idle → launching → running` (or `error`).

In VR mode, frames are shown as a projection layer using the pose they were rendered with, so the headset's compositor does the time warp. Double-pressing the menu button opens the RinCast overlay (Desktop, Recenter, Stats, Disconnect).

## Account server (`server`)
Go with bbolt storage. Passwords are hashed with argon2id. Access tokens are HS256 JWTs with rotating refresh tokens. The headset signs in with a device code. PCs hold a long-poll connection for connect requests.

A remote connection works like this:
1. The headset asks the server to connect to a PC.
2. The server hands both sides a one-time `connectSecret` and a rendezvous token.
3. Both sides register with the UDP rendezvous on port 38720 together with every address they can be reached on: LAN IPv4, global IPv6 and, on the PC, a router port mapping (PCP, NAT-PMP or UPnP). The server adds the public endpoints it observed and gives each side the other's list.
4. Both sides send to all of those addresses at once (hole punching). The first path that answers carries the session, and the headset switches to a better path later if one starts answering.
5. The server never relays stream traffic. If no direct path exists, the connection fails with an explanation.
6. The secret is mixed into the handshake, but the server knows it too, so it only protects against someone who isn't the server. What keeps a PC safe from a stolen password or a hostile server is the next step.
7. The headset has a long-lived identity key (Ed25519, in its settings) and signs each connection's temporary key with it. A PC only accepts headsets it has allowed, on every path, and pins that key the first time. A headset the PC doesn't know gets a prompt on the PC, even if its account is right. "Ask before a new headset connects" turns this off.

Streaming sockets are dual-stack (IPv4 and IPv6). With DS-Lite or another carrier NAT at home, IPv6 is usually the direct path.
