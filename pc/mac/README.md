# RinCast Streamer for macOS

Streams your Mac's displays and sound to the RinCast headset app (Meta Quest, PICO), with the
headset's controllers as mouse and keyboard. SteamVR doesn't exist on macOS, but VR games that AXRB
runs on the Mac can stream to the headset too: see
[docs/macos-streamer.md](../../docs/macos-streamer.md).

It is the same streamer as on Windows: the same pairing and approval of headsets, settings,
account, adaptive bitrate, loss recovery and frame pacing (`pc/streamer/src`). Only what touches
the system is macOS's own, in `pc/streamer/src/platform/mac`:

- **Capture:** ScreenCaptureKit, with the cursor drawn in, at each display's real pixels (a
  Retina display's backing resolution, so text stays sharp).
- **Encoding:** VideoToolbox in hardware, HEVC (10-bit where the Mac has it) or H.264, no
  B-frames, keyframes only when the headset needs one.
- **Sound:** ScreenCaptureKit's system audio (macOS 13 or later), as 48 kHz Opus like on
  Windows. The headset's microphone has no virtual device to go to on a Mac yet.
- **VR (experimental):** games from AXRB, over a bridge without SteamVR. Metal puts both eyes into
  one picture straight from the game's IOSurfaces, and VideoToolbox encodes it.
- **Mouse and keyboard:** CGEvents. The headset sends Windows key codes; they map to the Mac's key
  positions, so your own keyboard layout decides the characters.

`platform/posix` holds what macOS and Linux share (HTTP through libcurl, the terminal front end).

## Running it

Each release has `RinCast-<version>-macos-universal.zip`: one binary for Apple Silicon and Intel
Macs, this README and the licence texts.

```bash
unzip RinCast-<version>-macos-universal.zip
cd RinCast
./rincast-streamer
```

The usual download is `RinCast-<version>-macos-universal.dmg`: drag `RinCast.app` onto
Applications, then open it. The app shows a window and a menu bar item, so Terminal is not
needed. Closing the window leaves streaming running; **Quit RinCast** in the menu bar stops it.

The zip is still there for scripts. `./rincast-streamer` runs in Terminal, and when a new
headset wants to connect it asks there:

```
Quest 3 (Meta Quest 3) at 192.168.1.42 wants to connect. Allow? [y = always, o = once, n = no]
```

Headsets you allow with `y` connect without asking next time. Settings and keys are in
`~/Library/Application Support/RinCast`.

`RinCast.app` is **ad-hoc signed** (`codesign -s -`) and **not notarised** (that needs a paid
Apple Developer ID). After dragging it to Applications, Control-click the app and choose **Open**
the first time, or use **System Settings > Privacy & Security > Open Anyway**. If macOS still
blocks a quarantined copy:

```bash
xattr -dr com.apple.quarantine /Applications/RinCast.app
```

The zip's `rincast-streamer` is a plain binary. Clear quarantine the same way:

```bash
xattr -d com.apple.quarantine rincast-streamer
```

### Permissions

As long as one is missing, **Home** says so, with a button that takes you there:

1. **Screen Recording** (System Settings > Privacy & Security > Screen Recording), to capture the
   displays. Start RinCast again after allowing it.
2. **Accessibility** (System Settings > Privacy & Security > Accessibility), for the headset's
   mouse and keyboard.

The first launch also has a welcome there. Dismissing it is remembered in
`~/Library/Application Support/RinCast/macos-setup.json`. Opened from the disk image, Home offers to
copy the app to Applications.

Nothing from Homebrew is required: the bundle links only macOS frameworks and `libcurl`.

### The window

It's the Windows streamer's: the web page in [`pc/streamer/ui`](../streamer/ui), the same files, which
the build copies to `RinCast.app/Contents/Resources/ui`. `RCWebUi.mm` shows them in a WKWebView and
`webview-bridge.js` gives the page the `window.chrome.webview` it knows from WebView2. Change the page
there for both. Where a Mac differs, the page asks `onMac()`, and a text gets a `"key@mac"` entry in
`i18n.js`.

What the page asks for goes to the same `App::HandleUiMessage` as on Windows. `RCMacApp.mm` answers only
what is macOS's own: `allowScreenRecording`, `allowAccessibility`, `copyToApplications` and
`dismissWelcome`. What a Mac doesn't have is switched off or left out:

| On the page | On a Mac |
|---|---|
| SteamVR: start, restart, add the driver, controller compatibility | Left out. SteamVR isn't made for macOS; VR games come from AXRB |
| Audio: Steam's devices, switching default devices, headset microphone | Off. macOS has no virtual devices for them |
| Audio: also play on this Mac | Always on. macOS keeps playing the sound itself |
| Streaming: sharper center, adaptive quantization, two-pass encoding | Off, as on a PC without an NVIDIA or AMD encoder |
| General: Public networks, and the firewall and USB cable notices | Always on, and no notices. macOS asks about incoming connections itself |

## Building

Requirements: macOS 12.3 or later (13 for sound), the Xcode Command Line Tools
(`xcode-select --install`) and CMake 3.22 or later.

```bash
scripts/build-mac.sh              # universal binary, bridge tests + dist/RinCast-<version>-macos-universal.zip
scripts/build-mac.sh --test       # also runs the shared core tests
scripts/package-mac-dmg.sh        # RinCast.app + dist/RinCast-<version>-macos-universal.dmg
```

or with CMake directly:

```bash
cd pc/mac
cmake --preset arm64              # or x86_64, universal, debug
cmake --build --preset arm64
../../build/mac-arm64/rincast-streamer
```

CI builds and packages it on a macOS runner for every push and pull request, without `--test`:
hosted runners drop IPv6 link-local multicast, which the core tests' discovery check needs, and
can't grant the Screen Recording and Accessibility consents. On a normal Mac `--test` passes.

## Connecting from the headset

1. The Mac and the headset on the same network (5 or 6 GHz Wi-Fi works best).
2. Open RinCast on the headset (on a Quest: under *Unknown Sources*). The Mac shows up in its list.
3. Select it, and allow the headset in the RinCast window (or in Terminal if you started
   `rincast-streamer`).
