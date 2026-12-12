# Driver tools

Everything here runs from a Linux PC against a phone over `adb`. None of it needs root.

The Android build (`build.sh`, including `PERFETTO=1`) copies the zip it just made to the phone's
`Download/radv/` when a phone is connected (`android/push-to-phone.sh`; `PUSH=0` skips).

## perf: per-frame flamegraphs (Perfetto)

1. Build the profiling driver and select it in the game:
   `PERFETTO=1 ./build.sh <ndk>` → `dist/radv-xclipse-<ver>-<commit>-perfetto.zip`
   (shown as "RADV Xclipse (Mesa …, perfetto)").
2. `adb shell setprop debug.radv_xclipse_ptrace 1`, then start the game. The prop is read when
   the game creates its Vulkan device, so a game that was already running must be restarted.
3. Reach the scene and run `tools/perf/capture.sh -s 10`. This records 10 s into
   `tools/perf/traces/`.
4. `tools/perf/frameflame.py tools/perf/traces/<file>.pftrace` writes `<file>.html`. The page shows:
   - a frame-time chart: click a frame, or drag across several to average them;
   - the flamegraph for that selection: game threads → Vulkan calls → driver internals, with each
     slice's own time split into `[on CPU]` and `[off CPU]` (waiting on the GPU, locks or the
     kernel), and game code outside the driver shown as `[app: on CPU]`;
   - the top self-time entries.

   `frameflame.py` needs Perfetto's `trace_processor_shell`. Pass it with `--tp` or
   `$TRACE_PROCESSOR`, put it in PATH, or place it at `~/.local/opt/perfetto/trace_processor_shell`.
   Without it, you can still open the trace at <https://ui.perfetto.dev>. Select a time range on a
   thread track and the UI shows a slice flamegraph; the trace is processed locally in the browser.

What the trace contains:
- one slice per Vulkan call: the `ptrace` dispatch layer, generated from `vk.xml` by
  `src/amd/vulkan/layers/radv_ptrace_layer_gen.py`;
- driver internals: pipeline compile stages, cache lookups, the `CS_SUBMIT` ioctl, BC decode
  recording and fence waits;
- from Android itself: scheduler activity, CPU and GPU frequency, and SurfaceFlinger's frame
  timeline.

Frame boundaries come from `Frame: present` / `vkQueuePresentKHR`. Apps that present an
AHardwareBuffer themselves (Bloodborne-Android) don't call either, so their frames come from the
SurfaceFlinger frame timeline instead. If that is empty too, pass `--marker <slice name>` (a call
the game makes once per frame) or `--every-ms 16.67`.

The layer costs nothing unless the prop is set. With the prop set but no trace recording, each
Vulkan call pays one extra indirect call and a branch.

## xtest: regression tests for this port

`tools/xtest/build.sh <ndk>`, then `tools/xtest/run.sh [driver.zip] [-v] [test…]`.

xtest loads the driver `.so` directly (no Vulkan loader), so any build can be tested without
installing it. The default driver is the newest plain zip in `dist/`. Images from failing tests
are pulled into `tools/xtest/results/`.

| test | checks |
|---|---|
| `scissor_tiles` | a fullscreen draw per 128×128 / 32×32 tile, scissored to the tile, writes only that tile (24d4052, `ALTERNATE_RBS_PER_TILE`) |
| `filter_linear` | linear filtering of 32-bit float, 16-bit UNORM and 16-bit float textures, 2D and 3D: a format must either not advertise `FILTER_LINEAR` or actually filter (c6876df, the 3D LUT lowering) |
| `bc_decode` | BC1 / BC4 / BC7 (mode 6) blocks decoded by the GPU path vs a CPU decoder (BC7 is re-encoded to BC3 by default, so only gross errors fail) |
| `subgroup64` | subgroup shuffles across the two wave64 halves, `subgroupAdd`, ballot |
| `mesh_shader` | a `VK_EXT_mesh_shader` quad covers the target (cc87fdf) |
| `task_ssbo` | a task shader writes a storage buffer itself, with payload and shared memory up to the advertised limits (the emulated task draw used to skip its descriptor sets) |
| `ahb_import` | an AHardwareBuffer imported as a colour target, read back through `AHardwareBuffer_lock` (f90d63e) |

Benchmarks run only when named. `bench_marker` times `VK_AMD_buffer_marker` after every draw
(CPU recording and GPU timestamps; `XTEST_BENCH_SIZE=<edge>` sets the draw size). The GPU clock
jumps between levels from run to run, so the modes are interleaved after a warm-up: compare
modes within one run, never across runs. `bench_task` times back-to-back emulated task draws
(1, 200 and 2,000 per command buffer) and checks every task workgroup ran.

`HOST=1 tools/xtest/build.sh` builds a PC binary. Running it against the desktop drivers
(`./out/xtest-host -d libvulkan_intel.so` or `-d libGLX_nvidia.so.0`) checks the tests
themselves: all pass on Intel Arc and NVIDIA.

## cts: Khronos Vulkan CTS (dEQP-VK)

1. `tools/cts/build-cts.sh <ndk>` builds dEQP-VK as a native Android executable from
   `~/Projects/ext/VK-GL-CTS` (tag `vulkan-cts-1.4.7.1`, after `external/fetch_sources.py`). It
   also builds `libvkshim.so`, which gives dEQP the `vkGetInstanceProcAddr` it looks for and
   forwards to the driver's ICD entry point. This step needs `cmake`.
2. `tools/cts/run-cts.py <suite> [--driver zip] [--baseline old.csv]`.

Suites live in `tools/cts/suites.txt`. Each is a set of globs over the CTS mustpass list:

| suite | cases |
|---|---|
| `smoke` | 638 |
| `xclipse` (the areas this port has had bugs in) | 1,060 |
| `textures` | ~235k |
| `mesh` | ~28k |
| `subgroups` | ~49k |
| `sync` | ~146k |
| `full` | ~3.1M |

Always excluded: ray tracing (hangs the 960), video, 64-bit float shaders (`subgroupadd_dvec2`
hung the phone; also the mesh `in_out.all_but_16_bits` / `all_types` groups, which mix in f64) and BC4/BC5/BC7 (lossy on purpose for speed; xtest `bc_decode` guards them).
`--no-exclude` runs them anyway. Progress is a bar on a terminal, a line every
`CTS_PROGRESS_SECS` (default 5) otherwise, and always in `tools/cts/results/progress.txt`. Cases run in batches.
A crash or a hang (`--timeout`, default 60 s) is recorded and the run resumes after that case.
Results go to `tools/cts/results/<date>-<suite>.csv`. With `--baseline`, the run also lists what
regressed and what got fixed.
