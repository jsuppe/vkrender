# vkrender 1.0.0 — release plan

Proposed and R0 decided by Jon on 2026-12-06. vkrender has never had a
versioned release (the August `client-sdk` release was retired in M38). This
plan takes the compositor, its receivers and the Windows appliance to 1.0.0 on
FrameLink 1.0.x. Milestones are R0–R6, so they don't clash with the renderer's
M1–M43.

Rules carried over from FrameLink M6/M7: every failure is recorded and stands (a
repeat run does not replace it); gate, scope and API decisions are Jon's; merges
to `master`, tags and releases only with Jon's approval.

## R0 — Scope and gates (decided 2026-12-06)

| Decision | Jon's choice |
|---|---|
| Platforms | **Windows, Linux and Android equally**: all three qualified to the same gates |
| Receivers supported in 1.0 | **AirPlay, WebRTC (WHIP), Miracast, RTSP** |
| Receiver coverage | **Add Linux AirPlay**. Miracast stays Windows-only (Windows API) |
| `vkdecoder` (original two-process RTSP pipeline, not FrameLink) | **Retire it** |
| Delivery | **Source only**: tag, release notes and docs; no binaries |
| Qualification gates | **FrameLink's gates**, end to end through the compositor (R5) |
| Dependency pins | **Pin all three**: vkrender and vkrender-airplay on FrameLink `v1.0.0`; framecam gets the same enforced pin |

Not decided yet, and needed before R5: the component list beyond receivers.
The scene output and virtual camera (framecam), the A/V session in slot zero,
the moderator console and control API, and the appliance and installer are
assumed **in** until R1's inventory says otherwise.

Receivers by platform as implemented today (R1 confirms each):

| Receiver | Windows | Linux | Android |
|---|---|---|---|
| AirPlay | `vkr_airplay` (vkrender-airplay, GPLv3) | stock UxPlay as a Wayland client of `vkrenderer --wayland` (M17) | airplay APK (vendored UxPlay core, GPLv3) |
| WebRTC (WHIP) | `vkr_webrtc` | `vkr_webrtc` | webrtc APK |
| Miracast | `vkr_miracast` | — (Windows API) | — |
| RTSP | `vkr_rtsp` | `vkr_rtsp` | rtsp APK |

## R1 — Inventory and capability matrix

Results: [CAPABILITY_MATRIX.md](CAPABILITY_MATRIX.md) (2026-12-06).

- [x] Re-check M24 (scene-out consumers, virtual camera) and M25 (appliance) item by item.
- [x] For every component × platform, record **tested / build-only / untested** with the evidence.
- [x] Android on a device at the FrameLink 1.0.0 pin: renderer, Binder surfaces, lifecycle, A/V input, RTSP and WHIP receivers live, AirPlay advertisement.
- [ ] Linux `--wayland` at the pin: functional on llvmpipe only. **Blocked**: the Linux test host needs a reboot (NVIDIA driver mismatch); then rerun `ctest --preset hardware` (2 failures recorded) and the compositor on the GPU.
- [x] Linux AirPlay: the M17 path still attaches and advertises (UxPlay 1.73); live video needs an Apple device (R3).
- [ ] Decide the remaining components (matrix, last section) with Jon.

## R2 — Appliance and outputs complete

- [x] Appliance can use fullscreen across displays (it always passes `--window` today). Done 2026-12-06 (PR #34): `window=` empty now means fullscreen on every display, `windowed` one window, `none` the vcam-only service (`--headless -1`; it was broken: the renderer rejected `--window none` and exited). Argument passing tested on Windows; fullscreen on real displays is part of the multi-display item below.
- [ ] Installer complete: renderer, receivers, framecam, vkrender-airplay, GStreamer runtime check. (Source-only release: the installer is built from source and checked, not published.)
- [ ] Presentation layout and virtual-camera gating finished (M25).
- [ ] Multi-display fullscreen and the display on/off controls tested on two or more real displays. **Needs a second monitor on the Windows test host.**
- [x] framecam: enforced FrameLink pin (`cmake/framelink-revision.txt`, as vkrender does). Done 2026-12-06 (framecam PR #2, merge `a6177548`): configure refuses another revision, local FrameLink edits or a protocol other than 6, and inside vkrender it checks that vkrender's FrameLink matches framecam's pin. Tested on Windows: standalone at `v1.0.0` builds; `v1.0.0~1` and a local edit are refused; inside vkrender both pins agree and everything builds.
- [x] Web front door: the installer must fail, not skip, when the web component is selected and `installer/payload/webroot` is missing (today the installed `vkr_web` cannot start). The payload build needs Flutter on the build host. Done 2026-12-06 (PR #33): ISCC stops with an error when the payload or the vkrender-airplay build is missing; `/DNoWeb` / `/DNoAirplay` leave a component out on purpose. Compile-tested in five cases; no installer was run.
- [ ] Linux and Android equivalents of the outputs that 1.0 advertises there (scene output; display outputs on Android), per R1.

## R3 — Receivers work with real senders, on every platform where they exist

- [x] AirPlay PIN pairing (M25): fix the three defects found on 2026-08-09: a fixed `VKR_PIN` is ignored; the overlay window never appears; a wrong PIN crashes the receiver and drops its mDNS advertisement.
  - Code side done 2026-12-06. The fixed PIN and the first wrong-PIN crash were already fixed on 2026-08-09 (vkrender-airplay `75b7c88`); the record was never updated. vkrender-airplay `fix/pin-hardening` fixes the rest:
    - a second wrong PIN on one connection crashed the receiver (NULL SRP state; reproduced on `585a10f`);
    - a long proof overflowed a stack buffer, and short step-3 fields were over-read;
    - the overlay's thread could `std::terminate`, a re-shown overlay could sit under the topmost fullscreen scene, and a receiver off the interactive desktop now says nobody can see the PIN (the likely cause of "never appears").
  - Checked without an Apple device by `tools/pin_protocol_test.py` (a real SRP client: the right PIN is accepted, wrong and malformed requests get 470, and the receiver survives each) and `--pin-overlay-test`. vkrender's own overlay copy (WHIP, Miracast) got the same overlay fixes.
  - Live check 2026-12-07 with a Mac (macOS test host) mirroring to `vkr_airplay` on the RTX 5090 test host, `VKR_PIN=4321`, the scene fullscreen. The Mac asked for the PIN; a wrong code was refused ("client proof not validated") and the receiver stayed up; the right code paired and the Mac's 1920x1080 screen reached the scene. **Found:** the PIN overlay was never seen while the fullscreen scene was up (two receiver starts). The overlay window was visible and topmost and DWM composed it, but the driver presented the renderer's fullscreen swapchain directly, so nothing on top reached the display. Fixed in vkrender (`fix/fullscreen-composited`): Windows window swapchains are created with `VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT`. Rerun with the Mac: the PIN shows over the fullscreen scene, pairing and mirroring work, and the scene still runs at 120 fps on the 120 Hz display.
- [ ] Linux AirPlay: if the M17 path works, qualify it; if not, build a FrameLink producer for it. Where it lives (vkrender-airplay keeps GPLv3 code out of vkrender) is Jon's decision.
- [ ] Live cast from a real sender for each receiver on each platform: AirPlay (Apple device), WHIP (the Flutter sender), Miracast (a Miracast source), RTSP (a local server and a camera).
- [ ] vkrender-airplay CPU decode path rerun (not run at the 1.0.0 pin).
- [ ] vkrender-airplay receiver identity: the device id (and so the pairing key) is derived partly from `GetTickCount`, so it changes on every start and paired senders must enter the PIN again; the code comment calls it stable. Keep or make it stable: Jon's decision (found 2026-12-07).
- [ ] vkrender-airplay mirror start: the first 5–10 s of each Mac mirror session dropped frames (ring full, 300 ms gaps) before settling at 30–37 fps (found 2026-12-07).
- [x] Android receivers take owner-tracked Surfaces (`acquireInputSurfaceWithOwner`), so a killed receiver no longer leaves a frozen tile (found in R1). Done 2026-12-06; tablet results in [ANDROID_SURFACE_LIFECYCLE.md](../ANDROID_SURFACE_LIFECYCLE.md#bundled-receivers-2026-12-06).
- [ ] Linux AirPlay with a real mirror: check whether waylandsink displays correctly without `wp_viewporter`.
- [ ] **Hardware needed:** an Apple device (iPad/iPhone/Mac) and a Miracast source.

## R4 — Renderer quality and cleanup

- [ ] Scene preview reads must not stall the render loop (with a preview every 150 ms, 290–299 of 300 frames were acquired; found in PR #25). Fixed in code 2026-12-07: the copy is recorded in the frame's own command buffer and collected after its fence, through cached host memory (reading uncached memory was the real cost: about 33 ms per 1080p preview). On the RTX 5090 test host, with a preview every 150 ms, the longest frame went from 34–45 ms to 1.2–1.9 ms and the frame rate matched the no-preview runs. Still open: the original Linux A/V captures with previews (needs the Linux host's GPU back).
- [x] Retire `vkdecoder` (2026-12-06): removed the executable, the legacy pipe client in `renderer/main.cpp` (`vkrenderer` without `--serve`/`--wayland` now exits with a message), the pipe IPC (`common/ipc*`, `vkr_ipc_test`), the decoder sources only it used, and the unbuilt ones (`d3d11va`, `mediacodec`, `vaapi`, `surface_decoder`). `protocol.h` keeps only the descriptor types the importers use. Linux no longer needs libva. Kept `gst_surface_decoder` (the Android decoder APK). README, LINUX.md and RTSP.md updated.
- [ ] Then close issues #1, #2, #3, #4 and #8 as obsolete (R0). #6 stays open: its remaining part (release fences via `AImage_deleteAsync`) is in the renderer's `AImageReader` path (`renderer/android_main.cpp`), not in the decoder.
- [ ] Android A/V test producer that keeps real time at 1080p and BGRA 720p60 (test tooling).

## R5 — Qualification (FrameLink's gates)

Per supported configuration and platform:
- [ ] 1800 s runs at 1080p60 and 4K30 where the platform supports them, end to end (receiver or FrameLink input → compositor → scene output / display / virtual camera): against the frame period with **zero misses**, **memory growth ≤ 64 kB/min**, **flat handles and threads**.
- [ ] A/V session in slot zero: complete video and PCM, the exact A/V offset.
- [ ] Faults and lifecycle: producer dying mid-frame (the decision 3 path), renderer restart, receivers reconnecting, display and power changes.
- [ ] Every failure recorded; limits go to Jon as decisions, as in FrameLink M6.

## R6 — Release (source only)

- [ ] Compatibility statement: FrameLink `v1.0.0`, `FL_VERSION` 6; vkrender-airplay and framecam revisions.
- [ ] Install and build docs per platform; clean-checkout build and test run on each platform.
- [ ] Licensing: vkrender-airplay and the Android airplay APK carry GPLv3 (vendored UxPlay); the release notes say so.
- [ ] Release notes with the capability matrix and known limits; tag `v1.0.0` and GitHub release, with Jon's approval.

## Order and dependencies

R1 follows R0. R2, R3 and R4 then run in parallel; R3's live casts and R2's
multi-display check are blocked on the hardware above. R5 follows R2–R4; R6
follows R5.

## Out of scope for 1.0 unless added

FrameLink 1.1 (for example, letting `flFrameConfirmed` accept a frame already
released for bookkeeping); cloud calling via LiveKit (M26); HDR; Vulkan Video
decode; hybrid GPU and Intel/AMD NV12 validation (these were `vkdecoder` issues
#4 and #2).
