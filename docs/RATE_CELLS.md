# Renderer rate cells (1080p60 and 4K30)

FrameLink qualifies its transport at 1920x1080@60 and 3840x2160@30. The cells
here measure the renderer at those targets end to end:

```
framelink_producer ─▶ vkrenderer (headless service) ─▶ scene outputs .rgba + .nv12 ─▶ vkr_portable_output_check
  WxH @ fps, BGRA/NV12      composites at WxH                CPU or GPU output path           times every arrival
```

| Script | Platform | Renderer mode |
|---|---|---|
| `test/windows_rate_cell.ps1` | Windows | `vkrenderer --serve --headless -1` |
| `test/linux_rate_cell.py` | Linux | `vkrenderer --wayland --headless -1` |

Each run takes a cell (`1080p60`, `4k30`), an input format (BGRA, NV12), an
output mode (`gpu` = `VKR_OUTPUT_MODE=gpu`, `cpu` = the portable readback
fallback), and a duration. Qualification is `-Seconds 1800` / `--seconds 1800`.
Shorter runs are smoke checks only. Every run writes `summary.json`, the raw
process logs and the memory samples to its output directory. A failure is kept
as recorded; it is never retried into a pass.

## Gates

They follow FrameLink's primary cells (`docs/m6/PRIMARY_RESULTS.md`,
`docs/m6/budgets.json` there). The measured window opens 10 s after the first
output frame.

- Output latency: no frame over the budget, 17 ms at 60 fps or 34 ms at 30 fps.
  Latency is consumer arrival minus the frame's PTS; the renderer stamps scene
  outputs with `steady_clock` at record. This is FrameLink's "arrival".
- Output cadence: no gap between consecutive output frames over twice the
  budget, and no output sequence gaps.
- Input: zero input gaps. The renderer logs, per 5 s window, the frames a
  producer submitted that it never adopted (`; input gaps N`). The
  producer-to-adoption hop maximum must stay within the budget.
- Validity: the producer must deliver at least 99% of the target rate (adopted
  plus lost frames). Otherwise the cell is INVALID (exit 2), neither pass nor
  fail: it never loaded the renderer at the target.
- Pixels, CPU output only: about one frame per second is copied out, and its
  RGBA and NV12 outputs must agree within the BT.709 limit (3). GPU-output
  cells time arrivals only. Mapping GPU-rendered images stalls acquisition, and
  NVIDIA Linux maps them in a non-linear layout; `gpu_output_pixels_*` covers
  their pixels. The copies themselves cost the checker a few output gaps at 4K.
- Memory, runs of 600 s or more only (FrameLink's `growth_min_seconds`): at most
  64 KB/min private-memory growth per process, as a least-squares slope after
  warm-up + 30 s.

The checker's duration mode (`VKR_CHECK_SECONDS`) gives each channel its own
acquire thread and verifies pixels on a third thread. GPU timing-only cells use
`FL_VULKAN_IMPORT` rings for RGBA. The NV12 ring stays CPU-mappable but is never
mapped, because NVIDIA Linux cannot write an imported NV12 ring. Without
`VKR_CHECK_SECONDS` the checker behaves as before.

## Running

Windows (after `cmake --preset ci && cmake --build --preset ci`; run each cell
in its own PowerShell process, under the validation mutex):

```powershell
powershell -File test\windows_rate_cell.ps1 -RendererBuild build -Cell 1080p60 -Format BGRA -OutputMode gpu -Seconds 1800
```

Linux:

```sh
python3 test/linux_rate_cell.py build/RelWithDebInfo --cell 4k30 --format bgra --output-mode gpu --seconds 1800
```

Run one cell at a time per host: a second GPU workload on the same machine
invalidates the timing.

## Results, 2026-11-27/28 (60 s smoke, not qualification)

vkrender branch `test/renderer-rate-cells` at `9ba6a42` (master `d4abe65` plus
the changes below), FrameLink `0d72a94b`.

Renderer change on this branch: on Linux and Android, GPU scene outputs are
published right after the queue submit with a SYNC_FD ready fence. Before,
they were published when the frame slot's fence was waited on, two frames
later. Latency went from about 33 ms on every frame to a maximum of
10.9 ms (1080p60) and 12.5 ms (4K30) on Linux. Windows already published at
submit (D3D11 shared fences).

### Windows (RTX 5090)

| Cell | Output latency max | Output gaps/stalls | Input | Verdict |
|---|---|---|---|---|
| 1080p60 BGRA gpu / cpu | 11.0 / 4.0 ms | 0 / 0 | 14 / 27 gaps at 60.1 fps | Fail: input drops |
| 1080p60 NV12 gpu / cpu | 7.1 / 7.2 ms | 0 / 0 | 29 / 18 gaps, hop max 21 ms | Fail: input drops, hop |
| 4K30 BGRA gpu / cpu | 13.0 / 15.9 ms | 0 / 9 gaps (checker copies) | producer 22.6 fps | INVALID |
| 4K30 NV12 gpu / cpu | 57.5 / 41.0 ms | stalls to 101 ms | 12 / 1 gaps, hop max 56 / 48 ms | Fail: output and input |

### Linux (RTX 3090)

| Cell | Result |
|---|---|
| 1080p60 BGRA gpu | Output latency max 10.9 ms (RGBA, `FL_VULKAN_IMPORT` ring), 0 misses. Input: 10 gaps in 25 s at 59.9 fps: fail |
| 4K30 BGRA gpu | Output latency max 12.5 ms (RGBA), 0 misses, 150/150 adopted. NV12 output: see finding 3 |
| NV12 input, any | Seconds per frame: finding 1 |
| CPU output, any | About 1.5 s per frame at 1080p: finding 4 |

### Findings (open)

1. **Linux NV12 FrameLink input is not imported natively.** Input slots
   import only single-plane BGRA DMA-BUFs. Other formats go through
   `uploadFrame`, which CPU-reads the producer's GPU buffer and converts it on
   the render thread (`renderer/wayland_compositor.cpp`,
   `if(now.format!=FL_FORMAT_BGRA8)`). Stack samples were 25/25 in
   `vkr::nv12ToBgra`; the cost is reading GPU memory over PCIe, not the SSE2
   math. Wayland NV12 clients already import natively.
2. **Input frames are dropped at 60 fps on both platforms.** Each tick the
   renderer adopts only the newest frame. The headless tick is nominally 16 ms,
   but its gaps reach 20-28 ms (Windows timer granularity; on Linux,
   `usleep(16000)` plus the frame's work). Two input frames then arrive within
   one tick and the older is never shown: 14-29 per minute on Windows, about
   24 per minute on Linux.
3. **NV12 GPU output on NVIDIA Linux needs a Vulkan-importable NV12 ring.**
   The renderer refuses an `FL_VULKAN_IMPORT` NV12 ring for writing ("writable
   native import unsupported"). With a CPU-mappable ring the renderer's writes
   go to system memory: fine at 1080p, about 12 Hz at 4K.
4. **The Linux CPU output fallback is far too slow at these sizes** (about
   1.5 s per frame at 1080p BGRA). Not diagnosed.
5. **Windows 4K30 NV12 stalls:** output gaps up to 101 ms and input hop up to
   56 ms. Not diagnosed.
6. **There is no producer that can load 4K30 BGRA.** FrameLink's sample
   producer writes its pattern on the CPU and reaches 22.3 fps at 4K BGRA on the
   Windows host. Those cells stay INVALID until a GPU producer exists.

Qualification (1800 s) has not started: no valid cell passes the smoke run yet.
