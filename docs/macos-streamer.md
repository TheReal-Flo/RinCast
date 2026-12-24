# VR from a Mac: the macOS streamer and AXRB

RinCast's macOS streamer shows two things in a Quest or PICO headset: the Mac's desktop
([pc/mac/README.md](../pc/mac/README.md)), and the VR games that
[AXRB](https://github.com/Android-XR-Bridge/AXRB) runs on that Mac. SteamVR isn't involved: AXRB
hands its pictures to the streamer directly, and gets the headset's tracking back.

```
 AXRB (the game, Metal/MoltenVK)          rincast-streamer                       headset
 ┌──────────────────────────┐ IOSurfaces ┌─────────────────────────────┐        ┌──────────────┐
 │ renders both eyes into   │───────────►│ Metal: both eyes → NV12/P010│        │              │
 │ IOSurfaces it owns       │ FRAME_     │ VideoToolbox: HEVC/H.264/AV1│ video  │ RinCast app, │
 │                          │ SUBMIT     │ VideoSender (FEC, bitrate)  │───────►│ unchanged    │
 │ poses, buttons, hands    │◄───────────│ tracking, haptics           │◄───────│              │
 └──────────────────────────┘ /tmp/…shm  └─────────────────────────────┘        └──────────────┘
```

> **State of this code.** It was written on a Windows PC. The portable parts are tested there and on
> Linux, and the macOS parts were only checked for syntax and against a simulated Metal and
> VideoToolbox. They haven't been compiled by Xcode's tools or run on a Mac yet. The steps below go
> from the smallest check to the whole chain, so that a failure is easy to place.

## 1. Build

You need macOS 12.3 or later (13 for sound), the Xcode Command Line Tools and CMake 3.22 or later:

```sh
xcode-select --install
brew install cmake
```

The full Xcode isn't needed. From the repository's root:

```sh
cd pc/mac
cmake --preset arm64            # Apple Silicon. Also: x86_64, universal, debug
cmake --build --preset arm64
cd ../..
```

The programs are in `build/mac-arm64/` (`build/mac-<preset>/`):

| Program | What it is |
|---|---|
| `rincast-streamer` | The streamer |
| `axrb-tests/rincast-axrb-tests` | Tests of the bridge to AXRB |
| `rincast-core/rincast-core-tests` | Tests of the shared core (network, encryption, video packets) |
| `axrb-sim` | Stands in for AXRB: draws a test room and sends it over the bridge |
| `headset-sim` | Stands in for a headset: connects and writes the video it gets to a file |
| `RinCast.app` | The same streamer with a window and a menu bar item (`scripts/package-mac-dmg.sh`) |

`scripts/build-mac.sh` builds the universal binary and the release zip instead
([docs/BUILDING.md](BUILDING.md#macos-streamer)).

## 2. Run the tests

```sh
build/mac-arm64/axrb-tests/rincast-axrb-tests       # ends with ALL AXRB BRIDGE TESTS PASSED
build/mac-arm64/rincast-core/rincast-core-tests
```

The core tests look for a PC on the network, so they need a network connection.

## 3. Try the pipeline without a headset or AXRB

This uses the real bridge, Metal, VideoToolbox and network code. Open three Terminal windows in the
repository's root.

```sh
# 1: the streamer
build/mac-arm64/rincast-streamer

# 2: the headset. Answer "y" in window 1 when it asks to connect.
mkdir -p build/sim
build/mac-arm64/headset-sim --pc 127.0.0.1 --vr --seconds 30 --out build/sim

# 3: the game, while headset-sim runs
build/mac-arm64/axrb-sim
```

Window 3 first says how the pictures travel: `surfaces by app.rincast.axrb-bridge.<pid>` and
`registered by Mach port`. Then it prints a line a second with the frames encoded and dropped, how
long the streamer held their images (`held … ms`), and the headset's pose and buttons. `headset-sim`
asks for 90 Hz, so about 90 frames a second should be encoded and few or none dropped. Afterwards,
look at what the headset received (`brew install ffmpeg`):

```sh
ffplay build/sim/stream0.h265
```

It shows a room with a grid, both eyes side by side. The room should stay in place while the
simulated head moves.

`axrb-sim` has options for the other ways AXRB may hand over pictures: `--float` (RGBA16F, linear),
`--separate` (one swapchain per eye), `--surface-id` (without Mach ports) and `--size 2064x2208`.

## 4. Stream a game to the headset

1. Have the Mac and the headset on the same network: 5 or 6 GHz Wi-Fi, and the Mac on Ethernet if
   possible.
2. Start the streamer and leave it running:

   ```sh
   build/mac-arm64/rincast-streamer
   ```

   The first time, macOS asks to let Terminal record the screen and control the Mac. Start the
   streamer again after allowing them. The game's picture and tracking need neither, but its sound
   comes with the first (and with macOS 13 or later), and the desktop view needs both. If macOS
   asks about incoming connections or the local network, allow that too.
3. Open RinCast on the headset and choose the Mac. In Terminal, answer `y` (always), `o` (once) or
   `n` (no):

   ```
   Quest 3 (Meta Quest 3) at 192.168.1.42 wants to connect. Allow? [y = always, o = once, n = no]
   ```

4. Start a game in AXRB with its RinCast backend. The game opens in the headset by itself.

The order matters a little: games ask for a headset when they start, and AXRB waits 10 seconds for
one (`AXRB_RINCAST_WAIT=<seconds>` changes that). A game that already runs survives a restart of the
streamer or a headset that reconnects.

How to choose the RinCast backend (`AXRB_XR_BACKEND`) and start a game is up to AXRB; see its own
documentation. To try the headset without AXRB, run `axrb-sim` in step 4.

The headset app is the normal one and still says "SteamVR" in places. On a Mac, its **SteamVR**
button goes back into the running game, or says that no game is running in AXRB. Its games list
doesn't show AXRB's games: start them on the Mac.

### Settings

They are in `~/Library/Application Support/RinCast/settings.json`, with the same names as on Windows.
Quit the streamer before editing the file. The headset's own settings (resolution, refresh rate,
bitrate, codec) apply as with a PC.

### A different socket

The streamer listens on `/tmp/rincast-axrb-bridge.sock`. Set `RINCAST_BRIDGE_SOCKET` to the same path
for the streamer and for AXRB (or `axrb-sim`) to use another one:

```sh
export RINCAST_BRIDGE_SOCKET=/tmp/my-test.sock
```

The tracking file is then `<socket>.tracking` instead of `/tmp/rincast-axrb-tracking.shm`; AXRB learns
its name from the streamer.

## When something doesn't work

The log is `~/Library/Application Support/RinCast/logs/streamer.log`:

```sh
tail -f ~/Library/Application\ Support/RinCast/logs/streamer.log
```

A game that works leaves these lines in it, in this order: `AXRB bridge ready on …`,
`AXRB bridge: … connected (pid …), running …`, `AXRB bridge: swapchain …`,
`AXRB bridge: … is rendering`, `VR: first frame from …`.

| What you see | What it means |
|---|---|
| macOS won't open a downloaded `rincast-streamer` | It isn't signed. Run `xattr -d com.apple.quarantine rincast-streamer`. One you built yourself isn't affected. |
| "Is another copy running?" | A streamer is still running. Quit it: `pkill rincast-streamer`. |
| `another streamer already listens on …` | The same, for the bridge's socket. |
| `… is there and isn't ours` | A file that isn't your socket is at that path. Look at it, then remove it or use another path. |
| `no Mach service (…); taking surfaces by their id only` | Usually a streamer started over SSH. It still works, but only with a game that shares its surfaces globally. Start the streamer from Terminal on the Mac itself. |
| `not every surface of swapchain … arrived by Mach port` | The game couldn't send its surfaces. Try `axrb-sim`: if that works, the fault is in AXRB. |
| `refused a second client` | Two games, or a game and `axrb-sim`, are connected at once. Quit one. |
| `the compositor's kernel didn't compile: …` | A Metal error, with its text. Please report it. |
| The headset says that no game is running | The game isn't connected to the bridge. Check that it uses the RinCast backend and the same `RINCAST_BRIDGE_SOCKET`. |
| The headset doesn't list the Mac | Both must be on the same network. Check **System Settings > Network > Firewall**. |

## How it works

The contract between the two programs is `pc/common/rincast_axrb_bridge.h`, version 1. AXRB has the
same file, and both copies have to stay byte for byte the same: a change needs both sides, and a new
version number if an older program could misread it.

**Bridge** (`pc/streamer/src/vr/axrb`). A Unix socket with messages of a 16-byte header and a fixed
payload. Only programs of the same user may connect, one at a time.

1. `HELLO` from AXRB, `CONFIG` back: the headset, picture size, refresh rate, fields of view, eye
   positions, the Mach service and the tracking file. `CONFIG` is sent again when any of it changes.
2. `SWAPCHAIN_REGISTER` names the IOSurfaces of a swapchain. They come as Mach ports, or as global
   surface ids where ports aren't possible.
3. `FRAME_SUBMIT` says which images hold the eyes, with the poses and the tracking sample they were
   rendered with. `FRAME_RELEASE` gives the images back as soon as the compositor has read them,
   without waiting for the encoder. A frame that a newer one overtakes is released as dropped. While
   a running game sends none, as when it loads, the headset keeps showing the last one.
4. `TRACKING_STATE` (head, controllers, buttons, 26 joints per hand) goes into a shared memory file
   with a sequence lock, or over the socket if the file can't be made.
5. `HAPTIC_EVENT` goes to the headset's controllers.

`axrb_wire` packs and checks messages, `axrb_session` holds the protocol's state and the frames,
`axrb_tracking` converts the headset's tracking, and `axrb_server` owns the socket and the files.
The first three know nothing of the operating system, so they are tested everywhere.

**Compositor** (`platform/mac/metal_compositor.mm`, `vr_composite.metal`). One compute pass reads the
two eyes straight from AXRB's IOSurfaces and writes them side by side, scaled and converted to BT.709
limited range, into a `CVPixelBuffer` that VideoToolbox encodes without a copy. The kernel's text is
part of the program and is compiled when VR starts.

**Encoder** (`platform/mac/vt_encoder.mm`). `VTCompressionSession` in real time without frame
reordering, with low-latency rate control where the encoder has it. Keyframes are only made when the
headset asks, and the bitrate follows the network. HEVC is the default; 10 bits are a setting on the
headset. H.264 works up to 4096×2304 for both eyes together, so the picture is scaled
down for it. AV1 is offered only if the Mac says that it has a hardware encoder for it; at the time of
writing no Mac is known to.

**Stream** (`platform/mac/vr_stream_mac.mm`, `stream/vr_stream_common.cpp`). Takes the newest frame,
composites and encodes it, and hands it to the same `VideoSender` as on Windows. Nothing in the
network protocol changed, so the headset app needs no update.

## Not there yet

- The headset's microphone: macOS has no virtual microphone to play it into.
- Foveated encoding and recovery without a keyframe, which are NVENC features.
- A fuller settings UI like the Windows streamer. The Mac app has a window, a menu bar item,
  headset approval and start/stop; codec and bitrate still follow the headset and `settings.json`.
- AXRB's games in the headset's games list.
