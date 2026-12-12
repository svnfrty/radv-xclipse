# RADV for the Samsung Xclipse 960

A fork of [JimVulkan/radv-xclipse](https://github.com/JimVulkan/radv-xclipse), the port of Mesa's
RADV Vulkan driver to Samsung Xclipse GPUs, with fixes for the **Xclipse 960** (Galaxy S26 series).
It follows upstream's releases, with the fixes on top (see below). For building, the other packages,
the runtime switches and everything else about the driver, see the
[upstream README](https://github.com/JimVulkan/radv-xclipse#readme).

> [!IMPORTANT]
> This version targets the Xclipse 960 only and is tested only on a Galaxy S26 (SM-S942B).
> It may run on the other Xclipse GPUs, but nothing here is tested on them: on those, use
> [upstream's releases](https://github.com/JimVulkan/radv-xclipse/releases).

Packages are on the [Releases](https://github.com/svnfrty/radv-xclipse/releases) page: import the
zip in an emulator that loads custom Vulkan drivers.

> [!NOTE]
> This is the **`debug`** branch: the development branch, with the same fixes as
> [`main`](https://github.com/svnfrty/radv-xclipse/tree/main) plus the test tools and the debugging
> instrumentation (see [What this branch adds](#what-this-branch-adds)). New fixes land here first
> and move to `main` once tested. To play, use `main` or a release.

## Changes over upstream

Based on upstream v1.9.5 (Mesa 27.0.0-devel):

| Change | Effect |
|---|---|
| Double-precision subgroup reductions and scans go through software fp64 | `subgroupAdd`, `subgroupMin` and the other reductions and scans on doubles reached the hardware f64 instructions, which hang the 960 |
| Emulated task draws rotate through the task ring | back-to-back task-shader draws take 5-7 µs each instead of 32 µs: the GPU waits only when the ring wraps around, not between every draw |
| Task draws wait for the ring again | upstream's flush skipping dropped the wait between the parts of one large task draw, so a part could overwrite data the previous one was still reading (flaky CTS `mesh_shader` failures with task shaders) |
| Software fp64: converting a double to a double is a copy | a double that went through a float round trip came back as garbage (only its low half was read) |
| Faster 3D LUT filtering | colour grading through a float lookup table (Bloodborne) costs a third of what it did: 8 texture fetches per pixel instead of 9, and no integer division |
| Barriers after compute writes skip the L2 cache flush | a compute-to-compute barrier takes about 10 µs instead of 19, like Samsung's driver: bloom and other compute chains run about 11% faster |
| Colour and depth caches are tracked apart | a render pass without a depth target no longer leaves every later barrier paying a full GPU drain: chains of small render-to-texture passes (emulators) run 18% faster, a deferred frame 9% |
| Scratch memory per wave is rounded up to 1 KiB | shaders that spill to scratch memory (large local arrays, heavy register pressure) could overwrite each other's spills: the compiler counts scratch in 256-byte units, the GPU reads the size in 1 KiB units. From [vscunha's PR #38 upstream](https://github.com/JimVulkan/radv-xclipse/pull/38) for the 940, here in a leaner form for the 960 |
| No colour compression (DCC) in Peanuts | Peanuts native (Switch) places every render target at its address in the emulated console memory, so targets of other sizes and formats overlap, and a block compressed through one decoded as garbage through another: flickering black and coloured blocks along terrain edges in Breath of the Wild. Other apps keep DCC |

Switches to rule a change out when something renders wrong (environment variable, or `setprop` on
Android):

- `RADV_XCLIPSE_FILTER3D=0` (`debug.radv_xclipse_filter3d 0`) turns the LUT filtering off;
- `RADV_XCLIPSE_BARRIER_L2=0` (`debug.radv_xclipse_barrier_l2 0`) restores the L2 flushes;
- `RADV_XCLIPSE_RBCLEAN=0` (`debug.radv_xclipse_rbclean 0`) restores every colour and depth cache
  flush;
- `RADV_XCLIPSE_SCRATCH` (`debug.radv_xclipse_scratch`) picks the scratch fix: `0` off, `1` PR #38's
  stride (right whichever unit the GPU reads, four times the scratch memory), `2` rounding to 1 KiB
  (the default on the 960; the 940 defaults to `1`);
- `RADV_XCLIPSE_DCC=1` (`debug.radv_xclipse_dcc 1`) keeps DCC in Peanuts.

Earlier fixes from this fork, now part of upstream: the S26's gralloc buffers (the driver failed to
start on the S26 without it), the checkerboard lighting (`ALTERNATE_RBS_PER_TILE` off), and the
colour banding of 3D lookup tables in nearest-only float formats (Bloodborne's colour grading).

## Testing

Every change is tested on the Galaxy S26 before it is published: the Khronos Vulkan CTS suites it
touches, compared with the previous build (the whole `mesh_shader` suite for the task changes; for
the barrier and cache changes about 190,000 cases of synchronization, memory model, render passes,
dynamic rendering, clears, blits, resolves and depth), this fork's regression tests and game-like
benchmarks against upstream's release and Samsung's driver, with the tools on this branch.

Known problems on the 960:

- Ray tracing is exposed but hangs the GPU and can crash the phone, so turn ray tracing settings
  off in games.
- Some multisampled render passes resolve wrongly: about 400 CTS cases in
  `renderpasses.*.suballocation.multisample*` fail, as they do with upstream's code.

## What this branch adds

Nothing here changes what the driver does unless you turn it on.

- **Test tools** in [`tools/`](tools/README.md), all run from a Linux PC against the phone over
  `adb`, without root:
  - `xtest`: this fork's regression tests (scissor tiles, 3D LUT filtering, DCC readback, BC
    decoding, subgroups, mesh and task shaders, fp64, AHardwareBuffer import);
  - `gamebench`: game-like scenarios (draw calls, deferred lighting with bloom and a LUT tonemap,
    render-to-texture chains, MSAA) timed in GPU cycles, compared across driver builds, environment
    settings and Samsung's driver;
  - `cts`: builds and runs Khronos Vulkan CTS suites on the phone and compares runs;
  - `perf`: per-frame flamegraphs from Perfetto traces.
- **Profiling build:** `PERFETTO=1 ./build.sh` adds the Perfetto SDK and trace scopes to the driver,
  and a layer that traces every Vulkan call (`setprop debug.radv_xclipse_ptrace 1`).
- **Debugging switches** (environment variable `RADV_XCLIPSE_*`, or `setprop debug.radv_xclipse_*`
  on Android; the logs go to logcat):
  - `log 1`: also logs each colour target's DCC decision (tag `RADV_DCC`) and where it is bound
    in memory (`RADV_BIND`), to find render targets that overlap;
  - `fmtlog`: logs each colour target setup, 3D and wide image view and sampler filter, with the
    fragment shader hash;
  - `rb`, `rbva`, `rbchain`: read attachments and bound buffers back after chosen draws, into the
    app's cache folder;
  - `shlog`, `skip`, `skiprange`, `trace`, `watch`, `fullsync`, `nodbt`, `nozlight`, `sc`: log,
    skip or isolate draws (`fullsync` waits for the GPU and flushes every cache after each draw);
  - `swmode`, `gb`, `novcc`, `nomad16`: surface swizzle modes, guard band, VCC and 16-bit multiply
    experiments (`swmode` 4 and 5 break depth-stencil and stop games);
  - `dump`: hex dump of chosen shaders; `no_markers`: no debug markers in command buffers.

The commits that only add tools or instrumentation start with `Tools:`, `gamebench:` or `Debug:`.

## Disclaimer

This project was developed with heavy use of AI tools.

## License

The Xclipse changes are MIT licensed (`LICENSE`). Files from Mesa keep the license in their
headers, mostly MIT; `THIRD_PARTY_NOTICES.md` lists the files under other licenses and `LICENSES/`
has the full texts. The notices for everything compiled into the driver ship in the package as
`NOTICE.txt`.

This project is not affiliated with or endorsed by Samsung, AMD or the Mesa project. Samsung,
Exynos and Xclipse are trademarks of Samsung Electronics. AMD and Radeon are trademarks of Advanced
Micro Devices.
