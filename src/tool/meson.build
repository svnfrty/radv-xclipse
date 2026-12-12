# Copyright © 2021 Collabora, Ltd.
# Author: Antonio Caggiano <antonio.caggiano@collabora.com>
# SPDX-License-Identifier: MIT

# pps (the GPU counter producer daemon) is not shipped in this tree: it needs root on Android.
if with_perfetto and dep_libdrm.found() and import('fs').exists('pps/meson.build')
  subdir('pps')
endif

if with_tools.contains('dlclose-skip')
  subdir('dlclose-skip')
endif

if with_tools.contains('gamma')
  subdir('gamma')
endif
