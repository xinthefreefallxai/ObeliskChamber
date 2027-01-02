# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage Zig's Windows runtime for Windows packages used through Wine/Proton.

Wine cannot implement the cache locks used by zig c++ and zig rc. Build only
the toolchain's libraries, startup objects and our resources on the packager.
The user's own code is still compiled locally by Zig's Clang and LLD drivers.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def copy_runtime(zig, src, dest, work):
    # Zig's COFF archives name each member by its full build-machine path.
    # Repack those static archives with plain member names. Keep duplicate
    # basenames (q), in order. Windows import libraries can be copied as-is.
    if src.name not in ('libmingw32.lib', 'zigc.lib', 'c++abi.lib', 'c++.lib', 'unwind.lib', 'compiler_rt.lib'):
        shutil.copyfile(src, dest / src.name)
        return
    members = subprocess.check_output([zig, 'ar', 't', src], encoding='utf-8').splitlines()
    rsp = work / 'members.rsp'
    rsp.write_text('\n'.join('"' + Path(p).as_posix() + '"' for p in members), encoding='utf-8')
    subprocess.run([zig, 'ar', 'qcs', '--format=gnu', dest / src.name, '@' + str(rsp)], cwd=work, check=True)


def stage(build):
    zig = build / 'zig' / 'zig.exe'
    with tempfile.TemporaryDirectory(dir=build.parent, prefix='zig-runtime-') as tmp:
        work = Path(tmp)
        dest = work / 'proton'
        dest.mkdir()
        cache = work / 'global'
        env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(cache), ZIG_LOCAL_CACHE_DIR=str(work / 'local'))
        (work / 'probe.cpp').write_text('int main() { return 0; }\n', encoding='ascii')
        for flags in (['-o', 'probe.exe'], ['-shared', '-o', 'probe.dll']):
            subprocess.run([zig, 'c++', '-target', 'x86_64-windows-gnu', '-mcpu=x86_64+cx16',
                            '-O1', '-g0', '-s', '-fno-exceptions', '-fno-rtti', 'probe.cpp', *flags],
                           cwd=work, env=env, check=True)
        # Only the fresh global cache contains toolchain libraries. The probe
        # and its import library are outside it and never enter the package.
        for pattern in ('*.lib', 'crt2.obj', 'dllcrt2.obj'):
            for src in (cache / 'o').glob('*/' + pattern):
                copy_runtime(zig, src, dest, work)
        for name in ('crt2.obj', 'dllcrt2.obj', 'libmingw32.lib', 'compiler_rt.lib', 'c++.lib', 'kernel32.lib'):
            if not (dest / name).is_file():
                raise RuntimeError('Missing Zig runtime file: ' + name)
        subprocess.run([zig, 'rc', '/fo', dest / 'fefw.res', 'fefw.rc'],
                       cwd=build / 'sdk', env=env, check=True)
        shutil.copytree(dest, build / 'proton', dirs_exist_ok=True)


if __name__ == '__main__':
    stage(Path(sys.argv[1]).resolve())
