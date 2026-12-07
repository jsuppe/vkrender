# vkrender 1.0 — capability matrix (R1 inventory, 2026-12-06)

Every component on every platform, at vkrender `master` `4801f067` and FrameLink
`v1.0.0` (`edd46154`), as found on 2026-12-06. This is an inventory, not
qualification: R5 qualifies at FrameLink's gates.

**Tested** = run at this pin with the result below. **Build-only** = built at this
pin, not run. **Earlier** = last run at an older pin (date given), not rerun.
**Untested** = never run. Failures are recorded and stand.

Test hosts: the Windows RTX 5090 test host; the Linux test host (RTX 3090); a TCL
8483A tablet (Android 15, Mali-G52 MC2).

## Renderer and inputs

| Component | Windows | Linux | Android |
|---|---|---|---|
| Build at the pin | **Tested**: all targets, fresh clones | **Tested**: 239/239 targets | **Tested**: arm64-v8a and x86_64, renderer APK |
| Hosted-runner-free tests | **Tested**: `ctest --preset ci` 13/13 | **Tested**: `ctest --preset ci` 15/15 | n/a (Android tests run on the host in Linux CI) |
| GPU tests | **Tested**: `ctest --preset hardware` 5/5 (NV12 GPU output, scene output RGBA/RGB10 → NV12) | **Failed** 2 of 7 (`mixed_rgb_nv12_input`, `vulkan_sync_fd_contract`); 4 passed, 1 skipped. Cause: the host's NVIDIA driver is mismatched (userspace 580.196 after an automatic upgrade on 2026-12-04, kernel module 580.178), so Vulkan fell back to llvmpipe. Both tests passed at this pin on 2026-12-05. Rerun after a reboot | **Tested**: GPU capability, SYNC_FD ready/consumed (PASS), RGBA output pixels (23 frames, worst byte error 0) |
| FrameLink input into the renderer | **Tested** (2026-12-05, this pin): `nv12_service` NV12/BGRA 30/30, parity input 40 frames, stress pixels 600/600 BGRA and RGB10 | **Earlier** (2026-12-05, this pin, CTest 22/22) | **Tested**: 150 frames from a separate app process; screenshots show the input changing |
| Producer departure (decision 3) | **Tested** (2026-12-05): clean, killed, and forced-unconfirmed departures | Not applicable (decision 3 handling is Windows-only) | Not run |
| Compositor front door | `--serve` service: **Tested** | `--wayland`: **Tested** functionally on llvmpipe: `waylandsink` client, shm and dma-buf imports, 28 adoptions/5 s at 30 fps. GPU rerun after the reboot | Binder Surface: **Tested**: hidden producer 120 frames, control API, bounded JPEG preview, pause/resume, stream removal |
| Surface lifecycle | n/a | n/a | **Tested**: tracked and legacy release/reacquire, 20 rapid generations, renderer survives producer death |
| A/V session in slot zero | **Earlier** (6a identity, M6) | **Earlier** (6a identity, M6) | **Tested**: identity PASS, NV12 1280×720@60 and BGRA 640×360@60, 300/300 frames matched to transport, 1.003 presents/frame (100 ms latency). 1080p is limited by the synthetic test producer (R4) |
| Scene output (FrameLink consumer) | **Tested**: scene output RGBA/RGB10 → NV12 (hardware preset) | **Earlier** (CTest at this pin, 2026-12-05) | Display outputs: **Skipped** (no secondary display attached) |
| Control API (moderation) | **Tested**: `/api/status`, `/api/capabilities` 200; status shows the live stream | CTest only | **Tested** (Binder control) |

## Receivers

| Receiver | Windows | Linux | Android |
|---|---|---|---|
| AirPlay | `vkr_airplay` **Tested** (2026-12-05): `--selftest` 6/6 GPU path. CPU path not rerun. Live cast: **Untested** (needs an Apple device) | M17 stock UxPlay 1.73 as a Wayland client: **Tested** up to the sender: attaches to the compositor and advertises on `_airplay._tcp`. waylandsink warns that the compositor cannot scale (no `wp_viewporter`). Live cast **Untested** | APK **Tested** up to the sender: registers `vkrender` on `_airplay._tcp`. Live cast **Untested** |
| WebRTC (WHIP) | `vkr_webrtc` **Tested**: loopback WHIP sender (GStreamer `whipclientsink`), 1280×720 at 30.0 fps, 0 drops after the first second, ~150 adoptions/5 s | **Earlier** (M20/M22, August) | APK **Tested**: WHIP over Wi-Fi from a Linux sender, 30.0 fps, 0 drops, ~148 adoptions/5 s |
| Miracast | `vkr_miracast` **Build-only**. Live cast **Untested** since M16 (needs a Miracast source) | — | — |
| RTSP | `vkr_rtsp` **Build-only** at this pin; **Earlier** (M27, August) | **Earlier** (M27, cross-machine, August) | APK **Tested** for the first time: pulls H.264 from a local mediamtx (TCP fallback through `adb reverse`), ~30 fps into the renderer |

## Outputs and appliance (Windows unless noted)

| Component | Status |
|---|---|
| framecam (virtual camera, sibling repo) | **Build-only**: `framecam.exe`, `softcam.dll`, `vkrender_vcam_source.dll` built from framecam `5dd1a7a`. Not run: registration needs elevation. framecam had no FrameLink pin at R1; since 2026-12-06 it pins `v1.0.0` and enforces it (framecam `a6177548`, R2) |
| `vkr_appliance` launcher | **Build-only** at R1. Always passed `--window`, and `window=none` (vcam-only) failed. **Fixed after R1 (PR #34):** fullscreen by default, `windowed`, `none` → `--headless -1`; each mode tested on Windows in a non-interactive session (no monitors) |
| `vkr_web` (web front door, moderator console) | **Failed**: exits at startup because `webroot` is missing. The webroot is built by `scripts/build_web_payload.ps1` from the Flutter sender, and the test host has no Flutter |
| Installer (Inno Setup) | **Tested** compile: `vkrender-setup-0.28.0.exe` (3.0 MB), not published. It silently omits the web payload (`skipifsourcedoesntexist`), so the installed `vkr_web` would fail like the row above. **Fixed after R1 (PR #33):** a missing payload or AirPlay build now fails the compile unless left out with `/DNoWeb` / `/DNoAirplay` |
| Multi-display spanning, display outputs | **Untested** at this pin (one monitor on the test host) |
| Flutter WHIP sender (`sender/`) | CI 15/15 (hosted) |
| `vkdecoder` | Retired after R1 (R4, 2026-12-06) |
| Android `decoder` and `wall` APKs | `decoder`: CI build. `wall` (M30 spanning demo): built by `assembleDebug` |

## M24 and M25 re-checked item by item

M24 (scene-out consumers and virtual camera):
- `ConsumerHello`/`ConsumerConfig` pipe negotiation and the
  `vkrConnectConsumer`/`vkrAcquireFrame` consumer API: **superseded**. The legacy
  client path was deleted in M38; scene output is now a FrameLink consumer channel
  (`--scene-output`), tested above.
- Per-consumer off-screen render into the consumer's ring: implemented as FrameLink
  scene output; **tested** (Windows hardware preset).
- Virtual camera, DirectShow and Media Foundation tiers: moved to framecam (M36);
  **build-only** at this pin.

M25 (Windows presentation appliance):
- `presentation` layout (1 full, 2 top/bottom, 3 triangle, 4 quad): **implemented**
  (`SceneLayout::Presentation`, covered by `shared_scene_layouts`); not checked on a
  display at this pin.
- PIN authorization: WHIP and Miracast as recorded in M25 (August); AirPlay PIN has
  the three open defects (R3).
- Virtual camera gating: **implemented**. `win_service.cpp` publishes the scene
  only while an input has delivered a frame (`presenting && cameraOn`); not
  exercised end to end at this pin.
- Installer: **compiles**; the web payload gap below.

## Findings that feed R2–R4

1. **Android receivers leave a frozen tile when they are killed (R3/R4).** RTSP,
   WebRTC, AirPlay and decoder APKs take their Surface with
   `acquireInputSurface[Slot]`, which has no owner token. After both receiver apps
   were force-stopped, the renderer kept 2 streams at 0 adoptions until it was
   restarted. The renderer already supports owner-tracked Surfaces
   (`acquireInputSurfaceWithOwner`, `StreamOwners`), which release on Binder death;
   the receivers should use them. **Fixed after R1 (2026-12-06):** the receivers
   now take owner-tracked Surfaces; a force-stopped receiver's streams are released
   ([results](../ANDROID_SURFACE_LIFECYCLE.md#bundled-receivers-2026-12-06)).
2. **The web front door needs its payload (R2).** `vkr_web` refuses to start without
   `webroot`; the installer compiles without it and ships a `vkr_web` that cannot
   start. The installer should fail, not skip, when the web component is selected
   and the payload is missing; building the payload needs Flutter on the build host.
3. **Linux AirPlay: waylandsink wants `wp_viewporter` (R3).** UxPlay attaches and
   advertises; whether video displays correctly without scaling support is known
   only with a real mirror.
4. **The Linux test host needs a reboot** before any Linux GPU result (R1 rerun of
   the hardware preset, `--wayland` on the GPU, Linux receivers).
5. **On a host without working NVIDIA encode, `whipclientsink` picks `nvh264enc`
   and fails codec discovery.** A test-harness note, not a product defect: rank the
   NVIDIA encoders down for loopback senders.

## Components to decide (R1 → Jon)

Assumed in until decided: framecam virtual camera; A/V session in slot zero;
moderator console and control API; appliance launcher and installer. Also to
decide: `vkr_web` and its browser sender payload (needs a Flutter build); the
Android `decoder` and `wall` demo APKs; the Flutter WHIP sender as a shipped
component or a test tool.
