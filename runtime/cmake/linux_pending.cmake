# SPDX-License-Identifier: GPL-3.0-or-later
# Runtime sources that do not compile on Linux yet: the Linux build leaves them out of nxrt (CMakeLists.txt). Paths relative to runtime/,
# sorted. A porting slice removes the files it ports; check them with scripts/linux_check.sh <files>, and regenerate the whole list from
# the compiler with scripts/linux_check.sh --regen. The Windows build ignores this file.
set(NXRT_LINUX_PENDING
    src/kernel/busy_mutex.cpp
    src/kernel/cpu_limit.cpp
    src/kernel/handles.cpp
    src/kernel/host_place.cpp
    src/kernel/kernel_sync.cpp
    src/kernel/occupancy.cpp
    src/kernel/sched.cpp
    src/kernel/starvation_guard.cpp
    src/kernel/svc.cpp
    src/kernel/svc_info.cpp
    src/kernel/svc_memory.cpp
    src/kernel/svc_thread.cpp
    src/kernel/thread.cpp
    src/kernel/thread_diag.cpp
    src/kernel/time.cpp
    src/mem/memory.cpp
    src/mem/unmapped.cpp
    src/mem/write_watch.cpp
    src/os/sync.cpp
    src/services/album.cpp
    src/services/audio.cpp
    src/services/audio_devices.cpp
    src/services/audio_out.cpp
    src/services/audio_wav.cpp
    src/services/audio_xaudio2.cpp
    src/services/common.cpp
    src/services/fs_romfs.cpp
    src/services/fs_volume.cpp
    src/services/logfault.cpp
    src/services/misc.cpp
    src/services/mods_dll.cpp
    src/testtools/tt_core.cpp
    src/testtools/tt_game.cpp
    src/testtools/tt_runner.cpp
)
