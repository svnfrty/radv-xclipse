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
| `scratch` | 262,144 invocations at once each fill a dynamically indexed local array (66-129 words per lane, so it lives in scratch memory) and read it back after a spin: no wave may overwrite another's scratch. Without a scratch fix the 960 corrupts 69, 71 and 77 words (short only in 1 KiB units) and keeps 66 and 72 (short in 256-byte units), so it reads the size in 1 KiB units |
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

`bench_fp64red` only compiles a shader with double-precision subgroup reductions and scans; it
never dispatches it. Run it with `RADV_DEBUG=shaders,nocache` and check the ISA for `*_f64`
instructions: with software fp64 there must be none (a hardware f64 reduction hangs the 960).

## gamebench: game-like performance scenarios

`tools/gamebench/build.sh <ndk>`, then
`tools/gamebench/run.sh [-n rounds] [-t max_skin_C] [-c cpus] [-o label] driver... [-- gamebench args]`.

Each scenario records every frame from scratch with two frames in flight, as a game does, and
reports medians of CPU recording and submit time, GPU time per pass (timestamps), frame time
(wall clock per frame) and the mean GPU clock.

| scenario | what it does like a game |
|---|---|
| `draws` | 4,000 draws per frame the DXVK / shadPS4 way: per-object uniforms written by the CPU, a descriptor set bound with a dynamic offset on every draw, push constants, viewport and scissor set again with the same values, buffers rebound every 16 draws, a pipeline change every 50. Reports CPU µs per draw. |
| `markers` | `draws` with `vkCmdWriteBufferMarkerAMD` after every draw, as Bloodborne-Android does |
| `deferred` | a Bloodborne-like frame: 4-target G-buffer (RGBA8, RGB10A2, RGBA8, RG16F + D32), lighting as one fullscreen triangle per 128×128 scissor tile, auto exposure (shared-memory reduction + atomics), a 6-level compute bloom chain, tonemap through a 16³ RGBA32F 3D LUT sampled linear |
| `rtt` | 128 small render-to-texture passes per frame, each after a small buffer copy and its barrier, with layout transitions (emulators) |
| `upload` | streaming: a 4 MB buffer copy and four RGBA8 and four BC7 512×512 mip chains per frame (BC7 is decoded by the BCn emulation) |
| `msaa` | 1,500 draws into 4× MSAA colour + depth, resolved at the end of the pass |
| `compile` | graphics pipeline creation, a different shader binary every time (a random specialization constant defeats every shader cache) |

Drivers are a radv-xclipse zip or `.so`, or `vendor` for the phone's own driver. The vendor
driver is reached through the system Vulkan loader (`gamebench -L`); its libraries are only in
the sphal linker namespace, so it cannot be opened directly from `/data/local/tmp`. It has no BC
formats: compare against it with `-- -nobc`, which makes every driver use RGBA8 textures.

The drivers alternate in every round (A B C A B C …) and the script waits before each run
until the SKIN sensor is at or below 37 °C (`-t`), under the first throttling step at 38 °C:
the GPU clock still changes between runs (450 to 980 MHz), often by more than the difference
being measured, so `compare.py` adds a `*_mcyc` row for every GPU time: that run's time times its
mean clock, in millions of GPU cycles. Compare drivers on those rows; they stay within a few
percent where the times move by 30%. gamebench runs pinned to the core with the highest
`cpu_capacity` (`-c auto`: cpu9, the 3.8 GHz prime core of the S26), where a game's render thread
runs. Unpinned, RADV's CPU times jumped between about 3.2 and 5 ms from frame to frame, enough to
swing a median by 30%. `-c none` turns pinning off, `-c 6-8` picks other cores (converted to
the hex mask Android's toybox `taskset` wants). Logs and `all.csv` go to
`tools/gamebench/results/<date>[-label]/`; `compare.py all.csv` prints the medians per driver and
the change against the first one. gamebench arguments: `-r WxH` (default 1920x1080), `-f`
frames (60), `-w` warm-up frames (15), `-s` scale for draw and object counts, scenario names.

A driver argument `driver@VAR=value,VAR2=value` runs that driver with those environment
variables, as a driver of its own in the same rounds: a driver switch
(`zip@RADV_XCLIPSE_FILTER3D=0`, `zip@RADV_DEBUG=nodcc`) A/B tested in one run. gamebench reads
experiment toggles from the environment too, so they reach the vendor driver alike
(`vendor@GB_RTT_NOREAD=1`). Each removes one part of a scenario's work (its results are wrong,
its timings are not): the time it saves on each driver shows which part a gap comes from.

| toggle | removes |
|---|---|
| `GB_RTT_NOCOPY` | rtt: the buffer copy and its barrier before each pass |
| `GB_RTT_KEEP` | rtt: the `UNDEFINED` transition (the targets keep their contents) |
| `GB_RTT_LOAD` | rtt: the clear (load instead) |
| `GB_RTT_NOREAD` | rtt: the attachment-to-texture barrier at the end of each pass |
| `GB_RTT_NODRAW` | rtt: the 8 draws of each pass (pass overhead alone) |
| `GB_BLOOM_NOBARRIER` | deferred: the barriers between the bloom dispatches |
| `GB_POST_SKIP=bits` | deferred post: 1 the LUT sample, 2 the HDR read, 4 the bloom read |
| `GB_POST_HDR_NEAREST` | deferred post: the HDR target's filtering (sampled nearest: same texels) |

`HOST=1 tools/gamebench/build.sh` builds a PC binary; `./out/gamebench-host -L` runs it on the
desktop driver through the system loader.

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
