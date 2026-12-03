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
| `vkdecoder` | The original two-process RTSP pipeline, below |

Current status, milestones and open items: [ROADMAP.md](ROADMAP.md).

## The original two-process RTSP → Vulkan pipeline

Two cooperating processes that share decoded video frames through GPU memory,
with **zero copies between processes**: the texture the decoder writes is the
exact same GPU allocation the renderer samples. Runs on **Windows**
(D3D11VA → NT-handle sharing), **Linux** (VAAPI → dma-buf sharing — the
renderer samples the decoder's decode surfaces directly, no conversion pass
at all), and **Android** (MediaCodec → AHardwareBuffer sharing between an
activity and a service in separate processes). Platform deep-dives:
[docs/LINUX.md](docs/LINUX.md) · [docs/ANDROID.md](docs/ANDROID.md).

All decode pipelines are built on **GStreamer** (M9); the decode element
itself stays platform-native (D3D11 decoders, VA-API, MediaCodec).

```
┌────────── vkdecoder ─────────────┐         ┌────────── vkrenderer ────────────┐
│ GStreamer rtspsrc → decodebin3   │         │ GLFW + Vulkan 1.3 (volk)         │
│  → d3d11 decoders (our device)   │  named  │ VkImage imported from NT handle  │
│ VideoProcessorBlt:               │  pipe   │ (VK_KHR_external_memory_win32,   │
│   decode surface → shared BGRA   │ ──────► │  D3D11_TEXTURE, dedicated alloc) │
│   texture ring (default 4 slots) │         │ Timeline-semaphore sync          │
│ Shared D3D11 fences (x2)         │         │ (imported D3D11 fences)          │
└──────────────────────────────────┘         └──────────────────────────────────┘
```

Deep dive: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) · Plans: [ROADMAP.md](ROADMAP.md)

- **Textures**: ring of `B8G8R8A8_UNORM` textures created with
  `D3D11_RESOURCE_MISC_SHARED | SHARED_NTHANDLE`, exported via
  `IDXGIResource1::CreateSharedHandle`, duplicated once into the renderer
  process, imported with `VkImportMemoryWin32HandleInfoKHR` +
  `VkMemoryDedicatedAllocateInfo`.
- **Sync**: two shared `ID3D11Fence` objects imported into Vulkan as timeline
  semaphores (`VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT`).
  `frameReady` is signaled by the decoder after each blit; `frameConsumed` is
  signaled by the renderer to release older slots. Monotonic 64-bit values,
  no keyed mutex, no CPU waits in the render loop.
- **Protocol** ([common/protocol.h](common/protocol.h)): `Hello` (renderer pid +
  Vulkan device LUID, which drives the decoder's adapter choice), `PoolDesc`
  (handles + geometry + colorimetry), `FrameReady { slot, fenceValue, pts }`,
  `StreamReset`. Transport is a named pipe; the message layer is
  platform-agnostic and carries dma-buf plane layouts for a future Linux
  (VAAPI) backend.

## Why BGRA and not NV12?

Sharing the NV12 texture directly and sampling it in Vulkan (via
`VkSamplerYcbcrConversion` or plane views) **does not work on current NVIDIA
Windows drivers** (tested: RTX 5090, driver 596.36): the imported image's
luma plane reads correctly, but the driver's computed plane-1 (chroma) offset
does not match the D3D11 NV12 allocation layout — chroma reads return garbage
and GPU-fault the device (`VK_ERROR_DEVICE_LOST`). Win32 external memory has
no equivalent of DRM format modifiers to describe plane layouts explicitly.

So the decoder does the NV12→BGRA conversion with the fixed-function D3D11
VideoProcessor (`VideoProcessorBlt`, which also handles BT.601/709 and range,
and crops coded size → display size). This replaces the GPU copy that would
otherwise be needed to get frames out of the decoder's DPB array texture, so
the pipeline still performs exactly **one** GPU operation per frame in the
decoder and **zero** copies between processes. On Linux, VAAPI dma-buf export
carries explicit plane layouts, so the NV12 path (already implemented in the
renderer) should work there.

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

**Linux** (GStreamer ≥ 1.22 + libva from the distro; full details, NVIDIA
setup, and no-sudo bootstrap in [docs/LINUX.md](docs/LINUX.md)):

```bash
sudo apt install cmake ninja-build g++ pkg-config libgstreamer1.0-dev \
  libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev \
  libva-dev libdrm-dev xorg-dev libwayland-dev libxkbcommon-dev wayland-protocols
cmake --preset ci
cmake --build --preset ci && ctest --preset ci
```

`ctest --preset ci` runs the GPU-free tests that hosted CI runs. On Windows, put
GStreamer's `bin` directory on `PATH` first; otherwise the A/V tests cannot load
their DLLs and fail with exit code `0xc00004bc`. On a machine
with a GPU, `ctest --preset hardware` runs the GPU tests as well, including the
Windows scene-output check (`scene_output_rgba_nv12`, `scene_output_rgb10_nv12`).

## Run

The original pipeline: start the decoder (it waits for the renderer on the pipe), then the renderer:

```bash
build/Release/vkdecoder.exe --url rtsp://camera:8554/stream
```

```bash
build/Release/vkrenderer.exe
```

Options: `--pipe <name>` on both ends to run multiple instances;
`--pool-size <2-8>` on the decoder (default 4);
`--pacing latest|pts` on the renderer (default `latest` = lowest latency,
`pts` = smooth clock-anchored playback).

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

Codecs: H.264 and H.265 (8-bit and 10-bit) verified via the D3D11 hardware
decoders; 10-bit sources are shared as RGB10A2. AV1 should work on
AV1-capable GPUs but is untested (no AV1-over-RTSP local loop test).

Both processes are resilient: the decoder auto-reconnects to the RTSP source
with backoff and serves renderer restarts; the renderer redials a restarted
decoder and shows the last frame (with status in the title bar) during any
outage.

### Latency

The design is latest-frame-wins end to end: the pool is a recycling ring
(depth adds drop-resistance headroom, **not** display latency), the renderer
always adopts the newest decoded frame and skips stale ones, presentation
uses MAILBOX when the driver offers it, and the RTSP receive path runs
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

then `vkdecoder --url rtsp://127.0.0.1:8554/test` + `vkrenderer`.

## Debug switches (renderer, env vars)

- `VKR_NO_VIDEO_DRAW=1` — import and sync but never sample (isolates sampling issues)
- `VKR_NO_TIMELINE_WAIT=1` — skip the frameReady wait
- `VKR_NO_EXTERNAL_BARRIER=1` — skip EXTERNAL queue-family barriers
- `VKR_DEBUG_COPY_TEST=1` — one-shot copy-readback of the imported texture with byte dump

Validation layers are enabled automatically in Debug builds when
`VK_LAYER_KHRONOS_validation` is present on the system (e.g. LunarG SDK installed).

## Layout

```
renderer/   vkrenderer: Vulkan scene, FrameLink inputs/outputs, control API, Wayland compositor
client/     receivers (Miracast, WebRTC/WHIP, RTSP), vkr_web console, vkr_appliance, client demo
decoder/    vkdecoder: GStreamer RTSP + platform decode (original pipeline)
common/     protocol + IPC for the original pipeline (named pipe / SEQPACKET UDS)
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
