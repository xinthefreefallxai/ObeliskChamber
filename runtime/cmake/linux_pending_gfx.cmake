# SPDX-License-Identifier: GPL-3.0-or-later
# Graphics-shell sources that do not compile on Linux yet: the Linux build leaves them out of nxrt_gfx (cmake/gfx.cmake). Paths relative to
# runtime/, sorted. The NVN slice removes the files it ports; check them with scripts/linux_check.sh --gfx <files>. The Windows build ignores
# this file.
set(NXRT_LINUX_GFX_PENDING
    src/gfx/nvn/nvn_replay.cpp
)
