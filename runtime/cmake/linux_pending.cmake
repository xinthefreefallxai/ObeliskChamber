# SPDX-License-Identifier: GPL-3.0-or-later
# Runtime sources that do not compile on Linux yet: the Linux build leaves them out of nxrt (CMakeLists.txt). Paths relative to runtime/,
# sorted. A porting slice removes the files it ports; check them with scripts/linux_check.sh <files>, and regenerate the whole list from
# the compiler with scripts/linux_check.sh --regen. The Windows build ignores this file.
set(NXRT_LINUX_PENDING
)
