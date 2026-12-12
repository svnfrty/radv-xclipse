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

## Changes over upstream

This branch is upstream v1.9.5 (Mesa 27.0.0-devel) as it is, for now. The fixes for the 960 are
being developed on the [`debug`](https://github.com/svnfrty/radv-xclipse/tree/debug) branch: software
fp64 for double-precision subgroup reductions (which hang the 960), faster task-shader draws and the
ring wait they lost in v1.9.5, faster 3D LUT filtering and cheaper barriers.

Earlier fixes from this fork, now part of upstream: the S26's gralloc buffers (the driver failed to
start on the S26 without it), the checkerboard lighting (`ALTERNATE_RBS_PER_TILE` off), and the
colour banding of 3D lookup tables in nearest-only float formats (Bloodborne's colour grading).

## Testing

Every change is tested on the Galaxy S26 before it is published: the Khronos Vulkan CTS suites it
touches (the whole `mesh_shader` suite for the task changes, compared with the previous release),
this fork's regression tests and game-like benchmarks against upstream's release and Samsung's
driver. The test tools and debugging instrumentation are on the
[`debug`](https://github.com/svnfrty/radv-xclipse/tree/debug) branch.

Known problem on the 960: ray tracing is exposed but hangs the GPU and can crash the phone, so turn
ray tracing settings off in games.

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
