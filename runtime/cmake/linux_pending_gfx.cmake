# SPDX-License-Identifier: GPL-3.0-or-later
# Graphics-shell sources that do not compile on Linux yet: the Linux build leaves them out of nxrt_gfx (cmake/gfx.cmake). Paths relative to
# runtime/, sorted. The NVN slice removes the files it ports; check them with scripts/linux_check.sh --gfx <files>. The Windows build ignores
# this file.
set(NXRT_LINUX_GFX_PENDING
    src/gfx/nvn/nvn_cmdq.cpp
    src/gfx/nvn/nvn_gpl.cpp
    src/gfx/nvn/nvn_gpu.cpp
    src/gfx/nvn/nvn_gpu_pool.cpp
    src/gfx/nvn/nvn_gpu_texture.cpp
    src/gfx/nvn/nvn_pipeline.cpp
    src/gfx/nvn/nvn_replay.cpp
    src/gfx/nvn/nvn_shaders.cpp
    src/gfx/nvn/nvn_tex_edit.cpp
    src/gfx/nvn/nvn_texprep.cpp
)
