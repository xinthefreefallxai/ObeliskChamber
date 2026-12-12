# SPDX-License-Identifier: GPL-3.0-or-later
# Test sources of nxrt_tests that do not compile on Linux yet because they include a runtime header that is still Windows-only (another
# porting slice owns it). The Linux test build leaves them out of nxrt_tests (CMakeLists.txt). Paths relative to runtime/, sorted. Check the
# whole set with scripts/linux_check.sh --tests, which also prints a fresh list; the Windows build ignores this file.
#
# Empty now: every test source compiles on Linux (cases whose subject is Windows-only skip at run time). The game module's graphics files
# (games/ObeliskChamber/*menu.cpp, _res.cpp, _sysmenu.cpp) are never listed: they are only built with NXRT_BUILD_GFX=ON and are checked with
# scripts/linux_check.sh --gfx (or --tests next to a configured gfx build).
set(NXRT_LINUX_TESTS_PENDING
)
