# vkrender — a Vulkan presentation compositor

vkrender composites live presentation streams onto one animated Vulkan scene and
publishes the result: to windows or every display, to other processes over
[FrameLink](https://github.com/jsuppe/framelink), and from there to an OS virtual
camera. Streams arrive through FrameLink as zero-copy GPU frames.

| Part | What it does |
|---|---|
| `vkrenderer --serve [pipe]` (Windows) | The compositor service. Pre-creates twelve FrameLink input slots (`<pipe>.in.0` … `.in.11`), publishes the scene to `<pipe>.scene` or `--scene-output` channels (BGRA, RGBA, RGB10A2 or NV12), and serves the control API on `127.0.0.1:8875` |
| `vkrenderer --wayland [socket]` (Linux) | The same scene as a minimal Wayland compositor: each Wayland client is a stream |
| Android APKs | Renderer service that hands out Surfaces over Binder, plus receiver apps (see [docs/ANDROID.md](docs/ANDROID.md)) |
| Receivers | `vkr_miracast`, `vkr_webrtc` (WHIP), `vkr_rtsp`, and AirPlay in [vkrender-airplay](https://github.com/jsuppe/vkrender-airplay); each is a FrameLink producer on an input slot |
| A/V sessions | `--av-session` plays one FrameLink audio/video session in slot zero on the audio clock ([docs/M4_PLAYBACK.md](docs/M4_PLAYBACK.md)) |
| Virtual camera | [framecam](https://github.com/jsuppe/framecam) consumes the scene output and registers a Windows camera |
| Control | HTTP API, the moderator console `vkr_web` ([docs/MODERATOR.md](docs/MODERATOR.md)) and an on-screen panel |
| Appliance | `vkr_appliance` launcher and an installer ([installer/README.md](installer/README.md)) |

Current status, milestones and open items: [ROADMAP.md](ROADMAP.md).

## History: the original two-process pipeline

vkrender began (M1–M12) as two processes, `vkdecoder` and `vkrenderer`, that
shared decoded RTSP frames through GPU memory over a private named-pipe / Unix
socket protocol: D3D11 decoders and NT-handle sharing on Windows, VAAPI and
dma-buf on Linux. On Windows the decoder converted to BGRA with the D3D11
VideoProcessor, because NVIDIA's Vulkan import of shared D3D11 NV12 textures
reads the wrong chroma plane. The compositor, the receivers and FrameLink grew
out of it. `vkdecoder` and its protocol were retired for 1.0: `vkr_rtsp` is the
RTSP receiver now, and the Android decoder APK keeps its own GStreamer
MediaCodec path. The last revision with `vkdecoder` is `7a72cff`; its design
is in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) and
[docs/LINUX.md](docs/LINUX.md) §1–7.

## Build

FrameLink is pinned to the exact revision in
[`cmake/framelink-revision.txt`](cmake/framelink-revision.txt) (protocol **6**).
Use a clean checkout at that revision and explicitly select it with
`-DFRAMELINK_DIR=/path/to/framelink`. CMake rejects older/mismatched revisions
and edited implementation files. The sibling `../framelink` default is only
a convenience path, not permission to use an arbitrary installed version.
Do not reset another agent's checkout; create a dedicated worktree instead.

Android renderer APK (Gradle 8.14, SDK 36, NDK 27.0.12077973):

```sh
gradle -p android --configure-on-demand :renderer:assembleDebug \
  -PframelinkDir=/path/to/pinned/framelink
```

This builds arm64-v8a and x86_64; compilation does not establish emulator/device
runtime support. Surface/Binder input remains available alongside native
FrameLink input. Windows retained-device owners are not an Android requirement.
See [integration status](docs/FRAMELINK_CURRENT.md) for validation boundaries.

No Vulkan SDK required on either OS — Vulkan-Headers, volk, GLFW and glslang
are fetched by CMake.

The same preset builds every desktop platform (Ninja, Release; see
`CMakePresets.json`). Binaries land in `build/Release/` on Linux and Windows
alike. FrameLink is built from a checkout beside this one (`../framelink`) or
from `-DFRAMELINK_DIR=<path>`; CI uses the revision pinned in
`.github/workflows/build.yml`.

**Windows** (Visual Studio C++ build tools, CMake 3.24+, Ninja, and the
GStreamer MSVC x86_64 **runtime + devel** MSIs from gstreamer.freedesktop.org).
Run from a Visual Studio x64 developer prompt so Ninja finds MSVC:

```bash
cmake --preset ci
cmake --build --preset ci
ctest --preset ci
```

**Linux** (GStreamer ≥ 1.22 from the distro; the Wayland compositor is in
[docs/LINUX.md](docs/LINUX.md) §8):

```bash
sudo apt install cmake ninja-build g++ pkg-config libgstreamer1.0-dev \
  libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev \
  libdrm-dev libgbm-dev xorg-dev libwayland-dev libxkbcommon-dev wayland-protocols
cmake --preset ci
cmake --build --preset ci && ctest --preset ci
```

`ctest --preset ci` runs the GPU-free tests that hosted CI runs. On Windows, put
GStreamer's `bin` directory on `PATH` first; otherwise the A/V tests cannot load
their DLLs and fail with exit code `0xc00004bc`. On a machine
with a GPU, `ctest --preset hardware` runs the GPU tests as well, including the
Windows scene-output check (`scene_output_rgba_nv12`, `scene_output_rgb10_nv12`).

## Run

**Linux compositor mode (M13)**: `vkrenderer --wayland [socket]` turns the
renderer into a minimal Wayland compositor — any Wayland client (GStreamer
`waylandsink`, mpv, ...) becomes a zero-copy video producer, one stream per
client on the two-cube scene. See [ROADMAP.md](ROADMAP.md#m13) and
docs/LINUX.md.

**Windows service mode (M14/M38)**: `vkrenderer --serve [pipe]` pre-creates
twelve [framelink](https://github.com/jsuppe/framelink) input channels
(`<pipe>.in.0` … `.in.11`). Any D3D11 app takes a free one with
`flOpenProducerSlot` and gets a shared-texture ring with GPU-side fencing;
each occupied slot is one stream on the scene. Demo: `vkr_client_demo.exe`.
The bespoke `vkrender_client` API this used to ship was retired in M38 —
one transport, and a published one.

**Fullscreen across every display**: `--serve` and `--wayland` now open one
borderless window per monitor unless you pass `--window` or `--windowed`. Each
window's slice of the single scene comes from that monitor's position and size
in the OS display settings, so rearranging displays there rearranges the scene
on the next start. `--bezel px` hides content behind each panel's frame.

**On-screen controls**: a Dear ImGui panel on the primary display changes the
layout, pause, speed, backdrop, camera feed, per-stream hide/pin/solo/kick,
rotation and which secondary displays are in use, all at runtime. TAB hides it,
ESC stops the renderer from any display, and `--no-panel` turns it off. It sends
the same commands as the web console and is drawn after the camera and
scene-output captures. The console's live preview does show it.

**AirPlay receiver on Android (M18)**: a third APK
(`dev.vkrender.airplay`, install alongside the renderer app) makes the
tablet an AirPlay mirroring sink — iPhones/iPads/Macs see "vkrender" in
Screen Mirroring and the mirror lands on the cube. GPLv3 (vendored UxPlay
core); needs a multicast-friendly Wi-Fi network.

**AirPlay receiver (M17, Linux)**: run the compositor
(`vkrenderer --wayland vkrender-0 --headless -1` on a headless box) and
`WAYLAND_DISPLAY=vkrender-0 uxplay -n vkrender -nh -vs waylandsink` —
Apple devices see "vkrender" in Screen Mirroring and the mirror becomes a
scene stream. (`apt install uxplay`; avahi must be running.)

**AirPlay receiver (M19, Windows)**: now its own public repository —
[jsuppe/vkrender-airplay](https://github.com/jsuppe/vkrender-airplay)
(GPLv3, standalone `vkr_airplay.exe`). It depends on framelink rather than
on this repo, and takes an input slot like any other producer. Live-cast
verified from a macOS 26.5 sender.

**Miracast receiver (M16, Windows)**: `vkr_miracast.exe` makes the machine
a discoverable cast target ("vkrender") and feeds the cast into the scene as
a normal producer stream. **Check first: Settings → System → Projecting to
this PC.** Receiving Miracast needs a Wi-Fi driver that provides the sink
role; many adapters (including current Wi-Fi 6E parts) can only *send*, and
`netsh wlan show driver`'s "Wireless Display Supported" line describes
sending, not receiving. `Start()` runs under a watchdog so an unavailable
sink is reported instead of hanging. Full investigation:
[docs/MIRACAST.md](docs/MIRACAST.md).

**PIN authorization (M25, Windows)**: set `VKR_PIN=1234` (fixed) or
`VKR_PIN=auto` (fresh 4-digit code per connection) before starting a
receiver. When a sender connects, the PIN appears as a topmost overlay on
the display and the sender must supply it: WebRTC/WHIP answers `401` with a
Bearer challenge (the Flutter sender prompts; OBS et al. accept a bearer
token), Miracast uses the protocol's own PIN flow, AirPlay uses RAOP's.
Unset (or `off`) leaves receivers open.

**WebRTC / WHIP receiver (M20, all three platforms)**: one shared GStreamer
stack — `whipserversrc` (WebRTC-HTTP Ingestion) — lets any browser, OBS, or
WHIP sender push into the scene as a producer. No signaling server: POST the
SDP offer to `http://<host>:PORT/whip/endpoint`. **Windows** `vkr_webrtc.exe`
and **Linux** (`whipserversrc ! decodebin ! waylandsink` into the compositor)
are verified end-to-end; **Android** (`dev.vkrender.webrtc` APK) builds with
the full WebRTC stack linked, device verification pending. gst-plugins-rs is
MPL-2.0. Adding it touched zero renderer/producer code — each receiver is a
thin front-end onto the front door that already existed.

**Multi-window + controls (M15, `--serve`/`--wayland`)**: repeatable
`--window WxH+X+Y` spans one seamless scene across windows/displays.
Runtime keys: `L` layout (two-cubes / single-cube / stream wall), `SPACE`
pause, `-`/`=` speed, `B` backdrop, `1`-`9` remove/restore a stream from
the scene (`0` all), `P` snapshot each window to `scene-w<N>.ppm`, `ESC`
quit.

### Latency

The design is latest-frame-wins end to end: the pool is a recycling ring
(depth adds drop-resistance headroom, **not** display latency), the renderer
always adopts the newest frame and skips stale ones, presentation
uses MAILBOX when the driver offers it, and the RTSP receiver runs
with a 100 ms jitter cap (`rtspsrc latency=100`). Residual latency comes from the encoder
(disable B-frames at the source) and one vsync of display timing. Details in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#5-latency-design).

### Local test stream

```bash
# terminal 1: RTSP server (https://github.com/bluenviron/mediamtx)
mediamtx.exe

# terminal 2: publish a test pattern (any ffmpeg CLI build)
ffmpeg -re -f lavfi -i testsrc2=size=1920x1080:rate=30 -c:v libx264 -preset veryfast -tune zerolatency -pix_fmt yuv420p -f rtsp rtsp://127.0.0.1:8554/test
```

then the renderer and the RTSP receiver: `vkrenderer --serve` and
`vkr_rtsp --url rtsp://127.0.0.1:8554/test` on Windows; `vkrenderer --wayland`
and `WAYLAND_DISPLAY=vkrender-0 vkr_rtsp --url rtsp://127.0.0.1:8554/test` on
Linux. More sources can be added at runtime ([docs/RTSP.md](docs/RTSP.md)).

## Debug switches (renderer, env vars)

- `VKR_NO_EXTERNAL_BARRIER=1` — skip EXTERNAL queue-family barriers

Validation layers are enabled automatically in Debug builds when
`VK_LAYER_KHRONOS_validation` is present on the system (e.g. LunarG SDK installed).

## Layout

```
renderer/   vkrenderer: Vulkan scene, FrameLink inputs/outputs, control API, Wayland compositor
client/     receivers (Miracast, WebRTC/WHIP, RTSP), vkr_web console, vkr_appliance, client demo
decoder/    GStreamer → MediaCodec Surface decoder used by the Android decoder APK
common/     shared-surface descriptor types and logging
android/    renderer service app and receiver/decoder apps (see docs/ANDROID.md)
sender/     Flutter WebRTC/WHIP sender
installer/  Windows appliance installer
test/       ctest programs and the Windows/Linux integration scripts
examples/   FrameLink BGRA/NV12 side-by-side comparison
scripts/    Android GStreamer prebuilt fetch/prune, web payload, legacy FFmpeg cross-build
docs/       design notes, platform guides and dated evidence
```

## Roadmap

See [ROADMAP.md](ROADMAP.md), which opens with the current status. Renderer
milestones through M43 have been built; FrameLink integration tracks FrameLink
1.0.0 (pin `v1.0.0`, `edd46154`, in `cmake/framelink-revision.txt`; see
[docs/FRAMELINK_CURRENT.md](docs/FRAMELINK_CURRENT.md)). The backlog and future ideas live there and in
the GitHub issues.

### NV12 FrameLink scene output (Windows)

The service can publish its rendered scene to a consumer-owned NV12 channel,
using GPU conversion with fence-ordered delivery. BGRA output remains supported.
See [NV12 output setup, architecture and tests](docs/NV12_OUTPUT.md).

Opt-in CPU/GPU performance evaluation: [tracing audit and capture guide](docs/PERFORMANCE_TRACING.md).
