# SPDX-License-Identifier: GPL-3.0-or-later
"""First-run game build of the release package: turns the player's own dump into ObeliskChamber.exe on their PC.

    python -I tools/build/fefw_build.py --exefs <dump>/updates/<v>/exefs --game <install folder> [--jobs N] [--keep] [--cpu V]
    python -I tools/build/fefw_build.py --check --game <install folder> [--cpu V]

--cpu picks the build for the processor (CPU_VARIANTS): fma (FMA3 + AVX, the default and faster one) or compat (no FMA3: Sandy
Bridge, Ivy Bridge, Xeon E5 v1/v2, AMD Bulldozer, ...; issue 33). auto (the default; the launcher passes the one it detected) asks the
bundled Zig what this processor has. The variant is part of the build stamp, so an ObeliskChamber.exe built for the other one is rebuilt.

The package ships no game code. This script
  1. verifies the dump's ExeFS against dump_hashes.json (the supported builds: sha256 of every module + main's build ID; a patch
     dump of an update, main and main.npdm only, takes the other modules from a dump of its base build: --base-exefs) and writes
     <game>/exefs: the same NSOs with main uncompressed (the console's main is ZBIC-compressed; tools/build/nso_unpack.py),
  2. lifts the six NSOs with the bundled lifter (recomp/nxrecomp) into <game>/build/lift,
  3. compiles the generated C++ with the bundled Zig (zig c++, mingw target) into <game>/build/objcache, in parallel; an object
     an earlier build made from the same inputs is reused (fefw-recomp #208, metrist38),
  4. links ObeliskChamber.exe = sdk/fefw_stub.cpp + the lifted objects + sdk/fefw_rt.lib (the runtime, fefw_rt.dll in the package),
  5. deletes the generated sources and other build files, keeping the lifted code's objects and Zig's own libraries (all of build/
     with --keep), and records the result in <game>/build/done.json.
With build_options.json "mod_swap" the exe is built without the installed mods, and their changes to main's code become a small DLL the
game loads at its start (the "mod swap" section below): then only a mod that can't be handled so changes ObeliskChamber.exe.
A build for another version of main than the finished one moves the finished files to build/versions/<build ID>/ once it is
linked, and a later build of that version with the same tools puts them back instead of building again (shelve_other, unshelve).

The build stamp (state.json, done.json) is the dump (main build ID, module hashes) plus tool_stamp(): everything in this
package that goes into ObeliskChamber.exe (lifter sources, main.sites, compile flags and processor variant, the SDK files with fefw_rt.lib). A release that
changes any of them makes an older stamp stale: Set up then lifts and links again (the old ObeliskChamber.exe stays until the new
one is linked over it) and compiles the units whose inputs changed (object_key: the unit's source, the headers, the flags, Zig's
version). A module (main, sdk, ...) whose lifter inputs and compile inputs are those of the last finished build is neither lifted
nor compiled again (lift_keys, kept_objects): a mod that only touches main leaves the other five as they are, and a release that
changes the runtime alone only links. FEFW_BUILD_ALWAYS_LIFT=1 in the environment, or no done.json (the launcher's Rebuild moves
it aside), lifts everything anyway.
Deleting <game>/build/objcache makes the next build compile everything. --check compares <game>/build/done.json with this package's tools and with
ObeliskChamber.exe itself (its hash; no dump check) and prints one JSON line {"current": bool, "reason": text}; exit 0 current, 3 not.

Resumable: a module's lift counts once its marker file is written, an object once it is renamed into place (its name carries
its own hash, so one damaged since is compiled again), so a stopped build continues where it stopped. A file named <game>/build/cancel stops it (the launcher's Pause).
Output for the launcher, one per line on stdout:  @progress <phase> <done> <total> <text>  /  @error <text>
Exit codes: 0 done, 1 error, 2 cancelled.
"""
import argparse
import bisect
import hashlib
import json
import ctypes
import os
import re
from functools import lru_cache
import shutil
import stat
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, FIRST_COMPLETED, wait
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.join(HERE, 'recomp')
SDK = os.path.join(HERE, 'sdk')
WINDOWS = os.name == 'nt'
# What the package builds: ObeliskChamber.exe for Windows (sdk/fefw_rt.lib; from a Linux host too, which starts it through Wine/Proton), or
# the ELF ObeliskChamber for Linux (sdk/libfefw_rt.a, glibc 2.31 floor, one non-PIE executable). The package decides; FEFW_TARGET=linux|windows
# overrides it (development).
LINUX_TARGET = {'linux': True, 'windows': False}.get(os.environ.get('FEFW_TARGET', ''),
                                                       os.path.isfile(os.path.join(SDK, 'libfefw_rt.a')) and not os.path.isfile(os.path.join(SDK, 'fefw_rt.lib')))
ZIG_TARGET = 'x86_64-linux-gnu.2.31' if LINUX_TARGET else 'x86_64-windows-gnu'
EXE = 'ObeliskChamber' if LINUX_TARGET else 'ObeliskChamber.exe'    # the file name of the game's executable
# FEFW_ZIG: a zig other than the bundled one (development on a machine with a system Zig)
ZIG = os.environ.get('FEFW_ZIG') or os.path.join(HERE, 'zig', 'zig.exe' if WINDOWS else 'zig')
# Detect the Windows process under Wine itself. A native Linux launcher can
# also target Windows, and RecompLauncher can run on native Windows.
WINE = WINDOWS and not LINUX_TARGET and hasattr(ctypes.windll.ntdll, 'wine_get_version')
PROTON = Path(HERE) / 'proton'
PROTON_FORMAT = 1  # bump for changes to the Clang/LLD flags below
FORMAT = 3          # bump when the build layout or the stamp changes: older builds (partial or done) are then started over
# the lifter as game-build/scripts/make-release.ps1 ships it: paths under RECOMP, the same in the zip (tools/build/recomp/...)
# and in the repo (recomp/...)
# builds/: each supported build's hook sites and hot lists (recomp/games/fefw/config.py BUILDS)
LIFTER = ['nxrecomp', 'include/nxrecomp', 'games/fefw/CMakeLists.txt', 'games/fefw/config.py', 'games/fefw/builds']


FIRST_BUILD = 'DB93B0125F4850601D61C3EDDE012F8EB2ECFE77'   # update 131072: its build keeps the folders it always had (build_paths)
RENDERER_RECORD_VERSION = 2  # bump when the builder changes how records are generated or linked
HOOK_CHECK = Path(HERE) / 'check_renderer_hooks.py'
if not HOOK_CHECK.is_file():   # source checkout
    HOOK_CHECK = Path(HERE).parent / 'scripts' / HOOK_CHECK.name


@lru_cache(maxsize=1)
def renderer_checker():
    # The packaged Python runs isolated. Load the checker shipped alongside this script.
    import importlib.util
    spec = importlib.util.spec_from_file_location('check_renderer_hooks', HOOK_CHECK)
    checker = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(checker)
    return checker


def checks_renderer():
    return MAIN_BUILD in renderer_checker().BUILDS


def renderer_unit(main, sites, folder):
    """Verify the same shards compile_all will use, including when a paused lift is resumed."""
    checker = renderer_checker()
    calls, why = checker.verify(Path(main), MAIN_BUILD, sites, folder, TUNE['main_shards'])
    record = checker.release_record(MAIN_BUILD, calls, why)
    # The SDK header is outside the lifter's include tree. Bind its layout to this object's cache key.
    header = sha256(os.path.join(SDK, 'fefw_rt_api.h'))
    (folder / 'renderer_hooks.cpp').write_text('// ' + header + '\n' + record, encoding='utf-8')
    progress('lift', 1, 1, '3D renderer hooks: %s' % (why or 'seven verified'))
    return why or 'verified'


def hash_builds():
    """The supported dumps in dump_hashes.json, oldest first: [{version, main_build_id (20 bytes, lower-case hex), sha256 {file: hash},
    main_plain_sha256, base}]. `base` names the build whose files a dump of this one may take: a patch dump (the update's exefs with
    main and main.npdm only) takes the other modules from a dump of the base build, and they must hash to that build's values. A
    dump_hashes.json of one build (releases up to 0.4) is read as a list of one. [] when the file cannot be read."""
    try:
        with open(os.path.join(HERE, 'dump_hashes.json'), encoding='utf-8') as f:
            d = json.load(f)
    except (OSError, ValueError):
        return []
    return d.get('builds') or ([d] if 'main_build_id' in d else [])


def hash_build(bid):
    """The dump_hashes.json entry of main's build ID `bid` (any case, 20 bytes or more), or None."""
    b = (bid or '')[:40].lower()
    return next((e for e in hash_builds() if e['main_build_id'][:40].lower() == b), None)


def select_build(bid):
    """Set up builds the game for main's build `bid`: the sites (recomp/games/fefw/builds/<id>/main.sites) and fefw_hle.cpp's
    addresses (fefw_hle_build.h) are that build's."""
    global MAIN_BUILD, SITES
    MAIN_BUILD = bid[:40].upper()
    SITES = 'games/fefw/builds/%s/main.sites' % MAIN_BUILD


def mods_dir(game, bid=None):
    """The mods folder of main's build `bid` (default: the selected one, select_build): the newest supported update's mods are in
    <game>/mods, an older update's in <game>/mods-<version> (mods-131072), so each version keeps its own. An unknown build counts as the
    newest. The launcher moves the folder of the layout before (mods held 131072's mods) once (launcher/src-tauri/src/layout.rs) and
    sets [fs] mods to the same folder. A `bid` that is not main's (an sdk or subsdk module's: collect_module_patches) means the selected
    main build: the mods are the version's, whatever module they patch."""
    b = (bid or '')[:40].upper()
    if not b or not hash_build(b):
        b = (MAIN_BUILD or '')[:40].upper()
    builds = hash_builds()
    e = hash_build(b)
    if not e or not builds or builds[-1]['main_build_id'][:40].upper() == b:
        return os.path.join(game, 'mods')
    return os.path.join(game, 'mods-' + e['version'].split()[-1].replace(' ', '_'))


def build_paths(game, bid):
    """Where a build of main `bid` keeps its compiled objects, and where the finished files of a build that is not the active one
    wait (Set up for another version moves them there, and back when that version is built again with the same tools):
    131072's objects stay in build/objcache, another version's go to build/objcache-<version>; build/versions/<id>/ holds a
    shelved ObeliskChamber.exe, exefs/, ObeliskChamber.sites and done.json."""
    b = bid[:40].upper()
    e = hash_build(b)
    tag = (e['version'].split()[-1] if e else b[:8]).replace(' ', '_')
    build = os.path.join(game, 'build')
    return (os.path.join(build, 'objcache' if b == FIRST_BUILD else 'objcache-' + tag), os.path.join(build, 'versions', b))


MAIN_BUILD = SITES = None
select_build((hash_builds() or [{'main_build_id': FIRST_BUILD}])[0]['main_build_id'])
# what the link takes from sdk/ besides the lifted objects and fefw_rt.lib (stamped on its own, as 'runtime')
SDK_FILES = ['fefw_stub.cpp', 'fefw_rt_api.h', 'fefw_fma.c', 'fefw.rc', 'fefw.manifest', 'fefw.ico', 'fefw_hle.cpp', 'fefw_hle_build.h',
             'zstd']
if LINUX_TARGET:
    SDK_FILES = ['fefw_stub.cpp', 'fefw_rt_api.h', 'fefw_fma.c', 'fefw_hle.cpp', 'fefw_hle_build.h', 'zstd', 'libfefw_rt.syslibs']
# fefw_hle.cpp: native routines the lifted code calls (GameConfig.inline_replace), with the addresses of main per build in
# fefw_hle_build.h; zstd/: zstd 1.5.7's decoder sources (lib/zstd.h, lib/common, lib/decompress; BSD), which fefw_hle.cpp uses. Both are
# compiled into fefw.exe at the link step.

# name, NSO file, guest base, NxModule.index, translation units (as recomp/games/fefw/CMakeLists.txt)
MODULES = [
    ('main', 'main', 0x7100000000, 0, 153),
    ('sdk', 'sdk', 0x7500000000, 1, 50),
    ('subsdk0', 'subsdk0', 0x7600000000, 2, 5),
    ('subsdk1', 'subsdk1', 0x7640000000, 3, 14),
    ('subsdk2', 'subsdk2', 0x7680000000, 4, 3),
    ('rtld', 'rtld', 0x7700000000, 5, 1),
]
EXEFS_FILES = ['main', 'sdk', 'subsdk0', 'subsdk1', 'subsdk2', 'rtld', 'main.npdm']
# The builds of the game code, one per kind of processor. What the lifted code needs: CMPXCHG16B (the guest's 128-bit exclusive
# pairs, ctx.h) and nothing else beyond x86-64; everything more is speed. fefw_rt.dll is baseline x86-64 (its AVX2 / FMA3 code: the
# BC7 encoder, the UCRT's math, picked by CPUID at run time), so the processor this needs is the game code's.
#   fma     FMA3 (with AVX, which it implies in LLVM): the guest's FMADD / FMLA family is one vfmadd. Intel Haswell (2013), AMD
#           Piledriver (2012) and newer.
#   compat  no FMA3: std::fma / fmaf are calls into sdk/fefw_fma.c (musl's, correctly rounded: the same bits as vfmadd; the fma
#           Zig links otherwise is not exact), so slower in float-heavy code. SSE4.2 and POPCNT keep rounding (FRINT*) and CNT
#           inline. Intel Nehalem (2008) and newer, AMD Bulldozer (2011) and newer: Sandy / Ivy Bridge, Xeon E5 v1 / v2 (issue 33).
# 'needs' is what fefw_rt.dll checks before the first game instruction (fefw_rt_api.h FEFW_CPU_*, the stub passes it on);
# launcher/src-tauri/src/cpu.rs picks the variant by the same rule (variant_for).
CPU_VARIANTS = {
    'fma': {'mcpu': 'x86_64+cx16+fma', 'needs': 'FEFW_CPU_NEEDS_FMA_BUILD', 'features': ('cx16', 'sse4_2', 'avx', 'fma'), 'link': []},
    'compat': {'mcpu': 'x86_64+cx16+sse4_2+popcnt', 'needs': 'FEFW_CPU_NEEDS_COMPAT_BUILD', 'features': ('cx16', 'sse4_2', 'popcnt'),
               'link': ['fefw_fma.c']},
}
# Builds for one processor family (native Linux; --cpu names one, 'auto' never picks one): the lifted code is compiled with -mcpu=<family>, so it may use whatever that family has beyond FMA3 (AVX2, BMI2, and AVX-512 on
# znver5). fefw_rt checks only the FMA build's features at start (FEFW_CPU_NEEDS_FMA_BUILD): running one on an older processor is the
# builder's mistake to avoid (build/done.json names the variant), the host does not stop it before an illegal instruction.
#   znver2  AMD Zen 2: Steam Deck (Van Gogh), Ryzen 3000 / 4000     znver3  Zen 3 and 3+: Ryzen 5000 / 6000 / 7035
#   znver4  Zen 4: Steam Machine, Ryzen 7000 (AVX-512)     znver5  Zen 5: Ryzen 9000 (AVX-512)
for _v in ('znver2', 'znver3', 'znver4', 'znver5'):
    CPU_VARIANTS[_v] = {'mcpu': _v, 'needs': 'FEFW_CPU_NEEDS_FMA_BUILD', 'features': ('cx16', 'sse4_2', 'avx', 'fma'), 'link': [], 'family': True}
# recomp/cmake/NxRecomp.cmake flags for the lifted code, in clang (not clang-cl) syntax, plus NX_INLINE_INDIRECT
# (recomp/games/fefw/CMakeLists.txt); -mcpu per variant. -ffp-contract=off: no multiply and add is fused that the guest kept apart.
# The bundled zig c++ turns -O1, -O2 and -O3 alike into clang -O2 (plus loop and SLP vectorisation; `zig c++ -###` shows it). -g0: no
# debug info (zig adds CodeView by default; nothing reads it, and the compile is faster without). -fomit-frame-pointer: one more host
# register for the lifted code (zig keeps RBP frames by default); host unwinding uses the .pdata tables, not frame pointers.
# NX_NOESCAPE_CTX + the capture-tracking limit (perf/codegen2): the context pointer is `noescape` at every call (recomp ctx.h NX_NOESC), and
# LLVM follows its thousands of uses instead of giving up after 100, so guest loads and stores no longer force the context registers
# in use to be reloaded (hot code: -20 % context loads, -17 % context stores, -4 % instructions; a cold unit: -11 % instructions).
CXXFLAGS_COMMON = ['-std=c++20', '-O1', '-g0', '-fomit-frame-pointer', '-w', '-fno-exceptions', '-fno-rtti', '-fno-strict-aliasing', '-ffp-contract=off', '-fno-math-errno',
                   '-fno-threadsafe-statics', '-DNX_INLINE_INDIRECT',
                   '-DNX_NOESCAPE_CTX', '-mllvm', '-capture-tracking-max-uses-to-explore=100000']


# ---- build tuning (<game>/build_options.json) -------------------------------------------------------------------------------
# Optional, for an ObeliskChamber.exe built for one PC. With no file (or an empty one) the build is the release's, stamp unchanged. Keys:
#   "cpu":         "native" (the processor Set up runs on, as the bundled Zig names it, e.g. raptorlake), an LLVM CPU name
#                  ("raptorlake", "alderlake", "znver4", "x86_64_v3", ...) or "" (the variant's -mcpu). cx16 and popcnt are always
#                  added. A ObeliskChamber.exe built this way may not start on an older processor: build it on the PC that plays.
#   "opt":         "O1" (the release's), "O2" or "O3": optimisation of the lifted code. Higher builds slower and takes more memory.
#   "main_shards": translation units of main (the release: 153). Fewer, larger units let more of main's code inline across
#                  functions, at more memory per compile. 40 to 400.
#   "job_gib":     memory assumed per compile job when the job count is capped by free memory (the release: 2). Raise it for
#                  "O2" / "O3" or fewer shards if compiles fail for memory (a failed unit is retried alone anyway).
#   "fast_fma":    true (the release's) or false. The compatible build only (no FMA3): true does the guest's fused multiply-adds as a
#                  multiply then an add (two roundings, inline), false calls the exactly rounded fma / fmaf of sdk/fefw_fma.c. Savage
#                  Wind measured the compatible build 130 -> 151 fps that way (big win #4). Results may differ in a float's last bit;
#                  false gives the FMA3 build's bits exactly.
#   "mod_swap":    false (the release's) or true. ObeliskChamber.exe is built without the mods, and what they change in the game's code
#                  goes into a small DLL (mod_swap/) that the game puts in place when it starts: installing, removing or switching mods then
#                  builds that DLL (seconds) instead of the game. See "mod swap" below. Mods it can't handle are built in as before.
# Every key that differs from the release's is part of the build stamp, so changing the file makes Set up build again.
TUNE_DEFAULTS = {'cpu': '', 'opt': 'O1', 'main_shards': MODULES[0][4], 'job_gib': 2, 'fast_fma': True, 'mod_swap': False}
TUNE = dict(TUNE_DEFAULTS)


def native_cpu():
    """The bundled Zig's name for this processor (`zig targets`: .native .cpu .name), or None."""
    try:
        out = subprocess.run([ZIG, 'targets'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL,
                             timeout=120, **NO_WINDOW).stdout.decode('utf-8', 'replace')
    except (OSError, subprocess.SubprocessError):
        return None
    i = out.find('.native')
    j = out.find('.cpu', i) if i >= 0 else -1
    m = re.search(r'\.name\s*=\s*"([A-Za-z0-9_]+)"', out[j:j + 400]) if j >= 0 else None
    return m.group(1) if m else None


def load_tune(game, quiet=False):
    """Read <game>/build_options.json into TUNE (missing or empty: the release's build). A bad value stops Set up with its name.
    quiet: no progress line (--check prints one JSON line only)."""
    TUNE.clear()
    TUNE.update(TUNE_DEFAULTS)
    path = os.path.join(game, 'build_options.json') if game else ''
    if not path or not os.path.isfile(path):
        return
    try:
        with open(path, encoding='utf-8-sig') as f:
            raw = f.read().strip()
        opts = json.loads(raw) if raw else {}
    except (OSError, ValueError) as e:
        raise Fail('build_options.json cannot be read: %s' % e)
    if not isinstance(opts, dict):
        raise Fail('build_options.json must hold one JSON object, e.g. {"cpu": "native", "opt": "O2"}')
    for k, v in opts.items():
        if k.startswith('_'):
            continue                                     # "_comment" keys
        if k not in TUNE_DEFAULTS:
            raise Fail('build_options.json: unknown key "%s" (cpu, opt, main_shards, job_gib, fast_fma, mod_swap)' % k)
        if k == 'cpu':
            if not isinstance(v, str) or not re.fullmatch(r'[A-Za-z0-9_]*', v):
                raise Fail('build_options.json: "cpu" is "native", a CPU name such as "raptorlake", or ""')
            if v == 'native':
                v = native_cpu()
                if not v:
                    raise Fail('build_options.json: "cpu": "native" but the bundled Zig did not name this processor; '
                               'give its name instead (e.g. "raptorlake")')
        elif k == 'opt':
            if v not in ('O1', 'O2', 'O3'):
                raise Fail('build_options.json: "opt" is "O1", "O2" or "O3"')
        elif k == 'main_shards':
            if not isinstance(v, int) or not 40 <= v <= 400:
                raise Fail('build_options.json: "main_shards" is a whole number from 40 to 400')
        elif k == 'job_gib':
            if not isinstance(v, (int, float)) or not 1 <= v <= 16:
                raise Fail('build_options.json: "job_gib" is a number from 1 to 16')
        elif k in ('fast_fma', 'mod_swap'):
            if not isinstance(v, bool):
                raise Fail('build_options.json: "%s" is true or false' % k)
            if k == 'mod_swap' and v and LINUX_TARGET:
                raise Fail('build_options.json: "mod_swap" is for Windows only; take the line out')
        TUNE[k] = v
    changed = {k: TUNE[k] for k in TUNE if TUNE[k] != TUNE_DEFAULTS[k]}
    if changed and not quiet:
        progress('verify', 0, 1, 'Build options: %s' % ', '.join('%s %s' % kv for kv in sorted(changed.items())))


def tune_stamp():
    """The build options that change ObeliskChamber.exe (job_gib does not), when any differs from the release's; else None."""
    st = {k: TUNE[k] for k in ('cpu', 'opt', 'main_shards', 'fast_fma', 'mod_swap') if TUNE[k] != TUNE_DEFAULTS[k]}
    return st or None


# Profile-guided builds (developer option, perf/codegen): --pgo-gen <profile runtime .a> builds an instrumented fefw.exe (IR PGO; its
# stub writes the counters to LLVM_PROFILE_FILE every 15 s, since the game ends with TerminateProcess); --pgo-use <.profdata> builds
# with that profile. The lifted sources must be the same in both builds (same package). --mcpu overrides the variant's -mcpu.
# Not used for release builds (a profile fits one build of the lifted code and the PC it was recorded on).
PGO = {'gen': None, 'use': None, 'mcpu': None}


def mcpu(variant):
    """-mcpu of the lifted code: --mcpu (developer), else build_options.json's processor (with cx16 and popcnt), else the variant's."""
    if PGO['mcpu']:
        return PGO['mcpu']
    return TUNE['cpu'] + '+cx16+popcnt' if TUNE['cpu'] else CPU_VARIANTS[variant]['mcpu']


def module_shards(name, shards):
    return TUNE['main_shards'] if name == 'main' else shards


def cxxflags(variant):
    """The compile flags of the lifted code for a CPU_VARIANTS key ('fma': the flags every release before 0.1.7 used), with
    build_options.json's processor and optimisation level when set."""
    common = ['-' + TUNE['opt'] if f == '-O1' else f for f in CXXFLAGS_COMMON]
    extra = []
    if PGO['gen']:
        extra += ['-fprofile-generate', '-mllvm', '-enable-name-compression=false']   # (the LLVM 22 llvm-profdata release has no zlib)
    if PGO['use']:
        extra += ['-fprofile-use=' + PGO['use'], '-Wno-profile-instr-out-of-date', '-Wno-profile-instr-unprofiled',
                  '-mllvm', '-enable-ext-tsp-block-placement']   # profile-driven block order (ext-TSP) for the instruction cache
    if variant == 'compat' and TUNE['fast_fma'] and not TUNE['cpu']:
        extra += ['-DNX_FAST_FMA']   # recomp fpexact.h / cxx.h / neon.h: fused multiply-adds as a multiply and an add (no FMA3 here)
    return ['-target', ZIG_TARGET, '-mcpu=' + mcpu(variant)] + common + extra


def compiler(lang, flags):
    """Under Wine use Zig's Clang directly, avoiding the Zig driver cache locks."""
    if not WINE:
        return [ZIG, lang] + flags
    lib = Path(ZIG).parent / 'lib'
    cmd = [ZIG, 'clang']
    if lang == 'c++':
        cmd += ['-isystem', str(lib / 'libcxx/include'), '-isystem', str(lib / 'libcxxabi/include'),
                '-D_LIBCPP_ABI_VERSION=1', '-D_LIBCPP_ABI_NAMESPACE=__1', '-D_LIBCPP_HAS_THREADS=1',
                '-D_LIBCPP_HAS_MONOTONIC_CLOCK', '-D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS',
                '-D_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS=0', '-D_LIBCPP_HAS_THREAD_API_WIN32=1',
                '-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE',
                '-D_LIBCPP_ASSERTION_SEMANTIC_DEFAULT=_LIBCPP_ASSERTION_SEMANTIC_IGNORE']
    cmd += ['-isystem', str(lib / 'include'), '-isystem', str(lib / 'libc/include/any-windows-any')]
    for flag in flags:
        if flag.startswith('-mcpu='):
            cpu, *features = flag[6:].split('+')
            cmd.append('-march=' + cpu.replace('x86_64', 'x86-64').replace('_v', '-v'))
            cmd.extend('-m' + f.replace('sse4_', 'sse4.') for f in features)
        else:
            cmd.append('-O2' if flag == '-O1' else flag)  # match zig c++'s release optimisation
    return cmd


def proton_link(out, objects, dll=False):
    """Use the same MinGW startup and libraries as zig c++ (prepare_proton.py)."""
    mode = ['-DLL'] if dll else ['-STACK:134217728', '-SUBSYSTEM:WINDOWS', str(PROTON / 'fefw.res')]
    return ([ZIG, 'lld-link', '-lldmingw', '-MACHINE:X64', '-BREPRO', '-OUT:' + out] + mode + objects +
            [os.path.join(SDK, 'fefw_rt.lib'), '-ALTERNATENAME:__image_base__=__ImageBase',
             str(PROTON / ('dllcrt2.obj' if dll else 'crt2.obj'))] + sorted(map(str, PROTON.glob('*.lib'))))


CREATE_NO_WINDOW = 0x08000000
# subprocess's creationflags exist on Windows only: elsewhere a non-zero value raises ValueError (fefw-recomp #172, metrist38)
NO_WINDOW = {'creationflags': CREATE_NO_WINDOW} if WINDOWS else {}
BELOW_NORMAL = 0x00004000
NORMAL = 0x00000020     # must be asked for: a process started without a class by a below-normal one is below normal too


def say(kind, *parts):
    print('@' + kind + ' ' + ' '.join(str(p) for p in parts), flush=True)


def progress(phase, done, total, text):
    say('progress', phase, done, total, text)


class Fail(Exception):
    pass


class Crashed(str):
    """A compile error from the compiler itself (compile_all), as opposed to a file that could not be written."""


class Cancelled(Exception):
    pass


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def tree_hash(root, rels):
    """One sha256 over the files under root/rel for each rel (a file or a folder, walked in sorted order): each file's path
    relative to root and its sha256. Python's bytecode caches are left out (the lifter's own runs write them); a missing
    path counts as missing, so the hash still compares."""
    h = hashlib.sha256()
    for rel in rels:
        top = os.path.join(root, *rel.split('/'))
        if os.path.isfile(top):
            files = [rel]
        elif os.path.isdir(top):
            files = []
            for d, dirs, names in os.walk(top):
                dirs[:] = [x for x in dirs if x != '__pycache__']
                files += [os.path.relpath(os.path.join(d, n), root).replace('\\', '/') for n in names if not n.endswith('.pyc')]
        else:
            h.update(('%s\0missing\0' % rel).encode())
            continue
        for f in sorted(files):
            h.update(('%s\0%s\0' % (f, sha256(os.path.join(root, *f.split('/'))))).encode())
    return h.hexdigest()


# The launcher's SHADER_TRANSLATOR_VERSION (launcher/src-tauri/src/setup.rs): keep the two equal.
SHADER_TRANSLATOR_VERSION = 6


def tool_stamp(variant, patch_stamp=None, sites_stamp=None):
    """The part of the build stamp this package decides: a release that changes any of it rebuilds ObeliskChamber.exe. The processor
    variant is in it as well, so an ObeliskChamber.exe built for the other one is rebuilt (the lift is kept: see main). The exefs patches of
    the installed mods (exefs_patch_stamp) and their hook sites (mod_sites_stamp) are in it only when there are any, so a build without
    them keeps its old stamp."""
    stamp = {'lifter': tree_hash(RECOMP, LIFTER), 'sites': tree_hash(RECOMP, [SITES]), 'sdk': tree_hash(SDK, SDK_FILES),
             'runtime': sha256(os.path.join(SDK, 'libfefw_rt.a' if LINUX_TARGET else 'fefw_rt.lib')), 'cxxflags': cxxflags(variant), 'cpu': variant,
             'modules': [list(m) for m in MODULES]}
    if checks_renderer():
        stamp['renderer'] = [sha256(HOOK_CHECK), RENDERER_RECORD_VERSION]
    if LINUX_TARGET:
        stamp['target'] = ZIG_TARGET     # (the Windows stamp stays as it was; cxxflags carries its target)
    if WINE:
        stamp['proton'] = [PROTON_FORMAT, tree_hash(HERE, ['proton'])]
    if patch_stamp:
        stamp['exefs_patches'] = patch_stamp
    if sites_stamp:
        stamp['mod_sites'] = sites_stamp
    if tune_stamp():
        stamp['tune'] = tune_stamp()
    return stamp


# FEFW_CPU_FORCE_MISSING names (as fefw_rt.dll and the launcher read them) -> Zig's feature names
FORCE_NAMES = {'fma': ('fma',), 'avx': ('avx', 'fma'), 'cx16': ('cx16',), 'sse42': ('sse4_2',), 'sse4.2': ('sse4_2',), 'popcnt': ('popcnt',)}


def host_features():
    """This processor's features as the bundled Zig detects them (`zig targets`: .native .cpu .features), or None when that
    cannot be read. Zig leaves AVX and FMA out when the operating system does not save the YMM registers, as the check in
    fefw_rt.dll does. FEFW_CPU_FORCE_MISSING (a test hook, as for the launcher and fefw_rt.dll) hides features."""
    try:
        out = subprocess.run([ZIG, 'targets'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL,
                             timeout=120, **NO_WINDOW).stdout.decode('utf-8', 'replace')
    except (OSError, subprocess.SubprocessError):
        return None
    i = out.find('.native')
    j = out.find('.features', i) if i >= 0 else -1
    if j < 0:
        return None
    feats = set(re.findall(r'"([^"]+)"', out[j:out.find('}', j)]))
    if not feats:
        return None
    for name in os.environ.get('FEFW_CPU_FORCE_MISSING', '').split(','):
        feats.difference_update(FORCE_NAMES.get(name.strip().lower(), ()))
    return feats


def pick_variant(want):
    """--cpu (fma / compat / auto) -> (variant, None), or (None, why) when this processor runs neither. auto: FEFW_BUILD_CPU when
    set to a variant, else the fastest one this processor runs; fma when the processor cannot be read."""
    if want in (None, '', 'auto'):
        want = os.environ.get('FEFW_BUILD_CPU', '').strip().lower() or 'auto'
    if want in CPU_VARIANTS:
        return want, None
    if want != 'auto':
        return None, 'unknown --cpu %s (%s or auto)' % (want, ', '.join(CPU_VARIANTS))
    feats = host_features()
    if feats is None:
        return 'fma', None
    for v in ('fma', 'compat'):
        if all(f in feats for f in CPU_VARIANTS[v]['features']):
            return v, None
    missing = [f for f in CPU_VARIANTS['compat']['features'] if f not in feats]
    return None, ("This PC's processor does not support %s, which the game needs (an Intel Core i3 / i5 / i7 of 2008 or newer, or "
                  "an AMD FX of 2011 or newer)." % ', '.join(f.replace('cx16', 'CMPXCHG16B').replace('sse4_2', 'SSE4.2').upper() for f in missing))


def check(game, variant, want_bid=None, report=None):
    """Whether ObeliskChamber.exe and <game>/build/done.json were built with this package's tools for this processor: (current, reason)."""
    if os.path.lexists(os.path.join(game, 'build', 'publishing')):
        return False, 'Set up stopped while putting the game files in place'
    if not os.path.isfile(os.path.join(game, EXE)):
        return False, '%s is not built yet' % EXE
    done = read_json(os.path.join(game, 'build', 'done.json'))
    if not isinstance(done, dict):
        return False, '%s has no finished build record' % EXE
    if done.get('format') != FORMAT or not isinstance(done.get('tools'), dict) or 'outputs' not in done:
        return False, 'The port was updated. Run Set up again.'
    try:
        load_tune(game, quiet=True)
        bid = done.get('main_build_id') or ''
        if not hash_build(bid):
            return False, '%s was built for a version this release does not support' % EXE
        select_build(bid)
        if want_bid and want_bid[:40].lower() != bid[:40].lower():
            e = hash_build(want_bid)
            return False, 'the game files are %s, %s is built for %s' % (e['version'] if e else 'another version', EXE,
                                                                        hash_build(bid)['version'])
        rules_by_mod = {}
        inputs = ModInputs(game, bid)
        notes, sites_left = [], {}
        found, left_out, unused = collect_exefs_patches(game, bid, notes, rules_by_mod, inputs)
        main_patches = found  # other modules have their own offsets, and whole-file stamps contain hashes
        mod_sites = collect_mod_sites(game, bid, code_range(os.path.join(game, 'exefs', 'main'), True), sites_left, inputs)     # the main of the last Set up
        mod_sites = sites_for_patches(mod_sites, main_patches, rules_by_mod)
        for mname, (mp, mleft, mrules) in collect_module_patches(game, os.path.join(game, 'exefs'), notes, inputs).items():
            found = found + module_stamp_rows(mname, mp)
            left_out = dict(left_out, **{'%s (%s)' % (n, mname): why for n, why in mleft.items()})
            rules_by_mod.update(mrules)
        if layered_exefs(game):          # as main(): the whole files themselves are stamped
            found = found + layered_stamp(layered_picks(game, rules_by_mod, inputs), module_patches(game))
        patch_stamp = exefs_patch_stamp(found, left_out, rules_by_mod, bss_patches(game), cross_file_jumps_on(game))
        sites_stamp = mod_sites_stamp(mod_sites, bool(done.get('dropped_sites')))
    except Fail as e:
        return False, str(e)
    want = tool_stamp(variant, patch_stamp, sites_stamp)
    changed = [k for k in sorted(set(want) | set(done['tools'])) if done['tools'].get(k) != want.get(k)]
    here = {addr for _, _, addr in mod_sites}
    freed = [a for a in done.get('patch_blockers') or () if a not in here]     # a hook that kept a mod's patch out is gone
    # A mod that prevented renderer verification needs a fresh check when its sites disappear.
    if (changed == ['mod_sites'] and not freed and not done.get('dropped_sites')
            and (not checks_renderer() or done.get('renderer') in ('verified', 'function changed', 'missing hook'))
            and mod_sites_lifted(game, mod_sites, bid, main_patches)):
        changed = []                     # mods only took sites away: the build still has every site the installed mods need
    if not swap_in_place(game, done.get('swap')):
        return False, 'the code of the installed mods is missing or damaged (mod_swap)'
    if changed == ['exefs_patches']:
        return False, 'the exefs patches in mods changed (Set up applies them)'
    if changed and set(changed) <= {'exefs_patches', 'mod_sites'}:
        return False, 'the hook sites of mods changed (Set up lifts the game with them)'
    if changed and set(changed) <= {'tune', 'cxxflags'}:
        return False, 'build_options.json changed (Set up builds with it)'
    if 'cpu' in changed and done['tools'].get('cpu') in CPU_VARIANTS:
        if CPU_VARIANTS[variant].get('family') or CPU_VARIANTS[done['tools']['cpu']].get('family'):
            return False, '%s was built for the %s build; this one is %s' % (EXE, done['tools']['cpu'], variant)
        return False, ('%s was built for processors with FMA3; this one needs the compatible build' % EXE if variant == 'compat'
                       else '%s is the compatible build; this processor runs the faster FMA3 build' % EXE)
    if changed:
        return False, 'this release changes ' + ', '.join(changed)
    problem = check_outputs(game, done)
    if problem:
        return False, problem
    shaders = read_json(os.path.join(game, 'shader_cache', 'setup.json'))
    # an unfinished stamp (translate_shaders marks the shaders {"complete": false} while it works) has no translator_version: the
    # translation is only resumed, as when the stamp was deleted at that point before the per-version records, so the exe stays
    if isinstance(shaders, dict) and 'translator_version' in shaders and shaders['translator_version'] != SHADER_TRANSLATOR_VERSION:
        return False, 'this release changes the shader translator (shaders are translated again)'
    sites_left.update(done.get('dropped_sites') or {})
    results = mod_results(game, bid, inputs, done.get('patch_results', {}), notes, unused, mod_sites, sites_left)
    if report is not None:
        report.update(results)
    return True, '%s matches this release' % EXE


def read_json(path):
    """The JSON in path, or None if it is missing or unreadable (a file cut short by a crash or power loss starts over)."""
    try:
        with open(path, encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def write_json(path, value):
    """Write through a temporary file and rename, so a stop mid-write never leaves half a file behind."""
    tmp = path + '.tmp'
    with open(tmp, 'w', encoding='utf-8') as f:
        json.dump(value, f, indent=1)
    os.replace(tmp, path)


def nso_build_id(path):
    """main's build ID in an NSO header (20 bytes at 0x40, lower-case hex), or None when the file is missing or not a decrypted NSO."""
    try:
        with open(path, 'rb') as f:
            head = f.read(0x60)
    except OSError:
        return None
    return head[0x40:0x54].hex() if len(head) == 0x60 and head[:4] == b'NSO0' else None


def verify(exefs, base_exefs=None):
    """The dump's ExeFS against dump_hashes.json: main's build ID picks the entry; each file the entry lists must be in `exefs` and
    hash to its value. A patch dump (an entry with a base: the update's exefs with main and main.npdm) takes every other module from
    `exefs` if it is there, else from `base_exefs` (a dump of the base build); either way it must hash to the base build's value,
    so a borrowed file is checked, never trusted. -> the entry, with 'sha256' holding every file's expected hash and 'files' the
    path each one is read from."""
    builds = hash_builds()
    if not builds:
        raise Fail('dump_hashes.json is missing or unreadable. Extract the release zip again.')
    supported = ', '.join('%s (build ID %s)' % (b['version'], b['main_build_id']) for b in builds)
    main = os.path.join(exefs, 'main')
    if not os.path.isfile(main):
        raise Fail('The game files folder %s has no main. Pick the exefs of your dump.' % exefs)
    with open(main, 'rb') as f:
        head = f.read(0x60)
    if head[:4] != b'NSO0':
        raise Fail('exefs/main is not a decrypted NSO. Extract the game files with your own keys first (decrypted exefs and romfs).')
    bid = head[0x40:0x54].hex()
    entry = hash_build(bid)
    if not entry:
        raise Fail('This is a different version of the game (main build ID %s). This release supports %s.' % (bid, supported))
    want = dict(entry, sha256=dict(entry['sha256']), files={})
    own = list(entry['sha256'])
    missing = [n for n in own if not os.path.isfile(os.path.join(exefs, n))]
    if missing:
        raise Fail('The game files folder %s is missing %s. Pick the exefs of a complete dump.' % (exefs, ', '.join(missing)))
    for n in own:
        want['files'][n] = os.path.join(exefs, n)
    if entry.get('base'):
        base = hash_build(entry['base'])
        if not base:
            raise Fail('dump_hashes.json names a base build it does not list (%s). Extract the release zip again.' % entry['base'])
        for n, h in base['sha256'].items():
            if n in want['sha256']:
                continue
            here = os.path.join(exefs, n)
            there = os.path.join(base_exefs, n) if base_exefs else None
            src = here if os.path.isfile(here) else there if there and os.path.isfile(there) else None
            if not src:
                raise Fail('%s\'s game files hold only the files the update changed, and %s is not there. Pick the dump of %s as the '
                           'base game files (its exefs has %s).' % (entry['version'], n, base['version'], n))
            want['sha256'][n] = h
            want['files'][n] = src
    names = list(want['sha256'])
    for i, n in enumerate(names):
        progress('verify', i, len(names), 'Checking your game files: %s' % n)
        src = want['files'][n]
        got = sha256(src)
        if n == 'main' and got == want.get('main_plain_sha256'):
            continue                     # a dump tool that already wrote main uncompressed
        if got != want['sha256'][n]:
            ver = want['version'] if n in entry['sha256'] else hash_build(entry['base'])['version']
            raise Fail('%s does not match the supported %s dump (sha256 %s). Re-dump the game, or check that the update %s is installed.'
                       % (src, ver, got, ver))
    progress('verify', len(names), len(names), 'Game files match %s' % want['version'])
    return want


def gather_exefs(want, exefs, out):
    """The ExeFS Set up reads from then on: `exefs` itself when every file is there, else `out` with each file copied from where
    verify() found it (a patch dump with the base build's modules beside it). Copied, never linked: the dump stays as it is."""
    here = os.path.normcase(os.path.abspath(exefs))
    if all(os.path.normcase(os.path.dirname(os.path.abspath(p))) == here for p in want['files'].values()):
        return exefs
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    for n, src in want['files'].items():
        shutil.copyfile(src, os.path.join(out, n))
    return out


def write_exefs(exefs, out):
    """<game>/exefs: the dump's NSOs, main uncompressed (the lifter and the runtime read plain NSOs only)."""
    sys.path.insert(0, HERE)
    from nso_unpack import unpack
    os.makedirs(out, exist_ok=True)
    for n in EXEFS_FILES:
        src = os.path.join(exefs, n)
        if not os.path.isfile(src):
            continue
        dst = os.path.join(out, n)
        if n == 'main':
            data = open(src, 'rb').read()
            flags = int.from_bytes(data[12:16], 'little')
            if flags & 0x87:
                progress('verify', 0, 1, 'Unpacking main (ZBIC)')
                data, _ = unpack(data)
            tmp = dst + '.tmp'
            with open(tmp, 'wb') as f:
                f.write(data)
            os.replace(tmp, dst)
        else:
            shutil.copyfile(src, dst)


# ---- exefs patches (mods/<name>/exefs/*.ips, *.pchtxt) ----------------------------------------------------------------------
# The game code is lifted ahead of time, so a patch cannot be applied when the game starts as on an emulator. Set up applies the
# patches of the installed mods to <game>/exefs/main (the plain NSO the lifter and the runtime both read) before lifting: code
# patches are then compiled into ObeliskChamber.exe, data patches are loaded by the runtime. Only patches for main's build ID are used. The
# patched bytes are part of the build stamp, so adding, changing or removing a patch makes Set up build again. A patch must not touch
# an instruction that main.sites patches or hooks (the hook would run against code it was not written for): Set up stops and names it.
PROGRAM_ID = 0x04007EF01F8AE000
NSO_HEADER = 0x100              # IPS offsets (and pchtxt addresses with @flag offset_shift 0x100) count from the NSO header


def is_mod_dir(path):
    try:
        return stat.S_ISDIR(os.stat(path).st_mode)
    except (FileNotFoundError, NotADirectoryError):
        return False


def mod_off_by_name(name):
    return any(p.startswith(('-', '_')) for p in name.split('/'))


def find_mod_dirs(root, include_off=False, errors=None):
    """The mods as the runtime finds them (runtime/src/services/common.cpp find_mods): a folder below mods/ that has romfs/,
    romfslite/, romfs_ext/ or exefs/ is a mod; names starting with -, _ or . are off (with include_off, those starting with - or _ are found too); a
    16-digit hex folder that is another title's program ID is skipped. Returns [(name, path)] sorted by name, so the mod whose
    name sorts last wins where two patch the same bytes."""
    out = []
    # [fs] romfs_ext = false: romfslite/ and romfs_ext/ do not make a mod, as in the runtime (common.cpp find_mods)
    ext_on = game_setting(os.path.dirname(os.path.abspath(root)), 'fs', 'romfs_ext', 'true').lower() not in ('0', 'false', 'off', 'no')
    parts = ('romfs', 'romfslite', 'romfs_ext', 'exefs') if ext_on else ('romfs', 'exefs')

    def walk(d, name, depth):
        if depth > 0 and any(is_mod_dir(os.path.join(d, k)) for k in parts):
            out.append((name, d))
            return
        if depth >= 4:
            return
        subs = sorted(os.listdir(d))
        for sub in subs:
            p = os.path.join(d, sub)
            if not sub or sub[0] in ('.' if include_off else '-_.'):
                continue
            if len(sub) == 16 and all(c in '0123456789abcdefABCDEF' for c in sub) and int(sub, 16) != PROGRAM_ID:
                continue
            child = sub if not name else name + '/' + sub
            try:
                if is_mod_dir(p):
                    walk(p, child, depth + 1)
            except OSError as e:
                if errors is not None and not mod_off_by_name(child):
                    errors[child] = 'cannot read %s: %s' % (p, e)

    try:
        if is_mod_dir(root):
            walk(root, '', 0)
    except OSError as e:
        raise Fail('Cannot list the mods in %s: %s' % (root, e))
    if exefs_order(os.path.dirname(os.path.abspath(root))) == 'case_sensitive':
        return sorted(out, key=lambda t: mod_sort_key(t[0]))     # name bytes (str order is code-point order, the UTF-8 byte order), as on Eden
    return sorted(out, key=lambda t: mod_sort_key(t[0].lower()))


def mod_name_in_title(name):
    """The name a mod has inside its title folder, as the runtime's mod_name_in_title (services/fs.cpp): contents/<id>/X and <id>/X
    give X, other names stay. Eden sorts a title's mod folders by that name (load/<title id>/<name>)."""
    parts = name.split('/')
    last = max((i for i, p in enumerate(parts) if len(p) == 16 and all(c in '0123456789abcdefABCDEF' for c in p)), default=-1)
    rest = '/'.join(parts[last + 1:])
    return rest if rest else name


def mod_sort_key(name):
    """Mods sort by their name inside the title folder, then by the whole path (runtime services/fs.cpp, the same key)."""
    return (mod_name_in_title(name), name)


def game_setting(game, section, key, default):
    """A setting Set up takes from the game's ObeliskChamber.ini (the runtime's own file; runtime/docs/CONFIG.md lists the key), read
    the way the runtime reads it (src/diag/config.cpp parse_line: sections and keys ignore case, `;`/`#` lines and comments after
    whitespace, a quoted value taken verbatim), or from the environment as NXRT_<SECTION>_<KEY>, which wins when set. Missing,
    unreadable or empty: the default."""
    env = os.environ.get('NXRT_%s_%s' % (section.upper(), key.upper()))
    if env is not None:
        return env.strip() or default
    try:
        with open(os.path.join(game, 'ObeliskChamber.ini'), 'rb') as f:
            text = f.read().decode('utf-8', errors='replace')
    except OSError:
        return default
    cur, value = '', None
    for line in text.lstrip('\ufeff').splitlines():
        s = line.strip()
        if not s or s[0] in ';#':
            continue
        if s[0] == '[':
            close = s.find(']')
            if close >= 0:
                cur = s[1:close].strip().lower()
            continue
        eq = s.find('=')
        if eq < 0 or cur != section.lower() or s[:eq].strip().lower() != key.lower():
            continue
        rest = s[eq + 1:]
        r = rest.lstrip(' \t')
        if r.startswith('"'):
            close = r.find('"', 1)
            v = r[1:close] if close >= 0 else r[1:].strip()
        else:
            cut = len(rest)
            for i in range(1, len(rest)):
                if rest[i] in ';#' and rest[i - 1] in ' \t':
                    cut = i
                    break
            v = rest[:cut].strip()
        value = v                                    # the last one wins, as in the runtime
    return value if value else default


def exefs_order(game):
    """[mods] exefs_order (A/B, default ignore_case): the order the installed mods' exefs patches are applied in, the later winning
    where two write the same bytes. `ignore_case`: by name ignoring case (as before). `case_sensitive`: by name bytes, capitals first
    (`B` before `a`), as Fortune's Eden 1.7.6.13 does (src/core/file_sys/patch_manager.cpp, PatchExeFS: patch_dirs sorted by
    GetName() <, applied in that order), so a mod pack tested there gets the same bytes. The values from before, `lower` and `eden`,
    still mean ignore_case and case_sensitive."""
    v = game_setting(game, 'mods', 'exefs_order', 'ignore_case').lower()
    return 'case_sensitive' if v in ('case_sensitive', 'eden') else 'ignore_case'


def module_patches(game):
    """[mods] module_patches (off switch, default on): exefs patches for sdk, subsdk0..2 and rtld (matched by those NSOs' build IDs) are
    applied as for main, as on Eden. Off: only main is patched, as before."""
    return game_setting(game, 'mods', 'module_patches', 'true').lower() not in ('0', 'false', 'off', 'no')


def unpack_nso(path):
    """Rewrites the NSO at `path` with plain (uncompressed) segments when it has compressed ones, so patches can be written into it;
    the lifter and the runtime read both."""
    with open(path, 'rb') as f:
        data = f.read()
    if not int.from_bytes(data[12:16], 'little') & 7:
        return
    sys.path.insert(0, HERE)
    from nso_unpack import unpack
    data, _ = unpack(data)
    tmp = path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)


def bss_patches(game):
    """[mods] bss_patches (off switch, default on): under the emulator patch rules a patch record in main's .bss (after data, up to the end
    of the image) gives those bytes an initial value, as on Eden (loader/nso.cpp LoadModule patches the image with bss included):
    Set up grows the data segment over them and shrinks .bss by as much. Off: such a record leaves the mod out, as before."""
    return game_setting(game, 'mods', 'bss_patches', 'true').lower() not in ('0', 'false', 'off', 'no')


def patch_rules(game):
    """[mods] patch_rules (default emulator): how Set up reads .pchtxt files and treats patch records outside main, so a mod writes the
    bytes it writes on Eden (src/core/file_sys/ips_layer.cpp IPSwitchCompiler and PatchIPS, patch_manager.cpp PatchNSO, read in Eden
    master and Eglantine 42c222fd; GPL-3.0-or-later, rules only, no code). `emulator`: offset_shift read as a C number (0x hex, leading 0
    octal, else decimal), a spaced value writes only its last group of hex digits, lines before the first @enabled / @disabled are
    passed over, '...' strings and Eden's escapes, a lone / starts a comment, the last @nsobid counts, and a record below 0x100 or past
    the end of main's image (data + bss, to the page) is dropped (an IPS file with an offset past the end is dropped whole) instead of
    leaving the mod out. `recomp`: the rules before (EmblemWeave's reading: every hex group joined, lines before a block applied,
    offset_shift always hex, any such record leaves the mod out)."""
    v = game_setting(game, 'mods', 'patch_rules', 'emulator').lower()
    return 'recomp' if v == 'recomp' else 'emulator'


# The values a mod's mod.ini may give patch_rules: emulator, or recomp (as the other recomps of this game read patches: EmblemWeave and
# fefw-recomp)
MOD_RULES = {'emulator': 'emulator', 'recomp': 'recomp'}


def read_mod_ini(d):
    """Last value for each key. Only an absent file means defaults."""
    out = {}
    try:
        with open(os.path.join(d, 'mod.ini'), encoding='utf-8-sig', errors='replace') as f:
            for line in f:
                line = line.split('#')[0].split(';')[0]
                if '=' not in line:
                    continue
                k, v = (x.strip().lower() for x in line.split('=', 1))
                out[''.join(k.split())] = v[1:-1].strip() if len(v) >= 2 and v[0] == v[-1] and v[0] in '"\'' else v
    except FileNotFoundError:
        pass
    return out


def mod_ini_value(d, key):
    return (d if isinstance(d, dict) else read_mod_ini(d)).get(key)


def mod_patch_rules(d, default):
    """The patch rules of one mod: the line "patch_rules = emulator | recomp" in its mod.ini (a mod made for another recomp of this game,
    EmblemWeave or fefw-recomp, says recomp), else `default` ([mods] patch_rules). -> (rules, from mod.ini,
    the value when it is not one of these)."""
    v = mod_ini_value(d, 'patch_rules')
    if v is None or v == '':
        return default, False, None
    if v in MOD_RULES:
        return MOD_RULES[v], True, None
    return default, False, v


def bid_matches(text, build_id):
    """An IPS file name or a pchtxt @nsobid against main's build ID (hex, 32 bytes): a prefix of it, the rest zeros, as Atmosphere."""
    t = text.strip().lower()
    full = build_id.lower().ljust(64, '0')          # dump_hashes.json keeps the 20 bytes of the ID; the header field is 32
    if len(t) < 16 or len(t) > 64 or any(c not in '0123456789abcdef' for c in t):
        return False
    return full.startswith(t) and set(full[len(t):]) <= {'0'}


MAX_PATCH_BYTES = 16 << 20  # per mod, including overlaps and writes to other modules
MAX_IMAGE_BYTES = 1 << 30   # the runtime's LoadOptions.max_image_size


def patch_size(where, size):
    if size > MAX_PATCH_BYTES:
        raise Fail('%s exceeds the limit of %d expanded patch bytes per mod' % (where, MAX_PATCH_BYTES))
    return size


def parse_ips(data, where, used=0):
    """IPS (PATCH ... EOF, 3-byte offsets) or IPS32 (IPS32 ... EEOF, 4-byte offsets); RLE records too. -> [(file offset, bytes)]."""
    if data[:5] == b'IPS32':
        osz, end, p = 4, b'EEOF', 5
    elif data[:5] == b'PATCH':
        osz, end, p = 3, b'EOF', 5
    else:
        raise Fail('%s is not an IPS patch (no PATCH or IPS32 header)' % where)
    out = []
    while True:
        if data[p:p + len(end)] == end and p + len(end) >= len(data) - 3:     # the end marker (a truncation size may follow)
            return out
        if p + osz + 2 > len(data):
            raise Fail('%s ends without %s' % (where, end.decode()))
        off = int.from_bytes(data[p:p + osz], 'big')
        size = int.from_bytes(data[p + osz:p + osz + 2], 'big')
        p += osz + 2
        if size == 0:                    # RLE: u16 count, one byte
            if p + 3 > len(data):
                raise Fail('%s: an RLE record is cut short' % where)
            count = int.from_bytes(data[p:p + 2], 'big')
            used = patch_size(where, used + count)
            out.append((off, RleBytes(bytes([data[p + 2]]) * count)))
            p += 3
        else:
            if p + size > len(data):
                raise Fail('%s: a record at 0x%x is cut short' % (where, off))
            used = patch_size(where, used + size)
            out.append((off, bytes(data[p:p + size])))
            p += size


class RleBytes(bytes):
    """The bytes of an IPS RLE record: Eden cuts one that runs past the end of the image, where a plain record drops the file."""


PCHTXT_LINE = re.compile(r'^(?:0[xX])?([0-9A-Fa-f]+)\s+(.+)$')


def pchtxt_strip_comment(raw, emulator=False):
    """The line without its comment: // (with emulator, a lone / or a #, as Eden's IPSwitchCompiler); a / or # inside a "string" (or,
    with emulator, a 'string') is part of the string."""
    q = None
    i = 0
    while i < len(raw):
        c = raw[i]
        if c == '\\' and q:
            i += 2
            continue
        if c == '"' or (emulator and c == "'"):
            q = None if q == c else (q or c)
        elif not q and c == '/' and (emulator or raw[i + 1:i + 2] == '/'):
            return raw[:i].strip()
        elif not q and emulator and c == '#' and i > 0:
            return raw[:i].strip()
        i += 1
    return raw.strip()


PCHTXT_ESCAPES = {'a': 7, 'b': 8, 'e': 27, 'f': 12, 'n': 10, 'r': 13, 't': 9, 'v': 11, '?': 63}


def unescape_pchtxt_text(body):
    """A pchtxt string's bytes as Eden's EscapeStringSequences makes them: \\a \\b \\e \\f \\n \\r \\t \\v \\? are control codes, any
    other escaped character is itself (so \\x41 writes x41, \\\\ a backslash)."""
    raw = body.encode('utf-8')
    out = bytearray()
    i = 0
    while i < len(raw):
        if raw[i] == 0x5C and i + 1 < len(raw):
            c = chr(raw[i + 1])
            out.append(PCHTXT_ESCAPES.get(c, raw[i + 1]))
            i += 2
        else:
            out.append(raw[i])
            i += 1
    return bytes(out)


def pchtxt_bytes(val, little, emulator=False):
    """The value of a pchtxt patch line: "a string" or hex bytes -> bytes, or None when it is neither. Hex: with emulator, only the last
    group (Eden's IPSwitchCompiler takes the text after the last space), else every group run together (IPSwitch, EmblemWeave's
    patches.rs). Strings: with emulator, '...' too and Eden's escapes, else C escapes."""
    if val[:1] == '"' or (emulator and val[:1] == "'"):
        if not val.endswith(val[0]) or len(val) < 2:
            return None
        if emulator:
            return unescape_pchtxt_text(val[1:-1])
        try:
            return val[1:-1].encode('utf-8').decode('unicode_escape').encode('latin-1')
        except (UnicodeDecodeError, UnicodeEncodeError):
            return None
    hx = val.split()[-1] if emulator else re.sub(r'\s+', '', val)
    if not hx or len(hx) % 2 or any(c not in '0123456789abcdefABCDEF' for c in hx):
        return None
    b = bytes.fromhex(hx)
    return b   # written as typed: @little-endian / @big-endian change nothing, as on Eden (common/hex_util.cpp), Ryujinx and EmblemWeave


def c_strtoll(text):
    """The number at the start of text as C's strtoll(text, nullptr, 0) reads it (Eden's @flag offset_shift): optional sign, then 0x
    hex, a leading 0 octal, else decimal; reading stops at the first character that does not fit; nothing readable is 0; a value
    past the signed 64-bit range is clamped to it, as strtoll does (ERANGE)."""
    t = text.lstrip(' \t')
    sign = 1
    if t[:1] in '+-' and t:
        sign = -1 if t[0] == '-' else 1
        t = t[1:]
    if t[:2].lower() == '0x' and t[2:3] and t[2].lower() in '0123456789abcdef':
        base, t, digits = 16, t[2:], '0123456789abcdef'
    elif t[:1] == '0':
        base, digits = 8, '01234567'
    else:
        base, digits = 10, '0123456789'
    n = 0
    for c in t:
        d = digits.find(c.lower())
        if d < 0:
            break
        n = n * base + d
    return max(-(1 << 63), min((1 << 63) - 1, sign * n))


def parse_pchtxt(text, where, build_id, rules='recomp', notes=None, other_ids=None):
    """IPSwitch .pchtxt: @nsobid-<id>, @flag offset_shift <n>, @enabled / @disabled blocks, @stop, @little-endian / @big-endian,
    `ADDR HEXBYTES` and `ADDR "string"` lines, comments. -> [(file offset, bytes)], or None when it is for another build. Notes
    about lines read differently from other readers go to `notes` (a list) when given.

    rules = 'emulator' ([mods] patch_rules, the default for Set up): read as Eden's IPSwitchCompiler reads it (patch_rules says how), so
    a mod tested there writes the same bytes. rules = 'recomp': read as EmblemWeave reads it (apps/emblemweave/src/patches.rs):
    lines before the first @enabled / @disabled apply, every hex group of a value is joined, ADDR may have any number of digits and
    a 0x, and the offset shift is hexadecimal with or without 0x. Either way a block's title line that is not an address and bytes
    ("Add 60 FPS") is passed over, and ; lines are comments."""
    emulator = rules == 'emulator'
    out = []
    shift = 0
    enabled = None if emulator else True     # Eden: nothing applies before the first block
    little = False
    bid = None
    skipped_pre = joined = 0
    pending = []                         # emulator: notes and the first malformed line, kept until the last @nsobid is known
    bad = None

    def note(msg):
        pending.append('%s: %s' % (where, msg))
    for ln, raw in enumerate(text.splitlines(), 1):
        line = pchtxt_strip_comment(raw, emulator)
        if not line or line[0] in ';#':
            continue
        low = line.lower()
        if low.startswith('@nsobid-'):
            bid = line[8:].strip()
            if not emulator and not bid_matches(bid, build_id):
                if other_ids is not None:
                    other_ids.add(bid)
                return None
            continue                     # emulator: the last @nsobid counts (checked at the end)
        if low == '@stop':
            break
        if low == '@enabled':
            enabled = True
            continue
        if low == '@disabled':
            enabled = False
            continue
        if low == '@little-endian':
            little = True
            continue
        if low == '@big-endian':
            little = False
            continue
        if low.startswith('@flag'):
            parts = line.split()
            if len(parts) >= 3 and parts[1].lower() == 'offset_shift':
                v = parts[2]
                if emulator:
                    shift = c_strtoll(v)
                    body = v.lstrip('+-')
                    if body[:2].lower() != '0x' and body.strip('0') and c_strtoll(v) != c_strtoll(('-0x' if v.startswith('-') else '0x') + body):
                        note('line %d: @flag offset_shift %s is read as %s, as on Eden (write 0x%s for hexadecimal)'
                             % (ln, v, shift, body))
                    continue
                neg = v.startswith('-')
                body = v[1:] if neg else v
                if body[:2].lower() == '0x':
                    body = body[2:]
                try:
                    shift = int(body, 16) * (-1 if neg else 1)
                except ValueError:
                    raise Fail('%s:%d: @flag offset_shift needs a hexadecimal number (such as 0x100), not "%s"'
                               % (where, ln, ' '.join(parts[2:])))
            continue                     # "@flag offset_shift" with no number changes nothing, as in fefw-recomp
        if low.startswith('@'):
            continue                     # other @ lines (e.g. @flag print_values) change nothing here
        m = PCHTXT_LINE.match(line)
        if not m:
            continue                     # a title line between blocks ("Add 60 FPS")
        val = m.group(2).strip()
        b = pchtxt_bytes(val, little, emulator)
        if b is None:
            if len(m.group(1)) == 8 and not line[:2].lower() == '0x' and enabled:
                msg = '%s:%d: %s is not hex bytes or a closed "string"' % (where, ln, val)
                if not emulator:
                    raise Fail(msg)
                bad = bad or msg             # raised only if the file turns out to be for this main
                continue
            continue                     # a title that starts with a hex-looking word ("Add 60 FPS", "Fade in")
        if enabled is None:
            skipped_pre += 1
            continue
        if not enabled:
            continue
        raw_addr = int(m.group(1), 16) + shift
        if emulator:
            # Eden: strtoul (32-bit on Windows, so a longer address saturates to 0xFFFFFFFF) plus the shift, kept as a u32 record
            # offset (ips_layer.cpp IPSwitchCompiler::Parse), so the sum wraps; an offset past the image is then skipped as usual
            addr = (min(int(m.group(1), 16), 0xFFFFFFFF) + shift) & 0xFFFFFFFF
            if addr != raw_addr:
                note('line %d: the address %s%+d is read as 0x%x, as on Eden (32-bit offsets)' % (ln, m.group(1), shift, addr))
        elif not 0 <= raw_addr < 1 << 32:
            raise Fail('%s: line %d: the address 0x%x is not a 32-bit offset' % (where, ln, raw_addr))
        else:
            addr = raw_addr
        if emulator and val[:1] not in '"\'' and len(val.split()) > 1:
            joined += 1
            if len(m.group(1)) != 8 and line[:2].lower() != '0x' and not all(
                    all(c in '0123456789abcdefABCDEF' for c in g) for g in val.split()):
                # a title inside a block whose first word reads as hex and whose last group too ("Add Money 50"): Eden's
                # IPSwitchCompiler takes every line in a block as a patch, so it writes this; so does Set up, with a note
                # (a short address with spaced hex bytes, "4A10 00 00 80 52", is a patch line and gets none)
                note('line %d: "%s" looks like a title, but inside a block it is read as a patch, as on Eden: it writes %s at 0x%x. '
                     'If it is a title, put // before it (or move it above the block\'s @enabled)'
                     % (ln, line, b.hex().upper(), addr))
        out.append((addr, b))
    if bid is None:
        raise Fail('%s has no @nsobid line, so it cannot be matched to the game version' % where)
    if emulator and not bid_matches(bid, build_id):
        if other_ids is not None:
            other_ids.add(bid)
        return None                      # another version: its notes and malformed lines do not matter here
    if bad:
        raise Fail(bad)
    if skipped_pre:
        note('%d patch line(s) before the first @enabled or @disabled are not applied, as on Eden' % skipped_pre)
    if joined:
        note('%d value(s) written in spaced groups: only the last group of each is written, as on Eden (write the bytes '
             'without spaces to patch them all)' % joined)
    if notes is not None:
        notes.extend(pending)
    return out


def mod_exefs_on(d):
    """The exefs switch of the mod's mod.ini (the game's mod menu writes it; runtime/src/services/common.cpp read_mod_state): a line
    "exefs = off" (or 0, false, no) leaves the mod's exefs patches out. A missing file or line means on. Spaces inside the value are
    ignored as the game and the launcher ignore them (runtime/tests/data/mod_ini_switches.txt holds the cases all three share)."""
    v = mod_ini_value(d, 'exefs')
    return v is None or ''.join(v.split()) not in ('off', '0', 'false', 'no')


def exefs_files(ex):
    """Every file in a mod's exefs/ and the folders in it (EmblemWeave's patches.rs walks them too), skipping folders whose name
    starts with "." -> [(path relative to exefs/ with /, full path)], sorted by that relative path, case ignored."""
    out = []
    def unreadable(err):
        raise err

    for root, dirs, files in os.walk(ex, onerror=unreadable):
        dirs[:] = [d for d in dirs if not d.startswith('.')]
        for f in files:
            full = os.path.join(root, f)
            out.append((os.path.relpath(full, ex).replace(os.sep, '/'), full))
    out.sort(key=lambda t: t[0].lower())
    return out


class ModInputs:
    """One selection and file listing for all modules, whole files and hook lists in this pass."""
    def __init__(self, game, bid=None):
        self.expanded, self.shadowed = {}, {}
        self.other_ids, self.skipped_modules, self.site_notes = {}, set(), {}
        self.enabled, self.files, self.errors, self.text = {}, {}, {}, {}
        self.matched, self.site_files, self.site_matches, self.whole = set(), set(), set(), set()
        default = patch_rules(game)
        # Until a folder can be examined there is no code to stamp. Report the failure on this scan only.
        self.unreadable = {}
        for name, d in find_mod_dirs(mods_dir(game, bid), include_off=True, errors=self.unreadable):
            off = mod_off_by_name(name)
            ex = os.path.join(d, 'exefs')
            where = ex
            try:
                if not is_mod_dir(ex):
                    continue
                where = os.path.join(d, 'mod.ini')
                ini = {} if off else read_mod_ini(d)
                where = ex
                if not off and mod_exefs_on(ini):
                    self.enabled[name] = mod_patch_rules(ini, default)
                    self.files[name] = exefs_files(ex)
                else:  # Disabled mods still supply top-level hook sites.
                    self.files[name] = [(f, os.path.join(ex, f)) for f in sorted(os.listdir(ex), key=str.lower)
                                        if f.lower().endswith('.sites') and stat.S_ISREG(os.stat(os.path.join(ex, f)).st_mode)]
            except OSError as e:
                if not off:
                    self.errors[name] = 'cannot read %s: %s' % (where, e)

    def pchtxt(self, path):
        if path not in self.text:
            try:
                with open(path, encoding='utf-8-sig', errors='replace') as f:
                    self.text[path] = f.read()
            except OSError as e:
                self.text[path] = e
        if isinstance(self.text[path], OSError):
            raise self.text[path]
        return self.text[path]


def collect_exefs_patches(game, build_id, notes=None, rules_by_mod=None, inputs=None):
    """The exefs patches of the installed mods for main: ([(mod name, file, [(memory offset, bytes)])] in the order they apply,
    {mod name: why it is left out}, [mod names with patch files but none for this main]). IPS files count when their name (up to
    its first dot) is main's build ID; pchtxt files when their @nsobid is. A mod with a patch file that cannot be read is left out
    whole (the others still apply): half of a mod's patches could leave the game in a state its author never tried. With
    [mods] patch_rules = emulator (default), a record below offset 0x100 loses its bytes there, as on Eden (PatchNSO copies the header
    back over them), with a note; with recomp it leaves the mod out. A mod's mod.ini line "patch_rules = emulator | recomp" sets the
    rules for that mod alone (mod_patch_rules). Notes go to `notes` (a list) when given; each mod's rules go to `rules_by_mod` (a dict
    of mod name -> emulator / recomp) when given."""
    inputs = inputs or ModInputs(game, build_id)
    found, left_out, unused = [], dict(inputs.errors), []
    for name, (rules, from_ini, bad_value) in inputs.enabled.items():
        if name in left_out:
            continue
        if rules_by_mod is not None:
            rules_by_mod[name] = rules
        other_ids = inputs.other_ids.setdefault(name, set()) if build_id[:40].upper() == MAIN_BUILD else None
        mine, any_file = [], False
        mod_notes, read_notes = [], 0     # read_notes: notes about pchtxt lines Eden reads differently from EmblemWeave
        if bad_value is not None:
            mod_notes.append('%s/mod.ini: patch_rules = %s is not emulator or recomp, %s is used' % (name, bad_value, rules))
        try:
            for rel, p in inputs.files[name]:
                f = os.path.basename(rel)
                stem, ext = os.path.splitext(f)
                ext = ext.lower()
                if rules == 'emulator':
                    stem = f.split('.', 1)[0]   # the build ID ends at the first dot, as on Eden
                where = '%s/exefs/%s' % (name, rel)
                if ext in ('.ips', '.ips32'):
                    any_file = True
                    if not bid_matches(stem, build_id):
                        if other_ids is not None:
                            other_ids.add(stem)
                        continue         # another module or another version
                    with open(p, 'rb') as src:
                        recs = parse_ips(src.read(), where, inputs.expanded.get(name, 0))
                elif ext == '.pchtxt':
                    any_file = True
                    before = len(mod_notes)
                    recs = parse_pchtxt(inputs.pchtxt(p), where, build_id, rules, mod_notes, other_ids)
                    read_notes += len(mod_notes) - before
                    if recs is None:
                        continue
                else:
                    continue
                if rules == 'emulator' or build_id[:40].upper() == MAIN_BUILD:
                    inputs.matched.add(name)
                    inputs.expanded[name] = patch_size(where, inputs.expanded.get(name, 0) + sum(len(b) for _, b in recs))
                mem = []
                for off, b in recs:
                    if off < NSO_HEADER:
                        if rules != 'emulator':
                            raise Fail('%s: offset 0x%x is inside the NSO header (patches start at 0x100)' % (where, off))
                        mod_notes.append('%s: the bytes at 0x%x..0x%x are in the NSO header and are not written, as on Eden '
                                         '(patches start at 0x100)' % (where, off, min(off + len(b), NSO_HEADER)))
                        b = b[NSO_HEADER - off:]
                        off = NSO_HEADER
                    if b:
                        mem.append((off - NSO_HEADER, b))
                if mem:
                    mine.append((name, where, mem))
        except Fail as e:
            left_out[name] = str(e)
            continue
        except OSError as e:
            left_out[name] = 'cannot read %s: %s' % (where, e)
            continue
        finally:
            # a mod read the Eden way whose lines Eden reads differently was most likely made for EmblemWeave or fefw-recomp: say how
            # to read it their way (only when its mod.ini does not choose already)
            if rules == 'emulator' and not from_ini and read_notes:
                mod_notes.append('%s: if this mod was made for another recomp (EmblemWeave, fefw-recomp), add the line "patch_rules = recomp" to '
                                 '%s/mod.ini and run Set up again' % (name, name))
            if notes is not None:
                notes.extend(mod_notes)
        if mine:
            found += mine
        elif any_file:
            unused.append(name)
    return found, left_out, unused


def module_stamp_rows(module, patches):
    """A pchtxt can move between modules with its path, offsets and bytes unchanged."""
    return [(name, '%s (%s)' % (where, module), mem) for name, where, mem in patches]


def exefs_patch_stamp(patches, left_out=None, rules=None, bss=True, layout=True):
    """One hash over what the patches write, in order (a changed disabled block or comment does not build again), the mods left
    out with the reason, so fixing or removing one builds again, and the rules (one name, or {mod name: rules}), so changing
    [mods] patch_rules or a mod's mod.ini patch_rules builds again."""
    if not patches and not left_out:
        return None
    h = hashlib.sha256()
    if not bss:
        h.update(b'bss_patches off\0')   # [mods] bss_patches: whether .bss records are applied or leave their mod out
    if not layout:
        h.update(b'cross_file_jumps off\0')   # [mods] cross_file_jumps: whether mod code is lifted for Eden's module layout
    if isinstance(rules, dict):          # what apply_exefs_patches drops or cuts depends on each mod's rules
        for name in sorted({n for n, _, _ in patches} | set(left_out or {})):
            h.update(('patch_rules %s\0%s\0' % (name, rules.get(name, 'recomp'))).encode())
    elif rules:
        h.update(('patch_rules %s\0' % rules).encode())
    h.update(b'record kinds\0')          # each record says whether it is an IPS RLE record: the emulator rules cut one past the image
    for name, where, mem in patches:     # and drop the file for a plain one, so the same bytes in the other kind build differently
        h.update(('%s\0' % where).encode())
        for off, b in mem:
            h.update((b'R' if isinstance(b, RleBytes) else b'P') + off.to_bytes(8, 'little') + len(b).to_bytes(4, 'little') + b)
    for name in sorted(left_out or {}):
        h.update(('left out %s\0%s\0' % (name, left_out[name])).encode())
    return h.hexdigest()


def renderer_rows(lines):
    """Only the shipped, explicitly marked rows may yield to patches. An unmarked
    reservation at the same instruction remains binding, even for the same kind."""
    if not checks_renderer():
        return {}
    checker = renderer_checker()
    tagged = []
    for line in lines:
        row, _, comment = line.partition('#')
        if comment.strip() == 'tessera-only':
            try:
                kind, addr = row.split()
                tagged.append((kind, int(addr, 16), line))
            except ValueError:
                raise Fail('Invalid Tessera hook in main.sites. Extract the release again.') from None
    if sorted((k, a) for k, a, _ in tagged) != sorted(checker.required(checker.BUILDS[MAIN_BUILD])):
        raise Fail('The Tessera hooks in main.sites do not match this build. Extract the release again.')
    return {line: a for _, a, line in tagged}


def site_addresses(module=0, optional=None):
    """main.sites: {module offset: kind} of every required site but noinline (patch, inline, midhook, entryhook, dynimm, jtable) in the module
    MODULES[module] (main by default: the list names guest addresses of every module, each at its own base).
    When given, optional collects the absolute addresses of Tessera's hooks."""
    out = {}
    try:
        with open(os.path.join(RECOMP, *SITES.split('/')), encoding='utf-8') as f:
            lines = f.read().splitlines()
    except (OSError, UnicodeError) as e:
        raise Fail('Cannot read the required site list %s: %s' % (SITES, e))
    base = MODULES[module][2]
    top = min([m[2] for m in MODULES if m[2] > base], default=1 << 64)
    renderer = renderer_rows(lines) if module == 0 else {}
    if optional is not None:
        optional.update(renderer.values())
    for line in lines:
        if line in renderer:
            continue
        t = line.split('#', 1)[0].split()
        if len(t) >= 2 and t[0] != 'noinline':
            a = int(t[1], 16)
            if base <= a < top:
                out[a - base] = t[0]
    return out


def module_build_id(path):
    """The build ID in an NSO's header (0x40, 32 bytes, hex; the header is never compressed), or None when it can't be read."""
    try:
        with open(path, 'rb') as f:
            head = f.read(0x60)
    except FileNotFoundError:
        return None
    except OSError as e:
        raise Fail('Cannot read module %s: %s' % (path, e))
    return head[0x40:0x60].hex() if len(head) == 0x60 and head[:4] == b'NSO0' else None


def collect_module_patches(game, exefs, notes=None, inputs=None):
    """The exefs patches of the installed mods for the modules other than main (sdk, subsdk0..2, rtld), as Eden applies them to every
    module by its build ID (file_sys/patch_manager.cpp PatchExeFS / PatchNSO run for each NSO the title loads). `exefs`: the folder
    holding those NSOs (their headers give the build IDs). -> {module name: (patches, left out, rules by mod)} for modules with any
    patches or left-out mods; a mod's patch files for another module are not "unused" here (main's pass reports those). Only mods
    read with the emulator rules count: fefw-recomp and EmblemWeave patch main alone, so a mod read the recomp way keeps that. A note
    already in `notes` (one about a mod's mod.ini, say) is not added again."""
    out = {}
    inputs = inputs or ModInputs(game)
    enabled = module_patches(game)
    # IDs from the main scan distinguish a disabled target from a patch for another game version.
    skipped = {m: ids for m, ids in inputs.other_ids.items() if ids and (not enabled or inputs.enabled[m][0] == 'recomp')}
    if not enabled and not skipped:
        return {}
    for name, nso, _, _, _ in MODULES[1:]:
        bid = module_build_id(os.path.join(exefs, nso))
        if not bid:
            continue
        inputs.skipped_modules.update(m for m, ids in skipped.items() if any(bid_matches(t, bid) for t in ids))
        if not enabled:
            continue
        rules = {}
        mine = []
        found, left, _ = collect_exefs_patches(game, bid, mine, rules, inputs)
        emulator = {m for m, r in rules.items() if r == 'emulator'}
        found = [p for p in found if p[0] in emulator]
        left = {m: why for m, why in left.items() if m in emulator}
        if found or left:
            out[name] = (found, left, {m: r for m, r in rules.items() if m in emulator})
        if notes is not None:
            notes.extend(n for n in mine if n not in notes and any(n.startswith(m + '/') or n.startswith(m + ':') for m in emulator))
    return out


PAGE = 0x1000


def nso_segments(data):
    """[(file offset, memory offset, size)] of text, rodata and data from an NSO header."""
    return [tuple(int.from_bytes(data[0x10 + 0x10 * i + k:0x14 + 0x10 * i + k], 'little') for k in (0, 4, 8)) for i in range(3)]


def split_at_segments(mem, segs):
    """Patch records cut where a segment starts: Eden patches the module as one image, so a record may run from one segment (or the
    padding after it) into the next; here each segment is written on its own. Order kept, each piece in place of its record."""
    starts = sorted(mo for _, mo, _ in segs)
    out = []
    for off, b in mem:
        if not b:
            out.append((off, b))
            continue
        cuts = [mo for mo in starts if off < mo < off + len(b)]
        at = off
        for c in cuts + [off + len(b)]:
            if c > at:
                out.append((at, b[at - off:c - off]))
            at = c
    return out


def segment_limit(segs, i, data_limit=None):
    """Where segment i may be patched up to. Text and rodata: their end-of-page padding too, up to the next page boundary and never
    into the next segment (a "code cave": that padding is mapped with the segment on the console and in emulators). Data: its end,
    since what follows it is the zeroed .bss, or `data_limit` when given (the end of the image: a write into .bss gives it an
    initial value, as on Eden, which patches the whole image, bss included, before loading it)."""
    _, mo, sz = segs[i]
    if i >= 2:
        return data_limit if data_limit is not None else mo + sz
    return min((mo + sz + PAGE - 1) & ~(PAGE - 1), segs[i + 1][1])


def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def branch_target(word, pc):
    """(kind, target) of a direct branch at pc: 'b' / 'bl' for B and BL, 'cond' for B.cond, CBZ / CBNZ and TBZ / TBNZ; else None."""
    if word & 0x7C000000 == 0x14000000:
        return ('bl' if word & 0x80000000 else 'b'), pc + sext(word & 0x3FFFFFF, 26) * 4
    if word & 0xFF000010 == 0x54000000 or word & 0x7E000000 == 0x34000000:
        return 'cond', pc + sext((word >> 5) & 0x7FFFF, 19) * 4
    if word & 0x7E000000 == 0x36000000:
        return 'cond', pc + sext((word >> 5) & 0x3FFF, 14) * 4
    return None


def nso_image_end(data, segs):
    """The end of the module image Eden patches (loader/nso.cpp LoadModule): data's end plus the bss size (header 0x3C), rounded up
    to the page. Memory offset."""
    bss = int.from_bytes(data[0x3C:0x40], 'little')
    return (segs[2][1] + segs[2][2] + bss + PAGE - 1) & ~(PAGE - 1)


def clip_patches_to_image_end(files, img_end, mname='main'):
    """[(file, records)] with records past the end of the image handled as Eden does (file_sys/ips_layer.cpp): in an IPS file a
    record that starts past the end, or a plain record that reaches past it, drops that whole file (PatchIPS returns nothing), an RLE
    record is cut at the end; a pchtxt record that starts at or past the end is skipped and one running over it is cut.
    -> (files, [notes])."""
    out, notes = [], []
    for where, mem in files:
        ips = where.lower().endswith(('.ips', '.ips32'))
        keep = []
        for off, b in mem:
            if ips and not isinstance(b, RleBytes) and off + len(b) > img_end:
                notes.append('%s writes 0x%x..0x%x, past the end of %s (0x%x), so the whole file is not applied, as on Eden'
                             % (where, off, off + len(b), mname, img_end))
                keep = None
                break
            if off >= img_end:
                if ips and off > img_end:
                    notes.append('%s writes at 0x%x, past the end of %s (0x%x), so the whole file is not applied, as on Eden'
                                 % (where, off, mname, img_end))
                    keep = None
                    break
                notes.append('%s: the record at 0x%x is past the end of %s (0x%x) and is skipped, as on Eden' % (where, off, mname, img_end))
                continue
            if off + len(b) > img_end:
                notes.append('%s: the record at 0x%x runs past the end of %s (0x%x) and is cut there, as on Eden' % (where, off, mname, img_end))
                b = b[:img_end - off]
            keep.append((off, b))
        if keep:
            out.append((where, keep))
    return out, notes


def may_write_reg(x, r):
    """Whether instruction word x may change general register r, or ends the run of code after an ADRP of it (when unsure, yes):
    B / BL, BR / BLR / RET (a call may clobber it); SVC (results in x0..x7); outside loads and stores, an instruction whose Rd
    (bits 0-4) is r. Loads and stores: a load whose destination (Rt, or Rt2 of a pair) is r; a base r written back (pre / post
    index); the status register (Rs) of a store-exclusive; CAS / CASP's Rs (and Rs + 1), and the pair exclusives conservatively.
    A store's source (`stp x0, x9, [sp]`) and a plain load or store off r (`ldr w0, [x8, :lo12:g]`) leave it alone. The ADRP + ADD
    readers (recomp/nxrecomp/program.py adrp_add_targets, game-build/release/fefw_build.py address_targets and pcrel_targets) share it."""
    if x & 0x7C000000 == 0x14000000 or x & 0xFF9FFC1F == 0xD61F0000 or x & 0xFFE0001F == 0xD4000001:
        return True
    rt, rn, rt2, rs = x & 31, (x >> 5) & 31, (x >> 10) & 31, (x >> 16) & 31
    if x & 0x0A000000 != 0x08000000:     # not a load or store
        return rt == r
    gpr = not x & 0x04000000             # V clear: Rt / Rt2 are general registers
    if x & 0x3F000000 == 0x08000000:     # exclusives, LDAR / STLR, CAS / CASP
        if x & 0x00200000:               # o1: CAS, CASP, LDXP / STXP
            return r in (rt, rt2, rs, (rs + 1) & 31)
        return r == (rt if x & 0x00400000 else rs)          # L: the loaded register; else a store-exclusive's status
    if x & 0x3A000000 == 0x28000000:     # LDP / STP (bit 22: load, bit 23: written back)
        return (gpr and bool(x & 0x00400000) and r in (rt, rt2)) or (r == rn and bool(x & 0x00800000))
    if x & 0x3B000000 == 0x18000000:     # load literal
        return gpr and r == rt
    if x & 0x3B200C00 == 0x38200000:     # atomic memory operations (LDADD, SWP, ...): Rt gets the old value
        return gpr and r == rt
    if x & 0x3A000000 == 0x38000000:     # single register: opc (bits 23-22) 00 is a store
        load = gpr and bool(x & 0x00C00000) and r == rt
        back = x & 0x3B200000 == 0x38000000 and bool(x & 0x400) and r == rn      # 9-bit offset, bits 11-10 01 post / 11 pre index
        return load or back
    if x & 0xBE000000 == 0x0C000000:     # SIMD LD1..LD4 / ST1..ST4 (bit 23: post index)
        return r == rn and bool(x & 0x00800000)
    return r in (rt, rn, rt2, rs)        # anything else: when unsure, yes


def address_targets(text, ts, pc):
    """The addresses an ADR at pc makes, or an ADRP at pc with each ADD (64-bit, immediate, unshifted) of the same register within the
    next 8 instructions, up to where the register may stop holding the page (may_write_reg), as recomp/nxrecomp/program.py
    adrp_add_targets reads them; text is the text segment's bytes from memory offset ts.
    [] for anything else."""
    w = int.from_bytes(text[pc - ts:pc - ts + 4], 'little')
    if w & 0x1F000000 != 0x10000000:
        return []
    imm = sext(((w >> 29) & 3) | (((w >> 5) & 0x7FFFF) << 2), 21)
    if not w & 0x80000000:
        return [pc + imm]
    rd, page = w & 31, (pc & ~0xFFF) + (imm << 12)
    out = []
    for k in range(1, 9):
        q = pc + 4 * k - ts
        if q + 4 > len(text):
            break
        x = int.from_bytes(text[q:q + 4], 'little')
        if x & 0xFFC00000 == 0x91000000 and (x >> 5) & 31 == rd:
            out.append(page + ((x >> 10) & 0xFFF))
            if x & 31 == rd:
                break
        elif may_write_reg(x, rd):
            break
    return out


PATCH_BLOCKERS = set()   # guest addresses of the mods' hook sites that kept another patch out (apply_exefs_patches)


def apply_exefs_patches(main_path, patches, mod_sites=(), rules='recomp', notes=None, bss=False, module=0, written=None,
                        replaced=None, checked_writes=None):
    """Write the patches into the plain main NSO (uncompressed segments) and fix its header. Mod by mod: a mod with a patch that
    cannot be applied (outside main, on a required main.sites site or one a mod adds, or in padding another mod already wrote) is left out whole
    with a note, and the rest apply. A patch in the padding after text or rodata (a code cave, segment_limit) grows that segment: the
    bytes go in after it, the later segments move up in the file, and the sizes and hashes in the header follow, so the lifter lifts
    the cave's code. `rules`: emulator / recomp for every mod, or {mod name: rules} (collect_exefs_patches rules_by_mod; a mod not in it
    is read recomp). `bss`: [mods] bss_patches, a record in .bss is applied for a mod read with the emulator rules (the data segment grows
    over it). `module`: the index in MODULES of the NSO patched (its main.sites sites are checked). `written` (a list, when given) gets
    the (memory offset, length) of each record as it was written: only applied mods, after records past the image were cut or
    dropped (write_plain_ranges). When given, replaced collects (mod name, guest address) for each Tessera hook
    that an accepted write touches. checked_writes records the first byte each mod writes inside a function
    checked for Tessera, as a main offset. These writes alone never remove a hook. -> ([mod names applied], {mod name: why it was left out})."""
    mname = MODULES[module][0]
    if not patches:
        return [], {}
    with open(main_path, 'rb') as f:
        data = bytearray(f.read())
    flags = int.from_bytes(data[12:16], 'little')
    if flags & 7:
        raise Fail('exefs/%s has LZ4-compressed segments; exefs patches need the plain NSO Set up writes' % mname)
    segs = nso_segments(data)
    body = [bytearray(data[fo:fo + sz]) for fo, _, sz in segs]
    functions = ()
    if module == 0 and checked_writes is not None and checks_renderer():
        functions = [(lo, lo + size) for lo, size, _ in renderer_checker().BUILDS[MAIN_BUILD]]
    optional = set()
    sites = site_addresses(module, optional) if replaced is not None else site_addresses(module)
    for where, kind, addr in mod_sites:
        sites.setdefault(addr - MODULES[0][2], (kind, where))
    owner = {}                           # memory offset -> file, for bytes patched so far
    cave_owner = {}                      # the same for bytes in a segment's padding: two mods there is an error, not "the later wins"
    caves = {}                           # mod name -> [lo, hi) it wrote in the padding after text
    by_mod = []
    for name, where, mem in patches:
        if not by_mod or by_mod[-1][0] != name:
            by_mod.append((name, []))
        by_mod[-1][1].append((where, mem))
    applied, left_out, records = [], {}, 0
    bss_writers = {}                     # file -> bytes it writes in .bss (for the notes)
    img_end = nso_image_end(data, segs)
    for name, files in by_mod:
        mod_rules = rules.get(name, 'recomp') if isinstance(rules, dict) else rules
        if mod_rules == 'emulator':          # [mods] patch_rules: records past main's image are dropped or cut, not a reason to leave the mod out
            files, clip_notes = clip_patches_to_image_end(files, img_end, mname)
            for n in clip_notes:
                progress('verify', 0, 1, 'Note: %s' % n)
            if notes is not None:
                notes.extend(clip_notes)
            if not files:
                left_out[name] = 'none of its patch records is inside %s (%s)' % (mname, '; '.join(clip_notes))
                continue
        plan, problem, mine = [], None, {}
        data_limit = img_end if bss and mod_rules == 'emulator' else None
        for where, mem in files:
            for off, b in split_at_segments(mem, segs):
                end = off + len(b)
                seg = next((i for i, (_, mo, _) in enumerate(segs) if mo <= off and end <= segment_limit(segs, i, data_limit)), None)
                if seg is None:
                    problem = ("%s: 0x%x..0x%x is outside %s's text, rodata and data (and the padding after text or rodata, up to "
                               "the next page%s)" % (where, off, end, mname, '' if data_limit is None else ', and .bss'))
                    break
                a = next((a for a in range(off & ~3, end, 4) if a in sites), None)
                if a is not None:
                    if isinstance(sites[a], tuple):      # a mod's own site
                        kind, at = sites[a]
                        PATCH_BLOCKERS.add(MODULES[0][2] + a)
                        other = site_mod(at)
                        problem = '%s patches 0x%x, where %s has a hook (%s): the two cannot be combined.' % (
                            where, a, 'the same mod' if other == name else 'the mod %s' % other, '%s, %s' % (kind, at))
                        if other != name and is_whole_file(where):
                            problem += (' To use this whole file, move the hook mod out of the mods folder and choose '
                                        'Set up > Rebuild the game code. The folder name above is from the last build.')
                        elif other != name:
                            problem += (' To use the patch, turn off the hook mod\'s ExeFS part and run Set up again. '
                                        'The folder name above is from the last build.')
                    else:
                        problem = ('%s patches 0x%x, where this release has a main.sites %s site: the two cannot be combined. '
                                   'Remove the patch or ask for the site to be moved.' % (where, a, sites[a]))
                    break
                seg_end = segs[seg][1] + segs[seg][2]
                if seg < 2:                  # .bss writes are ordinary bytes (the later mod wins), as on Eden; caves are not shared
                    # a whole file's longer segment is that file's own bytes, as on Eden: patches (its mod's or others') go on top
                    other = next((cave_owner[a] for a in range(max(off, seg_end), end)
                                  if cave_owner.get(a, where) != where and not is_whole_file(cave_owner[a])), None)
                    if other:
                        problem = '%s and %s both write the padding after %s\'s %s at 0x%x' % (other, where, mname, ('text', 'rodata')[seg], max(off, seg_end))
                        break
                    for a in range(max(off, seg_end), end):
                        mine[a] = where
                plan.append((seg, off, b, where))
            if problem:
                break
        if problem:
            left_out[name] = problem
            progress('verify', 0, 1, 'Note: %s left out: %s' % (name, problem))
            continue
        for seg, off, b, where in plan:
            clash = next((owner[a] for a in range(off, off + len(b)) if owner.get(a, where) != where), None)
            if clash:
                note = '%s overwrites bytes %s patched at 0x%x (the later mod wins)' % (where, clash, off)
                progress('verify', 0, 1, 'Note: ' + note)
                if notes is not None and note not in notes:
                    notes.append(note)
            for a in range(off, off + len(b)):
                owner[a] = where
            mo = segs[seg][1]
            if off + len(b) - mo > len(body[seg]):
                body[seg].extend(bytes(off + len(b) - mo - len(body[seg])))
            body[seg][off - mo:off - mo + len(b)] = b
            if seg == 2 and off + len(b) > segs[2][1] + segs[2][2]:
                bss_writers[where] = bss_writers.get(where, 0) + off + len(b) - max(off, segs[2][1] + segs[2][2])
            if written is not None and b:
                written.append((off, len(b)))
            # Use accepted, clipped writes, including writes of the original bytes.
            if optional and b:
                start = MODULES[0][2] + off
                replaced.update((name, pc) for pc in optional if start < pc + 4 and pc < start + len(b))
            if functions and b and name not in checked_writes:
                for lo, hi in functions:
                    if off < hi and lo < off + len(b):
                        checked_writes[name] = max(off, lo)
                        break
            if seg == 0 and off + len(b) > segs[0][1] + segs[0][2]:
                lo, hi = caves.get(name, (off + len(b), 0))
                caves[name] = (min(lo, max(off, segs[0][1] + segs[0][2])), max(hi, off + len(b)))
            records += 1
        cave_owner.update(mine)
        if name not in applied:          # a mod with a whole file has two groups: its records, later its own patches
            applied.append(name)
    if not applied:
        return applied, left_out
    if len(body[0]) > segs[0][2]:
        # The lifter reads complete instructions. These bytes were zero in the page padding.
        body[0].extend(bytes(-len(body[0]) % 4))
    order = sorted(range(3), key=lambda i: segs[i][0])
    out = bytearray(data[:segs[order[0]][0]])
    prev = None
    for i in order:
        if prev is not None:
            out += data[prev:segs[i][0]]
        fo = len(out)
        out += body[i]
        prev = segs[i][0] + segs[i][2]
        out[0x10 + 0x10 * i:0x14 + 0x10 * i] = fo.to_bytes(4, 'little')
        out[0x18 + 0x10 * i:0x1C + 0x10 * i] = len(body[i]).to_bytes(4, 'little')
        out[0x60 + 4 * i:0x64 + 4 * i] = len(body[i]).to_bytes(4, 'little')
        out[0xA0 + 0x20 * i:0xC0 + 0x20 * i] = hashlib.sha256(body[i]).digest()
    out += data[prev:]
    if len(body[2]) > segs[2][2]:        # .bss writes: data grew over the start of .bss, which shrinks by as much (same image end)
        old_bss = int.from_bytes(data[0x3C:0x40], 'little')
        new_bss = max(0, segs[2][1] + segs[2][2] + old_bss - (segs[2][1] + len(body[2])))
        out[0x3C:0x40] = new_bss.to_bytes(4, 'little')
        progress('verify', 0, 1, "%s's data grows by %d bytes over .bss for patches that give .bss initial values (0x%x..0x%x)"
                 % (mname, len(body[2]) - segs[2][2], segs[2][1] + segs[2][2], segs[2][1] + len(body[2])))
        for where in sorted(bss_writers):   # also in the game log (exefs_mods.txt notes), as Eden would have it
            n = '%s writes %d byte(s) of .bss: they start with its values, as on Eden' % (where, bss_writers[where])
            progress('verify', 0, 1, 'Note: %s' % n)
            if notes is not None:
                notes.append(n)
    for i, name in ((0, 'text'), (1, 'rodata')):
        if len(body[i]) > segs[i][2]:
            progress('verify', 0, 1, "%s's %s grows by %d bytes for a code cave (0x%x..0x%x)"
                     % (mname, name, len(body[i]) - segs[i][2], segs[i][1] + segs[i][2], segs[i][1] + len(body[i])))
    # the lifter finds code by the B / BL that reach it (recomp/nxrecomp/funcs.py, lift discovery) and by the pointers and ADR / ADRP + ADD
    # in mod-patched bytes that point at it (recomp/nxrecomp/program.py mod_code_refs); a cave entered another way (an address computed
    # at run time, only a conditional branch) may not run as the mod meant. Only the mods' own bytes can reach a cave, so only those are read.
    ts = segs[0][1]
    ds = segs[2][1]
    for name, (lo, hi) in caves.items():
        kinds = set()
        for _, where, mem in patches:
            if where.split('/exefs/')[0] not in applied:
                continue
            for off, b in mem:
                for a in range((off + 3) & ~3, off + len(b) - 3, 4):
                    if lo <= a < hi or not ts <= a < ts + len(body[0]):
                        continue
                    w = int.from_bytes(body[0][a - ts:a - ts + 4], 'little')
                    k = branch_target(w, a)
                    if k and lo <= k[1] < hi:
                        kinds.add(k[0])
                    if any(lo <= t < hi for t in address_targets(body[0], ts, a)):
                        kinds.add('addr')
                de = ds + segs[2][2]           # the dump's data only: a value written in .bss is no relocated pointer
                for a in range(max(off & ~7, ds), min(off + len(b), de), 8):     # a pointer the mod wrote in data
                    if a + 8 <= de and lo <= int.from_bytes(body[2][a - ds:a - ds + 8], 'little') < hi:
                        kinds.add('ptr')
        if not kinds & {'b', 'bl', 'addr', 'ptr'}:
            progress('verify', 0, 1, 'Note: %s has code after %s\'s code (0x%x..0x%x) that no B or BL, pointer or ADR / ADRP of its patches '
                     'reaches: if the game gets there another way, that path may crash. Tell the mod\'s author.' % (name, mname, lo, hi))
        elif 'cond' in kinds:
            progress('verify', 0, 1, 'Note: %s branches into its code after %s\'s code with a conditional branch as well; only B and BL, '
                     'pointers and ADR / ADRP are sure to be lifted as entries.' % (name, mname))
    tmp = main_path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(out)
    os.replace(tmp, main_path)
    progress('verify', 1, 1, 'Applied %d exefs patch record(s) from %s' % (records, ', '.join(applied)))
    return applied, left_out


EXEFS_RECORD = 'exefs_mods.txt'


def mod_results(game, bid, inputs, built, notes, unused, sites, sites_left, announce=False):
    """Combine the finished build's decisions with today's files, including ones that need no build."""
    rows = []

    def row(name, part, status, reason='', details=()):
        rows.append(dict(mod=name, part=part, status=status, reason=reason, notes=list(details)))

    applied, left = set(built.get('applied', [])), {**built.get('left', {}), **inputs.unreadable}
    names = applied | set(left) | set(unused or ()) | inputs.whole
    by_mod = notes_by_mod(names, notes + built.get('notes', []))
    included = {site_mod(w) for w, _, _ in sites}
    required = None
    site_notes = {name: list(lines) for name, lines in inputs.site_notes.items()}
    warnings = built.get('hooks')
    for warning in warnings if isinstance(warnings, list) else ():
        if not isinstance(warning, (list, tuple)) or len(warning) != 3:
            continue
        hook, fn, owner = warning
        if not isinstance(hook, int) or not isinstance(fn, int) or not isinstance(owner, str):
            continue
        mods = {site_mod(w) for w, kind, pc in sites if kind == 'midhook' and pc == hook}
        if not mods:
            # A removed mod can leave a hook in the build. Only warn for shipped midhooks outside Tessera.
            if required is None:
                try:
                    required = site_addresses()
                except Fail:
                    required = {}
            if required.get(hook - MODULES[0][2]) != 'midhook':
                continue
            note = ("The port's own hook at 0x%x may not run every time because %s changes the same function (0x%x)."
                    % (hook, owner, fn))
            if owner in applied:
                by_mod.setdefault(owner, []).append(note)
            if announce:
                progress('finish', 0, 1, 'Note: ' + note)
        for name in sorted(mods):
            if name == owner:
                note = ('%s: its hook at 0x%x may not run every time because its own patch changes the same function '
                        '(0x%x). The mod author needs to fix this.' % (name, hook, fn))
            else:
                note = ('%s: its hook at 0x%x may not run every time, because %s changes the same function (0x%x). '
                        'If something from %s is missing in the game, turn one of the two off.' % (name, hook, owner, fn, name))
            site_notes.setdefault(name, []).append(note)
            if announce:
                progress('finish', 0, 1, 'Note: ' + note)
    for name in sorted(names):
        conflicts = inputs.shadowed.get(name, [])
        details = by_mod.get(name, [])
        if conflicts and name not in left and name not in applied:
            row(name, 'patches', 'unused', conflicts[0], details + conflicts[1:])
            continue
        details = details + conflicts
        if name in left:
            row(name, 'patches', 'left_out', left[name], details)
        elif name in applied:
            row(name, 'patches', 'applied', details=details)
        elif name in inputs.skipped_modules:
            row(name, 'patches', 'unused', 'Patches for modules other than main need patch_rules = emulator and module_patches on.', details)
        elif name in inputs.matched or name in inputs.whole:
            row(name, 'patches', 'unused', 'No usable changes. Check the enabled blocks and patch rules.', details)
        else:
            row(name, 'patches', 'wrong_version', 'No patch matches a game module for this version.', details)
    for name in sorted(inputs.site_files):
        if name in sites_left:
            row(name, 'sites', 'left_out', sites_left[name], site_notes.get(name, ()))
        elif name in included:
            row(name, 'sites', 'applied', details=site_notes.get(name, ()))
        elif name not in inputs.site_matches:
            row(name, 'sites', 'wrong_version', 'No hook list matches this game version.')
        else:
            row(name, 'sites', 'unused', 'No usable hook sites for this build.', site_notes.get(name, ()))

    result = dict(main_build_id=bid, results=rows)
    path = os.path.join(game, 'build', 'mod_results.json')
    try:
        if read_json(path) != result:
            write_json(path, result)
    except OSError as e:
        print('Note: cannot save the mod results to %s: %s' % (path, e), file=sys.stderr, flush=True)
    return result


def notes_by_mod(names, notes):
    by_mod = {}
    names = sorted(names, key=len, reverse=True)
    for n in notes or ():  # Match the longest name because mod folders can nest.
        mod = next((m for m in names if n.startswith(m) and n[len(m):len(m) + 1] in ('/', ':')), None)
        if mod is not None:
            by_mod.setdefault(mod, []).append(n)
    return by_mod


def write_exefs_record(exefs, applied, left_out, unused, notes=()):
    """<game>/exefs/exefs_mods.txt: what the last Set up did with each mod's exefs patches, for the runtime's start-up log
    (runtime/src/services/fs.cpp). Lines: applied<TAB>mod[<TAB>notes], left out<TAB>mod<TAB>why, not used<TAB>mod (none for this
    main), each with the mod's notes after a tab ("; " after the why). The notes are Set up's notes about lines read as Eden reads them ([mods] patch_rules), joined by "; "."""
    dst = os.path.join(exefs, EXEFS_RECORD)
    by_mod = notes_by_mod(set(applied) | set(left_out) | set(unused), notes)
    # every row carries its mod's notes: a pchtxt read the Eden way with no @enabled line applies nothing ("not used"), and its note
    # (lines before the first block, made for EmblemWeave?) is the one the player needs
    rows = [('applied', n, '; '.join(by_mod.get(n, []))) for n in applied] + \
           [('left out', n, '; '.join([left_out[n]] + by_mod.get(n, []))) for n in sorted(left_out)] + \
           [('not used', n, '; '.join(by_mod.get(n, []))) for n in unused]
    if not rows:
        if os.path.isfile(dst):
            os.remove(dst)
        return
    tmp = dst + '.tmp'
    with open(tmp, 'w', encoding='utf-8') as f:
        f.write('# The exefs patches of mods as the last Set up used them (written by Set up)\n')
        for st, n, why in rows:
            f.write('%s\t%s%s\n' % (st, n, '\t' + why.replace('\t', ' ').replace('\n', ' ') if why else ''))
    os.replace(tmp, dst)


# ---- hook sites of mods (mods/<name>/exefs/*.sites) --------------------------------------------------------------------------------
# A code mod (exefs/*.dll, runtime/include/nxrt/mod_api.h) can hook only an instruction the game was lifted with as a site. A mod
# that needs sites of its own lists them in exefs/<anything>.sites, in the syntax of main.sites but only with the kinds that just add
# a call into the runtime (inline, midhook, entryhook: the instructions are lifted as before), plus one line
#     @nsobid <main build ID>          (as in a .pchtxt)
# so that sites for another version of the game are left out. Set up lifts main with main.sites plus these sites; they are part
# of the build stamp, so installing, updating or removing such a mod lifts again. The sites of a mod with exefs = off in mod.ini,
# or switched off by a - or _ at the start of its folder name, are kept (as EmblemWeave's sites.rs keeps them): a site no hook is
# attached to only passes through, so switching the mod on or off (the game's Mods menu, or renaming it) needs no Set up, only the
# next start, unless the site would block a patch (sites_for_patches). A mod whose .sites file cannot be used has its sites
# left out with a note. The list main was lifted
# with is written next to ObeliskChamber.exe (ObeliskChamber.sites, write_lifted_sites), so the runtime can tell a mod whose sites are missing from this build.
MOD_SITE_KINDS = ('inline', 'midhook', 'entryhook')
WARNED_SITES = set()   # (file:line) of the sites of an unknown kind already reported (collect_mod_sites)


def code_range(main_path, padding=False):
    """[lo, hi) of main's code as memory offsets, from the header of the NSO at main_path (compressed or not); None when it cannot be
    read. padding: up to the end of the last page, where a mod's patch may add code (segment_limit)."""
    try:
        with open(main_path, 'rb') as f:
            head = f.read(0x1C)
    except OSError:
        return None
    if len(head) < 0x1C or head[:4] != b'NSO0':
        return None
    lo, size = (int.from_bytes(head[o:o + 4], 'little') for o in (0x14, 0x18))
    return lo, (lo + size + PAGE - 1) & ~(PAGE - 1) if padding else lo + size


def drop_sites_outside(mod_sites, code, left_out=None):
    """mod_sites without those of the mods that have a site outside main's code (code: code_range; None drops nothing). left_out gets
    {mod name: why}."""
    left = {}
    for where, _, addr in mod_sites if code else ():
        if not code[0] <= addr - MODULES[0][2] < code[1]:
            left.setdefault(site_mod(where), "%s: 0x%x is outside main's code" % (where, addr))
    if left_out is not None:
        left_out.update(left)
    return [s for s in mod_sites if site_mod(s[0]) not in left]


def site_mod(where):
    """The mod of a site's '<mod>/exefs/<file>:<line>'."""
    return where.split('/exefs/')[0]


def collect_mod_sites(game, build_id, code=None, left_out=None, inputs=None):
    """The hook sites the installed mods add to main: [(file:line, kind, guest address)], in mod order. A mod with a .sites file for this
    main that cannot be used (a line that is no site, an address outside main or outside `code`, a file without @nsobid) adds none
    of its sites, as a mod with a broken patch is left out (collect_exefs_patches): it never stops Set up. left_out gets {mod name: why}.
    The launcher has the same rule (launcher/src-tauri/src/setup.rs mod_sites)."""
    found = []
    inputs = inputs or ModInputs(game, build_id)
    if left_out is not None:
        left_out.update(inputs.errors)
    for name, files in inputs.files.items():
        try:
            found += one_mods_sites(name, files, build_id, inputs)
        except Fail as e:
            if left_out is not None:
                left_out[name] = str(e)
    return drop_sites_outside(found, code, left_out)


def one_mods_sites(name, files, build_id, inputs):
    """collect_mod_sites for the mod `name`. Raises Fail for a file that cannot be used."""
    found = []
    for f, path in files:
        if '/' not in f and f.lower().endswith('.sites'):
            inputs.site_files.add(name)
            where = '%s/exefs/%s' % (name, f)
            bid, recs, skipped = None, [], []
            problem = no_bid = None      # the first bad line; it counts only once the build ID says the file is for this main
            try:
                with open(path, encoding='utf-8-sig', errors='replace') as src:
                    text = src.read()
            except OSError as e:
                raise Fail('cannot read %s: %s' % (where, e))
            for ln, line in enumerate(text.split('\n'), 1):
                t = line.split('#', 1)[0].split()
                if not t:
                    continue
                if t[0].lower() == '@nsobid':
                    if len(t) == 2:
                        bid = t[1]
                    else:
                        no_bid = no_bid or '%s:%d: @nsobid takes one build ID' % (where, ln)
                    continue
                if t[0] not in MOD_SITE_KINDS:
                    # A kind another port defines, or a later one: skipped with a warning (below, once the build ID matches) rather
                    # than stopping Set up, as the three ports agreed in fefw-recomp issue #165.
                    skipped.append((ln, t[0]))
                    continue
                try:
                    if len(t) != 2 or not re.fullmatch('(0[xX])?[0-9a-fA-F]{1,16}', t[1]):
                        raise ValueError
                    addr = int(t[1], 16)
                except ValueError:
                    problem = problem or '%s:%d: expected "<kind> <guest address in hex>"' % (where, ln)
                    continue
                recs.append((ln, t[0], addr))
            if bid is None:
                raise Fail(no_bid or '%s has no @nsobid line (the build ID of the main its sites are for)' % where)
            if not bid_matches(bid, build_id):
                continue                 # another version of the game
            inputs.site_matches.add(name)
            for ln, kind in skipped:     # stderr, once per run: --check prints one JSON line on stdout
                note = '%s:%d: "%s" is not a site a mod can add here (%s): skipped' % (where, ln, kind, ', '.join(MOD_SITE_KINDS))
                inputs.site_notes.setdefault(name, []).append(note)
                key = (where, ln)
                if key not in WARNED_SITES:
                    WARNED_SITES.add(key)
                    print('warning: ' + note, file=sys.stderr, flush=True)
            if problem:
                raise Fail(problem)
            for ln, kind, addr in recs:
                if addr % 4 or not MODULES[0][2] <= addr < MODULES[1][2]:
                    raise Fail('%s:%d: 0x%x is not an instruction address in main (main is at 0x%x)' % (where, ln, addr, MODULES[0][2]))
                found.append(('%s:%d' % (where, ln), kind, addr))
    return found


def patched_sites(addresses, patches):
    """Guest instruction addresses touched by main's patches, including writes to part of an instruction."""
    sites = sorted(addresses)
    hits = set()
    if sites:
        for _, _, records in patches:
            for off, data in records:
                start = MODULES[0][2] + off
                hits.update(sites[bisect.bisect_left(sites, start & ~3):bisect.bisect_left(sites, start + len(data))])
    return hits


def sites_for_patches(sites, patches, rules_by_mod):
    """Keep disabled mods' sites for quick switching unless they would block an enabled patch. collect_exefs_patches
    records rules for every enabled exefs folder, including those with only hooks. Required built-in sites always take priority."""
    if not patches:
        return sites
    hits = patched_sites((a for _, _, a in sites), patches)
    return [s for s in sites if s[2] not in hits or site_mod(s[0]) in rules_by_mod]


def mod_sites_stamp(mod_sites, grouped=False):
    """One hash over the sites the mods add (comments, order and duplicates do not count)."""
    if not mod_sites:
        return None
    if grouped:  # A late refusal drops an entire mod's list, including its otherwise valid sites.
        groups = sorted({(site_mod(w), k, a) for w, k, a in mod_sites})
        return hashlib.sha256(json.dumps(groups).encode()).hexdigest()
    return hashlib.sha256(''.join('%s %x\n' % ka for ka in sorted({(k, a) for _, k, a in mod_sites})).encode()).hexdigest()


# Midhook sites and the condition flags (runtime/include/nxrt/hooks.h): lifted functions keep NZCV in a local, so a midhook that
# runs the rest of the function itself starts it with stale flags. Its site has to be where the flags are set again before they are
# read, never between a compare and the instruction that uses it. Set up follows the code forward from the site (flags_warning) and
# notes a midhook whose flags are read before they are set again. (mask, value, name)
FLAG_READERS = (
    (0xFF000010, 0x54000000, 'b.cond'),
    (0x3FE00000, 0x1A800000, 'csel / csinc / csinv / csneg (cset, cinc, cneg ...)'),
    (0x3FE00000, 0x3A400000, 'ccmp / ccmn'),
    (0xFF200C00, 0x1E200400, 'fccmp / fccmpe'),
    (0xFF200C00, 0x1E200C00, 'fcsel'),
    (0x1FE0FC00, 0x1A000000, 'adc / sbc'),
    (0xFFFFFFE0, 0xD53B4200, 'mrs nzcv'),
)
FLAG_SETTERS = (
    (0x3F800000, 0x31000000, 'adds / subs (immediate; cmp / cmn)'),
    (0x3F000000, 0x2B000000, 'adds / subs (register; cmp / cmn)'),
    (0x7F800000, 0x72000000, 'ands (immediate; tst)'),
    (0x7F000000, 0x6A000000, 'ands / bics (register; tst)'),
    (0x3FE0FC00, 0x3A000000, 'adcs / sbcs'),
    (0x3FE00000, 0x3A400000, 'ccmp / ccmn'),
    (0xFF203C00, 0x1E202000, 'fcmp / fcmpe'),
    (0xFF200C00, 0x1E200400, 'fccmp / fccmpe'),
    (0xFFFFFFE0, 0xD51B4200, 'msr nzcv'),
)


def insn_kind(word, table):
    return next((name for mask, value, name in table if word & mask == value), None)


# Instructions that end the forward scan. A call (bl / blr) or a return leaves the flags dead (the ABI does not keep them across
# either); br goes somewhere the scan cannot follow. b is followed to its target; cbz / cbnz / tbz / tbnz, which do not touch the
# flags, are followed on their fall-through path.
FLAG_SCAN_STOP = (
    (0xFC000000, 0x94000000),   # bl
    (0xFFFFFC1F, 0xD63F0000),   # blr
    (0xFFFFFC1F, 0xD65F0000),   # ret
    (0xFFFFFC1F, 0xD61F0000),   # br
    (0xFFE0001F, 0xD4000001),   # svc
    (0xFFE00000, 0xD4200000),   # brk
)
FLAG_SCAN_LIMIT = 64            # instructions; past that the site counts as fine


def flags_warning(word_at, off, lo, hi):
    """Why a midhook at main offset `off` may start a continuation with stale flags, or None. Follows the code from the site
    (word_at(offset) = instruction word, code in [lo, hi)) until the flags are set again (fine), read (a note), or the path
    leaves what can be followed (fine)."""
    at, seen = off, set()
    for _ in range(FLAG_SCAN_LIMIT):
        if not lo <= at < hi or at in seen:
            return None
        seen.add(at)
        w = word_at(at)
        reads = insn_kind(w, FLAG_READERS)
        if reads:                                   # checked first: ccmp / adcs read the flags before they set them
            if at == off:
                return 'its instruction reads the condition flags (%s)' % reads
            return 'the condition flags are read at 0x%x (%s) before they are set again' % (at + MODULES[0][2], reads)
        if insn_kind(w, FLAG_SETTERS):
            return None
        if any(w & m == v for m, v in FLAG_SCAN_STOP):
            return None
        if w & 0xFC000000 == 0x14000000:            # b: follow it
            imm = w & 0x3FFFFFF
            at += (imm - (1 << 26) if imm & (1 << 25) else imm) * 4
            continue
        at += 4                                     # anything else, and cbz / tbz falling through
    return None


def write_sites(main_path, mod_sites, build, omitted=()):
    """The site list main is lifted with: the shipped list less any replaced Tessera hooks, plus the sites of the mods."""
    base = os.path.join(RECOMP, *SITES.split('/'))
    if not mod_sites and not omitted:
        return base
    # A patch alone needs only the filtered list, not a second read of main.
    own = Path(base).read_text(encoding='utf-8')
    out = os.path.join(build, 'main.sites')
    if omitted:
        rows = own.splitlines()
        optional = renderer_rows(rows)
        own = '\n'.join(line for line in rows if optional.get(line) not in omitted) + '\n'
        if not mod_sites:
            Path(out).write_text(own, encoding='utf-8')
            return out
    with open(main_path, 'rb') as f:
        data = f.read()
    text_file, text_off, text_size = (int.from_bytes(data[o:o + 4], 'little') for o in (0x10, 0x14, 0x18))
    word_at = lambda off: int.from_bytes(data[text_file + off - text_off:text_file + off - text_off + 4], 'little')
    have = set()
    for line in own.splitlines():
        t = line.split('#', 1)[0].split()
        if len(t) >= 2:
            have.add((t[0], int(t[1], 16)))
    lines = []
    for where, kind, addr in mod_sites:
        off = addr - MODULES[0][2]
        if kind == 'midhook':
            why = flags_warning(word_at, off, text_off, text_off + text_size)
            if why:
                progress('verify', 1, 1, 'Note: %s: midhook 0x%x: %s. A hook there that runs the rest of the function itself '
                         '(call_guest at its site) would start it with stale flags; one that returns 0 is fine '
                         '(runtime/include/nxrt/hooks.h)' % (where, addr, why))
        if (kind, addr) not in have:
            have.add((kind, addr))
            lines.append('%s 0x%x   # %s' % (kind, addr, where))
    with open(out, 'w', encoding='utf-8') as f:
        # the lifter keeps the sites after this line out of what every unit shares (recomp/nxrecomp/program.py MOD_SITES_MARK)
        f.write(own.rstrip('\n') + '\n\n# ---- added by mods (exefs/*.sites)\n' + ''.join(l + '\n' for l in lines))
    progress('verify', 1, 1, 'Hook sites from mods: %d (%s)' % (len(lines), ', '.join(sorted({w.rsplit(':', 1)[0] for w, _, _ in mod_sites}))))
    return out


def mod_sites_lifted(game, mod_sites, build_id, patches=()):
    """Whether ObeliskChamber.sites (the list main was lifted with, write_lifted_sites) is for this main and has every site the
    installed mods add. Mod sites only add a call into the runtime at an instruction lifted as before, and a site no hook is
    attached to passes through. Removing a site needs another lift only if it frees a patched instruction."""
    try:
        text = open(os.path.join(game, 'ObeliskChamber.sites'), encoding='utf-8').read()
    except OSError:
        return False
    have, bid = set(), None
    for line in text.splitlines():
        t = line.split('#', 1)[0].split()
        if len(t) == 2 and t[0].lower() == '@nsobid':
            bid = t[1]
        elif len(t) >= 2:
            try:
                have.add((t[0], int(t[1], 16)))
            except ValueError:
                pass
    if bid is None or not bid_matches(bid, build_id):
        return False
    # A removed hook may have kept a whole mod's patches out of the last build, including builds from older releases.
    wanted = {(kind, addr) for _, kind, addr in mod_sites}
    if not wanted <= have:
        return False
    removed = {a for k, a in have if k in MOD_SITE_KINDS} - {a for _, a in wanted}
    hits = patched_sites(removed, patches)
    if not hits:
        return True
    # Required built-in hooks still block the patch. A hook just for Tessera yields to it.
    try:
        built_in = site_addresses()
    except Fail:
        return False
    return all(a - MODULES[0][2] in built_in for a in hits)


def write_lifted_sites(game, sites, build_id):
    """<game>/ObeliskChamber.sites: the site list main was lifted with (main.sites plus the mods' sites) under an @nsobid line, read by
    the runtime to check hooks and the sites of installed mods against this build (runtime/src/services/mods_dll.cpp)."""
    dst = os.path.join(game, 'ObeliskChamber.sites')
    tmp = dst + '.tmp'
    with open(tmp, 'w', encoding='utf-8') as f:
        f.write('# The hook sites %s was built with (written by Set up)\n@nsobid %s\n' % (EXE, build_id))
        f.write(open(sites, encoding='utf-8').read())
    os.replace(tmp, dst)


def popen(cmd, priority=BELOW_NORMAL, **kw):
    if WINDOWS:
        kw['creationflags'] = CREATE_NO_WINDOW | priority
    return subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, **kw)


class Runner:
    """Runs tool processes; kills them all when the cancel file appears."""

    def __init__(self, cancel_file):
        self.cancel_file = cancel_file
        self.procs = set()
        self.lock = threading.Lock()
        self.cancelled = False
        threading.Thread(target=self._watch, daemon=True).start()

    def _watch(self):
        while True:
            if os.path.exists(self.cancel_file):
                self.cancelled = True
                with self.lock:
                    for p in list(self.procs):
                        kill_tree(p)         # with the lifter's workers, which keep the output pipe open
            time.sleep(0.3)

    def check(self):
        if self.cancelled or os.path.exists(self.cancel_file):
            self.cancelled = True
            raise Cancelled()

    def run(self, cmd, env=None, cwd=None, on_line=None, idle=None, priority=BELOW_NORMAL):
        """(exit code, last 30 lines). idle: seconds the process may print nothing; past that it is killed (with what it started)
        and the exit code is STALLED. priority: its Windows priority class, which the processes it starts inherit."""
        self.check()
        p = popen(cmd, priority, env=env, cwd=cwd)
        with self.lock:
            self.procs.add(p)
        tail = []
        last = [time.monotonic()]
        stalled = [False]
        done = threading.Event()
        if idle:
            def watch():
                seen = time.monotonic()
                while not done.wait(5):
                    now = time.monotonic()
                    if now - seen > SLEPT:   # the PC slept (Windows' clock counts that time): not the tool's silence
                        last[0] = now
                    seen = now
                    if now - last[0] > idle:
                        stalled[0] = True
                        kill_tree(p)
                        return
            threading.Thread(target=watch, daemon=True).start()
        for raw in p.stdout:
            last[0] = time.monotonic()
            line = raw.decode('utf-8', 'replace').rstrip()
            tail.append(line)
            del tail[:-30]
            if on_line:
                on_line(line)
        rc = p.wait()
        done.set()
        with self.lock:
            self.procs.discard(p)
        self.check()
        return (STALLED if stalled[0] else rc), '\n'.join(tail)


STALLED = 'stalled'
SLEPT = 60      # seconds: a 5 s wait that took longer than this means the PC was asleep


def descendants(pid):
    """pid's children, their children and so on (Linux /proc; [] where it cannot be read). The tools stay in the launcher's process
    group, whose Pause signals the whole group (launcher/src-tauri/src/setup.rs kill_tree)."""
    out, todo = [], [pid]
    while todo:
        q = todo.pop()
        try:
            tasks = os.listdir('/proc/%d/task' % q)
        except OSError:
            continue
        for t in tasks:
            try:
                with open('/proc/%d/task/%s/children' % (q, t)) as f:
                    kids = [int(x) for x in f.read().split()]
            except (OSError, ValueError):
                continue
            out += kids
            todo += kids
    return out


def kill_tree(p):
    """Kill process p and the processes it started (the lifter's worker pool, which would keep the output pipe open)."""
    try:
        if WINDOWS:
            subprocess.run(['taskkill', '/F', '/T', '/PID', str(p.pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           stdin=subprocess.DEVNULL, timeout=60, **NO_WINDOW)
        else:
            for pid in reversed(descendants(p.pid)):
                try:
                    os.kill(pid, 9)
                except OSError:
                    pass
    except (OSError, subprocess.SubprocessError):
        pass
    try:
        p.kill()
    except OSError:
        pass


# ---- LayeredExeFS (mods/<name>/exefs/main, sdk, ...: whole files) ----------------------------------------------------------------
# Eden lays the mods' exefs/ folders over the game's ExeFS before it loads any NSO (file_sys/patch_manager.cpp PatchExeFSMods:
# mod folders sorted by name, LayeredVfsDirectory, the first layer holding a file name wins; read in Eglantine, rules only), and
# patches each loaded NSO after that by its own build ID. The game code here is built ahead of time for the dump's own NSOs (main.sites,
# the native routines and the runtime's overrides name their addresses), so a whole file is used when it is the same build as the
# game's file: Set up writes the bytes it changes as patch records of that mod, checked like any patch (sites, caves, .bss). A file
# of another build, or a code file the game doesn't have (subsdk3..9: exlaunch-style plugins), leaves the mod out with a note.
LAYERED_FILES = EXEFS_FILES + ['subsdk%d' % i for i in range(3, 10)]


def is_whole_file(where):
    """Whether a patch's file ('mod/exefs/<name>') is a whole exefs file (collect_layered), not an IPS / pchtxt."""
    return os.path.basename(where).lower() in {n.lower() for n in LAYERED_FILES}


def layered_exefs(game):
    """[mods] layered_exefs (off switch, default on): whole exefs files in the mods are used as described above. Off: they are ignored,
    as before."""
    return game_setting(game, 'mods', 'layered_exefs', 'true').lower() not in ('0', 'false', 'off', 'no')


def layered_picks(game, rules_by_mod, inputs=None):
    """The whole exefs files the installed mods supply: {file name: (mod name, full path)}, the first mod by name holding a file of that
    name winning, as Eden's first layer (names matched case-insensitively, top of exefs/
    only). Mods off in the game's mod menu (mod.ini exefs = off) and mods read with the recomp rules (fefw-recomp and EmblemWeave
    patch main by IPS / pchtxt only) are skipped."""
    picks = {}
    lower = {n.lower(): n for n in LAYERED_FILES}  # the first mod by name (code-point order, the UTF-8 byte order Eden sorts by) wins
    inputs = inputs or ModInputs(game)
    for name in sorted(inputs.enabled, key=mod_sort_key):
        if rules_by_mod.get(name, inputs.enabled[name][0]) != 'emulator':
            continue
        for f, path in sorted(inputs.files.get(name, ())):
            n = lower.get(f.lower())
            if n:
                inputs.whole.add(name)
                if n in picks:
                    note = '%s/exefs/%s is not used because %s has the same file and comes first.' % (name, f, picks[n][0])
                    inputs.shadowed.setdefault(name, []).append(note)
                else:
                    picks[n] = (name, path)
    return picks


def layered_stamp(picks, modules_on=True):
    """Stamp entries for the picked files (patch-shaped, for exefs_patch_stamp): their mod, name and sha256, so a changed or
    removed file builds again. check() has no dump to compare against, so the file itself is stamped, not the bytes it changes.
    `modules_on` ([mods] module_patches) is in each entry for a module other than main: off, such a file leaves its mod out."""
    stamp = []
    for _ in layered_files(picks, modules_on, stamp, {}):
        pass
    return stamp


def layered_files(picks, modules_on, stamp, left):
    """Read each replacement once. A locked file cannot acquire the stamp of a healthy second read."""
    for n, (mod, path) in sorted(picks.items()):
        where = '%s/exefs/%s' % (mod, os.path.basename(path))
        if n == 'main.npdm':
            yield n, mod, where, None
            continue
        label = '%s (whole file%s)' % (where, '' if modules_on or n == 'main' else ', module_patches off')
        try:
            with open(path, 'rb') as src:
                data = src.read()
        except OSError as e:
            left.setdefault(mod, '%s cannot be read (%s)' % (where, e))
            stamp.append((mod, label + ' unreadable', []))
            continue
        stamp.append((mod, label, [(0, hashlib.sha256(data).digest())]))
        yield n, mod, where, data


def read_plain_nso(path):
    with open(path, 'rb') as f:
        return plain_nso(f.read())


def plain_nso(data):
    if len(data) < 0x100 or data[:4] != b'NSO0':
        return None
    flags = int.from_bytes(data[12:16], 'little')
    segs = nso_segments(data)
    if (nso_image_end(data, segs) > MAX_IMAGE_BYTES or any(mo + sz > MAX_IMAGE_BYTES for _, mo, sz in segs)
            or sum(sz for _, _, sz in segs) > MAX_IMAGE_BYTES):
        raise ValueError('declared module image exceeds the %d byte limit' % MAX_IMAGE_BYTES)
    for i, (fo, _, size) in enumerate(segs):
        if flags & (1 << i):
            size = int.from_bytes(data[0x60 + 4*i:0x64 + 4*i], 'little')
        if fo + size > len(data):
            raise ValueError('segment %d is cut short' % i)
    if flags & 7:
        sys.path.insert(0, HERE)
        from nso_unpack import unpack
        data, _ = unpack(data)
    return data


def layered_records(dump, mine, where='whole file', used=0):
    """The patch records (memory offsets) that turn the plain NSO `dump` into the plain NSO `mine` of the same build: changed bytes
    in text, rodata and data, and bytes past a segment's end when `mine`'s segment is longer (a cave, or .bss initial values). ->
    (records, None) or (None, why) when the layout differs (another memory offset, a shorter segment)."""
    a, b = nso_segments(dump), nso_segments(mine)
    recs = []
    for i, ((afo, amo, asz), (bfo, bmo, bsz)) in enumerate(zip(a, b)):
        seg = ('text', 'rodata', 'data')[i]
        if amo != bmo:
            return None, 'its %s starts at 0x%x, the game\'s at 0x%x' % (seg, bmo, amo)
        if bsz < asz:
            return None, 'its %s is shorter than the game\'s (0x%x bytes, not 0x%x)' % (seg, bsz, asz)
        old, new = dump[afo:afo + asz], mine[bfo:bfo + bsz]
        diff = (x for c in range(0, asz, PAGE) if old[c:c + PAGE] != new[c:c + PAGE]
                for x in range(c, min(c + PAGE, asz)) if old[x] != new[x])
        lo = None
        for x in diff:                   # runs of changed bytes, joined only within a word or the next one (an unchanged whole word
            if lo is None:               # between two runs splits them, so a main.sites site there is never touched)
                lo = hi = x
            elif (x >> 2) > (hi >> 2) + 1:
                used = patch_size(where, used + hi + 1 - lo)
                recs.append((amo + lo, bytes(new[lo:hi + 1])))
                lo = hi = x
            else:
                hi = x
        if lo is not None:
            used = patch_size(where, used + hi + 1 - lo)
            recs.append((amo + lo, bytes(new[lo:hi + 1])))
        if bsz > asz:
            used = patch_size(where, used + bsz - asz)
            recs.append((amo + asz, bytes(new[asz:bsz])))
    return recs, None


def collect_layered(game, dump_exefs, rules_by_mod, notes=None, modules_on=True, inputs=None):
    """The mods' whole exefs files ([mods] layered_exefs) against the dump's files in `dump_exefs`: ({module name: [(mod name, file,
    records)]}, {mod name: why it is left out}, stamp entries, {module name: (mod name, image end)} for files whose image (data + .bss) ends elsewhere than the game's: bigger or smaller, as Eden loads it). main.npdm is noted, not used: the runtime takes those values from its
    own [process] keys. `modules_on`: [mods] module_patches; off, a whole file other than main leaves its mod out."""
    inputs = inputs or ModInputs(game)
    picks = layered_picks(game, rules_by_mod, inputs)
    out, left, grows, stamp = {}, dict(inputs.errors), {}, []
    for n, mod, where, data in layered_files(picks, modules_on, stamp, left):
        if n == 'main.npdm':
            if notes is not None:
                notes.append('%s is not read: Obelisk Chamber takes the values main.npdm sets from its own [process] settings' % where)
            continue
        if n != 'main' and n in [m[1] for m in MODULES] and not modules_on:
            left.setdefault(mod, '%s is used only with [mods] module_patches on (it is off)' % where)
            continue
        if n not in [m[1] for m in MODULES]:
            left.setdefault(mod, '%s adds a code file the game doesn\'t have (%s); Obelisk Chamber builds only the game\'s own code '
                            'files' % (where, n))
            continue
        try:
            mine = plain_nso(data)
        except (Exception, SystemExit) as e:           # OSError, a bad header, or the lz4 / zbic decoder's own errors
            left.setdefault(mod, '%s cannot be read (%s)' % (where, e))
            continue
        dump = read_plain_nso(os.path.join(dump_exefs, n))
        if mine is None or dump is None:
            left.setdefault(mod, '%s is not an NSO' % where)
            continue
        if mine[0x40:0x60] != dump[0x40:0x60]:
            left.setdefault(mod, '%s is another build of %s (build ID %s, the game\'s is %s); Obelisk Chamber is built for the game\'s own '
                            'code, so it can only use a file of the same build' % (where, n, mine[0x40:0x54].hex().upper(),
                                                                                    dump[0x40:0x54].hex().upper()))
            continue
        try:
            recs, why = layered_records(dump, mine, where, inputs.expanded.get(mod, 0))
        except Fail as e:
            left.setdefault(mod, str(e))
            continue
        if recs is None:
            left.setdefault(mod, '%s: %s' % (where, why))
            continue
        inputs.expanded[mod] = inputs.expanded.get(mod, 0) + sum(len(b) for _, b in recs)
        name = next(m[0] for m in MODULES if m[1] == n)
        mine_end, dump_end = nso_image_end(mine, nso_segments(mine)), nso_image_end(dump, nso_segments(dump))
        if mine_end != dump_end:
            # an image (data + .bss) of another length, as Eden would load it: apply_mod_patches gives the module that .bss first (a
            # bigger one: the file's longer data goes in as .bss initial values; a smaller one: later modules move up in Eden's layout)
            grows[name] = (mod, mine_end)
            if notes is not None:
                notes.append('%s makes %s\'s image 0x%x bytes long (the game\'s is 0x%x)' % (where, n, mine_end, dump_end))
        if recs:
            out.setdefault(name, []).append((mod, where, recs))
            if notes is not None:
                notes.append('%s replaces %s (same build): its %d changed range(s) are applied as patches' % (where, n, len(recs)))
        elif notes is not None and mine_end == dump_end:      # only its .bss differs: the note above says what it changes
            notes.append('%s is the same as the game\'s %s' % (where, n))
    return out, left, stamp, grows


def apply_mod_patches(exefs, plain, build, patches, left_out, rules_by_mod, modules, mod_sites, notes, bss, grows=None,
                      replaced=None, checked_writes=None):
    """Writes the dump's NSOs (`exefs`) to `plain` and applies the mods' patches: main's (`patches`, `left_out`, `rules_by_mod` from
    collect_exefs_patches, `mod_sites`) and the other modules' (`modules`, collect_module_patches). A mod is applied whole or not at
    all across its modules, as for one module (a patch of a mod that goes wrong could leave the game in a state its author never
    tried): when a mod is left out of one module and its bytes went into another, the NSOs are written again without it. `notes`
    gets the notes of the last pass. `grows`: {module name: (mod name, image end)} (collect_layered): while that mod is in, the
    module's .bss is made to end there first (longer or shorter). -> ([mod names applied], {mod name: why it was left out}, {module name: patched ranges file})."""
    # a mod is applied whole or not at all, across all its modules: a mod left out of one module (when its patches are read, or
    # when they are written) is left out of every module, and the NSOs are written again without it
    PATCH_BLOCKERS.clear()
    drop = dict(left_out)
    for mname, (_, mleft, _) in modules.items():
        for n, why in mleft.items():
            if n not in drop:
                drop[n] = 'its %s patches: %s' % (mname, why)
                progress('verify', 0, 1, 'Note: %s left out: %s' % (n, drop[n]))
    while True:
        write_exefs(exefs, plain)
        for mname, (gmod, end) in (grows or {}).items():
            if gmod not in drop:
                grow_image(os.path.join(plain, next(m[1] for m in MODULES if m[0] == mname)), end)
        notes_now = list(notes)
        keep = [p for p in patches if p[0] not in drop]
        written = []
        if replaced is not None:
            replaced.clear()   # a mod rejected by another module leaves its hooks intact on the next pass
        if checked_writes is not None:
            checked_writes.clear()
        applied, refused = apply_exefs_patches(os.path.join(plain, 'main'), keep, mod_sites, rules_by_mod, notes_now, bss, 0,
                                               written, replaced, checked_writes)
        now = dict(refused)                  # this pass's refusals (a mod refused only because of another may pass next time)
        plain_ranges = {'main': write_plain_ranges(os.path.join(build, 'mod_patched.txt'), written)}
        mod_applied = set()
        for mname, (mp, _, mrules) in modules.items():
            k = next(i for i, m in enumerate(MODULES) if m[0] == mname)
            mpath = os.path.join(plain, MODULES[k][1])
            mkeep = [p for p in mp if p[0] not in drop and p[0] not in now]
            mapplied, mwritten = [], []
            if mkeep:
                unpack_nso(mpath)
                mapplied, mrefused = apply_exefs_patches(mpath, mkeep, (), mrules, notes_now, bss, k, mwritten)
                for n, why in mrefused.items():
                    now.setdefault(n, 'its %s patches: %s' % (mname, why))
            mod_applied.update(mapplied)
            plain_ranges[mname] = write_plain_ranges(os.path.join(build, 'mod_patched_%s.txt' % mname), mwritten, mname)
        # another pass only when a refused mod's bytes went in somewhere, or it grew a module's image; only those mods stay out for it
        grown_by = {g for g, _ in (grows or {}).values()}
        again = {n: why for n, why in now.items() if n in applied or n in mod_applied or n in grown_by}
        if not again:
            drop.update(now)
            break
        drop.update(again)
        for n in sorted(again):
            progress('verify', 0, 1, 'Note: %s is left out of every module: %s. Set up writes the patches again without it; '
                     'the notes above about it no longer apply' % (n, again[n]))
    notes[:] = notes_now
    applied = [n for n in applied if n not in drop] + sorted(n for n in mod_applied if n not in drop and n not in applied)
    # a whole file that changes only the module's size (its .bss) is applied too: the module now ends where the file does
    applied += sorted({m for m, _ in (grows or {}).values() if m not in drop and m not in applied})
    return applied, drop, plain_ranges


# ---- Eden's module layout for mod code ([mods] cross_file_jumps) ----------------------------------------------------------------------
# Eden loads the code files back to back: rtld, main, subsdk0..9, sdk, each at the previous one's end (loader/
# deconstructed_rom_directory.cpp; the size is data's end + .bss, page-aligned: loader/nso.cpp LoadModule; read in Eglantine, rules only),
# so a mod made on an emulator can branch, or build an address with ADR / ADRP, from one file into the next by a PC-relative offset.
# Here each module has its own far base (MODULES). Set up writes that layout for the lifter, which maps such targets in mod-patched
# code onto these bases (recomp/nxrecomp/program.py Env.pcrel), and lists the entries mod code reaches in other modules and in .data
# (an emulator runs code anywhere; the lifter lifts .text and the entries it is given), so each module's lift knows them.
EMULATOR_LOAD_ORDER = ['rtld', 'main', 'subsdk0', 'subsdk1', 'subsdk2', 'sdk']   # the load order, for the modules this game has


def cross_file_jumps_on(game):
    """[mods] cross_file_jumps (off switch, default on): mod code is lifted for Eden's module layout, as described above. Off: PC-relative
    targets in mod code stay as they are (a branch out of its module traps) and no entries are found in other modules or in .data."""
    return game_setting(game, 'mods', 'cross_file_jumps', 'true').lower() not in ('0', 'false', 'off', 'no')


def emulator_file_layout(plain):
    """[(module name, our base, Eden offset, image size)] for the patched NSOs in `plain`, in Eden's load order. Offsets are from rtld's
    start: only the distances between modules matter for PC-relative code."""
    out, off = [], 0
    for name in EMULATOR_LOAD_ORDER:
        m = next(m for m in MODULES if m[0] == name)
        path = os.path.join(plain, m[1])
        if not os.path.isfile(path):
            continue
        with open(path, 'rb') as f:
            data = f.read()
        size = nso_image_end(data, nso_segments(data))
        out.append((name, m[2], off, size))
        off += size
    return out


def write_emulator_file_layout(path, layout):
    with open(path, 'w', encoding='utf-8') as f:
        f.write("# Eden's module layout (name, our base, Eden offset, image size), written by Set up for the lifter's --layout\n")
        f.writelines('%s %x %x %x\n' % m for m in layout)
    return path


def map_cross_file_target(layout, base, pc, target):
    """recomp/nxrecomp/program.py Env.pcrel for Set up: `target` of the instruction at `pc` in the module at `base`, mapped onto our
    bases when it leaves that module in Eden's layout. -> (module name, address) or (None, target) when no module holds it."""
    me = next((m for m in layout if m[1] == base), None)
    if me is not None and base <= target < base + me[3]:
        return me[0], target
    if me is None:
        return None, target
    t = me[2] + (pc - base) + (target - pc)
    for name, b, off, size in layout:
        if off <= t < off + size:
            return name, b + (t - off)
    return None, target


def pcrel_targets(w, pc, next_words=()):
    """The PC-relative targets an instruction word at pc makes: [('branch', target)] for B, BL, B.cond, CBZ / CBNZ, TBZ / TBNZ;
    [('addr', target)] for ADR, and for ADRP for each ADD (64-bit, immediate) of the same register within `next_words` (the next
    instructions, as words) up to where the register may stop holding the page (may_write_reg), as recomp/nxrecomp/program.py
    adrp_add_targets reads it."""
    if w & 0x7C000000 == 0x14000000:                                   # B / BL
        return [('branch', pc + sext(w & 0x3FFFFFF, 26) * 4)]
    if w & 0xFF000010 == 0x54000000:                                   # B.cond
        return [('branch', pc + sext((w >> 5) & 0x7FFFF, 19) * 4)]
    if w & 0x7E000000 == 0x34000000:                                   # CBZ / CBNZ
        return [('branch', pc + sext((w >> 5) & 0x7FFFF, 19) * 4)]
    if w & 0x7E000000 == 0x36000000:                                   # TBZ / TBNZ
        return [('branch', pc + sext((w >> 5) & 0x3FFF, 14) * 4)]
    if w & 0x1F000000 == 0x10000000:                                   # ADR / ADRP
        imm = sext(((w >> 29) & 3) | (((w >> 5) & 0x7FFFF) << 2), 21)
        if not w & 0x80000000:
            return [('addr', pc + imm)]
        rd, page = w & 31, (pc & ~0xFFF) + (imm << 12)
        out = []
        for x in next_words:
            if x & 0xFFC00000 == 0x91000000 and (x >> 5) & 31 == rd:
                out.append(('addr', page + ((x >> 10) & 0xFFF)))
                if x & 31 == rd:
                    break
            elif may_write_reg(x, rd):
                break
        return out
    return []


def mod_code_entries(plain, layout, ranges):
    """The function entries mod code reaches that each module's lift must list ([mods] cross_file_jumps): {module name: [(entry, end)]}
    (absolute addresses; end 0 for an entry in .text, where the lifter finds its end). `ranges`: {module name: [(lo, hi)]} the bytes
    the applied mods patched (memory offsets, write_plain_ranges). Scanned: every patched word in .text, then the code a branch reaches
    in a patched range of .data (an emulator runs it; here it becomes a code range ending where that patched range ends). Kept: a
    branch or address into another module's .text (mapped through Eden's layout), and a branch into a patched range of any module's
    .data; an ADR directly followed by B or BR (a call made by hand, the routine returning with BR of that register) counts as a branch. A branch inside a module's own .text is left to the lifter's own discovery, as before."""
    mods = {}
    for name, base, _, _ in layout:
        path = os.path.join(plain, next(m[1] for m in MODULES if m[0] == name))
        with open(path, 'rb') as f:
            data = f.read()
        segs = nso_segments(data)
        mem = bytearray(nso_image_end(data, segs))
        for fo, mo, sz in segs:
            mem[mo:mo + sz] = data[fo:fo + sz]
        rs = sorted(((lo & ~3) + base, ((hi + 3) & ~3) + base) for lo, hi in ranges.get(name, ()))
        merged = []
        for lo, hi in rs:
            if merged and lo <= merged[-1][1]:
                merged[-1] = (merged[-1][0], max(merged[-1][1], hi))
            else:
                merged.append((lo, hi))
        mods[name] = (base, mem, segs, merged)
    out = {}

    def patched_run(name, a):
        for lo, hi in mods[name][3]:
            if lo <= a < hi:
                return lo, hi
        return None

    def in_text(name, a):
        base, _, segs, _ = mods[name]
        return segs[0][1] <= a - base < segs[0][1] + segs[0][2]   # text (Set up has grown it over every cave a mod wrote)

    def word(name, a):
        base, mem = mods[name][0], mods[name][1]
        return int.from_bytes(mem[a - base:a - base + 4], 'little') if base <= a <= base + len(mem) - 4 else None

    def is_hand_call(name, base, pc, w, after):
        """A call made by hand (the Chore-less mod's `adr x15, ret; b routine` ... `br x15`, and `adr x13, ret; br x16` ... `br x13`):
        the ADR's target is a return point, code reached only by an indirect branch. B form: the routine B reaches (following up to 4
        further B's, 256 words each) must end with BR of the ADR's register, read past inner calls made by hand (ADR; BR of another
        register, as Chore-less's routine at sdk+0x1104108 makes); an `adr x0, table; b helper` tail call passing an address does not. BR form (routine unknown): the target must lie just after the BR (within 16 words)."""
        rd = w & 31
        imm = sext(((w >> 29) & 3) | (((w >> 5) & 0x7FFFF) << 2), 21)
        if after & 0xFFFFFC1F == 0xD61F0000:                           # BR
            return pc + 4 < pc + imm <= pc + 4 + 64
        if after & 0xFC000000 != 0x14000000:                           # not B
            return False
        mname, a = map_cross_file_target(layout, base, pc + 4, pc + 4 + sext(after & 0x3FFFFFF, 26) * 4)
        for _ in range(5):
            if mname is None:
                return False
            prev = None
            for _ in range(256):
                x = word(mname, a)
                if x is None:
                    return False
                if x & 0xFFFFFC1F == 0xD61F0000:                       # BR xN
                    if (x >> 5) & 31 == rd:
                        return True
                    if prev is None or prev & 0x9F000000 != 0x10000000 or prev & 31 == rd:
                        return False                                   # not an inner call made by hand (ADR; BR), or it reuses rd
                    # an inner call: read on at its return point (the inner ADR's target, in this module)
                    a, prev = a - 4 + sext(((prev >> 29) & 3) | (((prev >> 5) & 0x7FFFF) << 2), 21), None
                    continue
                if x & 0xFFFFFC1F == 0xD65F0000:                       # RET
                    return False
                if x & 0xFC000000 == 0x14000000:                       # B: follow it
                    mname, a = map_cross_file_target(layout, mods[mname][0], a, a + sext(x & 0x3FFFFFF, 26) * 4)
                    break
                a, prev = a + 4, x
            else:
                return False
        return False

    todo = []                             # (module, lo, hi) stretches of mod code to scan
    for name, (base, mem, segs, merged) in mods.items():
        for lo, hi in merged:
            if in_text(name, lo):
                todo.append((name, lo, hi))
    seen = set()
    while todo:
        name, lo, hi = todo.pop()
        if (name, lo) in seen:
            continue
        seen.add((name, lo))
        base, mem = mods[name][0], mods[name][1]
        data_code, stops, stop_end = not in_text(name, lo), False, hi
        for pc in range(lo, min(hi, base + len(mem) - 3), 4):
            if data_code and stops:
                stop_end = pc             # code in .data is read from its entry to its first B / RET / BR, not into the data after it
                break
            w = int.from_bytes(mem[pc - base:pc - base + 4], 'little')
            stops = (w & 0xFC000000 == 0x14000000 or w & 0xFE1FFC1F == 0xD61F0000) and w & 0xFFFFFC1F != 0xD63F0000   # B, BR, RET
            nxt = [int.from_bytes(mem[q - base:q - base + 4], 'little') for q in range(pc + 4, min(pc + 36, base + len(mem) - 3), 4)]
            hand_call = w & 0x9F000000 == 0x10000000 and bool(nxt) and is_hand_call(name, base, pc, w, nxt[0])
            for kind, t in pcrel_targets(w, pc, nxt):
                if hand_call:
                    kind = 'branch'
                tm, a = map_cross_file_target(layout, base, pc, t)
                if tm is None or a & 3:
                    continue
                if in_text(tm, a):
                    if tm != name or hand_call:   # a return point in the same .text: discovery sees no branch to it either
                        out.setdefault(tm, {}).setdefault(a, 0)
                    continue
                run = patched_run(tm, a) if kind == 'branch' else None
                if run is not None:                                    # code a mod wrote in .data
                    out.setdefault(tm, {}).setdefault(a, run[1])
                    todo.append((tm, a, run[1]))
        if data_code and lo in out.get(name, {}):
            out[name][lo] = stop_end      # the lifter lifts [entry, end): only the code, not the data after it
    return {name: sorted(es.items()) for name, es in out.items()}


def read_plain_ranges(path):
    """write_plain_ranges' file back: [(lo, hi)] memory offsets."""
    out = []
    with open(path, encoding='utf-8') as f:
        for line in f:
            t = line.split('#', 1)[0].split()
            if len(t) >= 2:
                out.append((int(t[0], 16), int(t[1], 16)))
    return out


def write_mod_entries(path, entries, module):
    with open(path, 'w', encoding='utf-8') as f:
        f.write('# entries mod code reaches in %s (entry [end]; Eden layout, [mods] cross_file_jumps), written by Set up for --entries\n' % module)
        f.writelines(('%x %x\n' % (a, e)) if e else ('%x\n' % a) for a, e in entries)
    return path


def grow_image(path, end):
    """Gives the NSO at `path` the .bss (header 0x3C) that makes its image (data + .bss, page-aligned) end at `end`: longer, or shorter
    for a whole file with a smaller .bss (never below data's end), as Eden loads that file."""
    with open(path, 'rb') as f:
        data = bytearray(f.read())
    segs = nso_segments(data)
    data_end = segs[2][1] + segs[2][2]
    if nso_image_end(data, segs) != end:
        data[0x3C:0x40] = max(0, end - data_end).to_bytes(4, 'little')
        tmp = path + '.tmp'
        with open(tmp, 'wb') as f:
            f.write(data)
        os.replace(tmp, path)


def write_plain_ranges(path, written, module='main'):
    """The bytes the applied mods patched in main, as merged word-aligned `lo hi` memory offsets (hex), for the lifter's --plain: the
    functions holding them are lifted without the flags and tregs optimizations (recomp/nxrecomp/program.py Env.plain), because
    hand-written mod code need not keep the AAPCS64 those assume (a stub reached by BL that takes x9..x11 or returns in w16, a loop
    split over two stubs with its flags live across the B). `written`: [(memory offset, length)] as apply_exefs_patches wrote them,
    so a record that was not written (its IPS file dropped, past the image, its mod left out) is not counted. `module`: the NSO's
    name, for the file's header. -> the path, or None when no mod patched it (the file is removed)."""
    rs = sorted((off & ~3, (off + n + 3) & ~3) for off, n in written if n)
    merged = []
    for lo, hi in rs:
        if merged and lo <= merged[-1][1]:
            merged[-1][1] = max(merged[-1][1], hi)
        else:
            merged.append([lo, hi])
    if not merged:
        if os.path.isfile(path):
            os.remove(path)
        return None
    with open(path, 'w') as f:
        f.write('# bytes the installed mods patched in %s (memory offsets): lifted without flags / tregs\n' % module)
        f.writelines('%x %x\n' % (lo, hi) for lo, hi in merged)
    return path


LIFT_INPUT_FLAGS = ('--sites', '--plain', '--layout', '--entries')
LIFT_IDLE = 900     # seconds without a line from the lifter before it counts as stalled: discovery and the text phase print every
                    # tenth of their work; the single-process analysis before them prints nothing until it ends
LIFT_TRIES = 3


def lift_args(name, exefs, out, jobs, sites, plain_ranges=None, layout=None, entries=None, facts=None):
    """The lifter's arguments for module `name` (lift; lift_keys hashes the same list, so an argument added here is in both). facts: where
    the lift of main saves what it learned, for mod swaps (build_swap)."""
    if not isinstance(plain_ranges, dict):
        plain_ranges = {'main': plain_ranges} if plain_ranges else {}
    _, nso, base, index, shards = next(m for m in MODULES if m[0] == name)
    args = ['lift', os.path.join(exefs, nso), out, '--name', name, '--base', hex(base), '--shards', str(module_shards(name, shards)),
            '--jobs', str(jobs), '--game', 'fefw', '--index', str(index)]
    if name == 'main':
        args += ['--sites', sites]
    if plain_ranges.get(name):
        args += ['--plain', plain_ranges[name]]
        if layout:
            args += ['--layout', layout]
    if (entries or {}).get(name):
        args += ['--entries', entries[name]]
    if name == 'main' and facts is not None:
        args += ['--facts', facts]
    return args


def hashed_args(args):
    """args with each input file named after a LIFT_INPUT_FLAGS flag replaced by the hash of its contents."""
    return [sha256(a) if i and args[i - 1] in LIFT_INPUT_FLAGS and os.path.isfile(a) else a for i, a in enumerate(args)]


class HookWarnings(set):
    """Pairs of (hook, function) reported by the lifter. A restarted lift can report the same hook twice."""
    def collect(self, line):
        m = re.search(r'hook not called on every path: midhook 0x([0-9a-fA-F]+) in the function at 0x([0-9a-fA-F]+)', line)
        if m:
            self.add((int(m[1], 16), int(m[2], 16)))

    def restore(self, pairs):
        for pair in pairs if isinstance(pairs, list) else ():
            if isinstance(pair, list) and len(pair) == 2 and all(isinstance(pc, int) for pc in pair):
                self.add(tuple(pair))

    def with_owners(self, patches, applied):
        # The lifter only gives us the function's start. Only attribute a patch if it is unambiguous before the hook.
        base = MODULES[0][2]
        for hook, fn in sorted(self):
            owners = {name for name, _, records in patches if name in applied
                      for off, data in records if base + off < hook and base + off + len(data) > fn}
            yield hook, fn, owners.pop() if len(owners) == 1 else 'another mod'


def lift(runner, exefs, gen, jobs, sites, plain_ranges=None, layout=None, entries=None, kept=(), facts=None, keys=None, hooks=None):
    """One lifter process per module (the lifter itself runs `jobs` worker processes); main with the site list `sites`; each module
    with the ranges the mods patched in it (`plain_ranges`: {module name: path} from write_plain_ranges, or main's path alone), and
    with [mods] cross_file_jumps Eden's module layout (`layout`: path, write_emulator_file_layout) and the entries found in mod code (`entries`:
    {module name: path}, write_mod_entries) when there are any. The modules in `kept` (kept_objects) are left out. facts: main's lift also
    saves what it learned there, recorded with main's lift key (facts_saved)."""
    for k, (name, nso, base, index, shards) in enumerate(MODULES):
        if name in kept:
            continue
        out = os.path.join(gen, name)
        marker = os.path.join(out, '.lifted')
        args = lift_args(name, exefs, out, jobs, sites, plain_ranges, layout, entries, facts)
        saves = name == 'main' and facts is not None
        # the marker holds what the module was lifted from: the arguments, with each input file's contents hashed (the Set up stamp
        # does not cover the files Set up itself writes, such as the mod entries of [mods] cross_file_jumps); any change lifts it again
        # The positional NSO path can stay the same across two refused mod swaps. Its hash is in the module key.
        key = hashed_args(args) + [keys[name] if keys else sha256(os.path.join(exefs, nso))]
        warnings = hooks if name == 'main' and hooks is not None else HookWarnings()
        saved = read_json(marker)
        if isinstance(saved, dict) and saved.get('key') == key and (not saves or facts_saved(facts, keys[name])):
            warnings.restore(saved.get('hooks'))
            continue
        progress('lift', k, len(MODULES), 'Translating the game code: %s (%d of %d)' % (name, k + 1, len(MODULES)))
        if os.path.isdir(out):
            shutil.rmtree(out)
        os.makedirs(out)
        cmd = [sys.executable, '-I', '-X', 'utf8', os.path.abspath(__file__), '--lift-one', json.dumps(args)]
        # the lifter's process pool has been seen to stop making progress at random on one PC (the same input lifts in seconds
        # when started again, and the output does not depend on the run): a lift that prints nothing for LIFT_IDLE seconds
        # is stopped and started again, LIFT_TRIES times in all
        # Normal priority, unlike the compilers: beside 24 busy normal-priority workers, a below-normal lift of main had not finished
        # after 15 minutes (the test's own limit), where a normal one took 2 to 4 (i7-13700K; about 45 s on a quiet PC)
        for attempt in range(LIFT_TRIES):
            rc, tail = runner.run(cmd, cwd=RECOMP, idle=LIFT_IDLE, priority=NORMAL, on_line=warnings.collect)
            if rc != STALLED:
                break
            progress('lift', k, len(MODULES), 'Translating %s stopped making progress: starting it again (%d of %d)'
                     % (name, attempt + 2, LIFT_TRIES))
            shutil.rmtree(out, ignore_errors=True)
            os.makedirs(out, exist_ok=True)
        if rc == STALLED:
            raise Fail('Translating %s stopped making progress %d times. Close other programs and press Set up again.' % (name, LIFT_TRIES))
        if rc != 0:
            raise Fail('Translating %s failed (exit %d):\n%s' % (name, rc, tail))
        if saves:
            write_json(facts + '.json', {'lift': keys[name], 'sha256': sha256(facts)})
        write_json(marker, {'key': key, 'hooks': sorted(warnings)})
    progress('lift', len(MODULES), len(MODULES), 'Game code translated')


def free_memory():
    """Available physical memory in bytes, or None."""
    if not WINDOWS:
        try:
            with open('/proc/meminfo') as f:
                for line in f:
                    if line.startswith('MemAvailable:'):
                        return int(line.split()[1]) * 1024
        except (OSError, ValueError, IndexError):
            pass
        return None
    try:
        class MS(ctypes.Structure):
            _fields_ = [('len', ctypes.c_uint32), ('load', ctypes.c_uint32)] + [(n, ctypes.c_uint64) for n in
                        ('total', 'avail', 'pagetotal', 'pageavail', 'virttotal', 'virtavail', 'extavail')]
        m = MS(len=ctypes.sizeof(MS))
        return m.avail if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)) else None
    except (AttributeError, OSError):
        return None


GROW_SECS = 10   # how long a compiler that just started is taken to need to reach the memory it will use


def owed_memory(per_job, starts, now):
    """The memory the running compilers have yet to take: all of per_job for one that just started, none after GROW_SECS."""
    return sum(per_job * max(0.0, 1 - (now - t) / GROW_SECS) for t in starts)


# First errors that say what went wrong, and it was not the hardware: memory ran short (clang's exit code 541541187, Windows' and
# Linux's words for it, Linux's out-of-memory killer), the disk was full, or another program held a file.
NOT_THE_PC = ('541541187', 'out of memory', 'outofmemory', 'bad_alloc', 'not enough memory', 'paging file', '(exit -9)', 'no space',
              'not enough space', 'disk full', 'access is denied', 'accessdenied', 'permission denied', 'used by another process')


def retried_note(retried, total):
    """What to say about files that failed to compile and built on the second try. retried: [(name, the first error)].
    -> (log lines, the warning or None). Running short of memory is expected on small PCs; anything else is not: a compiler
    crash that does not repeat is an early sign of unstable memory or processor settings."""
    lines, odd = [], []
    for name, err in retried:
        lines.append('%s only compiled on the second try. The first time:' % name)
        lines += ['  ' + l for l in err.splitlines()[:6]]
        low = err.lower()
        if not any(w in low for w in NOT_THE_PC):
            odd.append(name)
    if not odd:
        return lines, None
    return lines, ('%d of %d files of the game code only compiled on the second try (%s%s). That can mean this PC is unstable: '
                   'check overclocking and memory settings (XMP / EXPO). setup.log has the errors.'
                   % (len(odd), total, ', '.join(odd[:3]), ', ...' if len(odd) > 3 else ''))


def pgo_gen_skip(src):
    """--pgo-gen: units built without instrumentation. clang's instrumented compile of the unit holding the lifted original of the
    game's zstd decoder (the NX_ORIG fallback of nx_hle_zstd_multiframe, one huge function) ran for over 45 CPU-minutes without
    finishing (perf/codegen, 13 Nov); that code runs only when the native decoder declines, so it needs no profile."""
    try:
        with open(src, encoding='utf-8', errors='replace') as f:
            return 'nx_hle_zstd_multiframe' in f.read()
    except OSError:
        return False


# The objects of the lifted code are kept in <game>/build/objcache/<module> from one build to the next, as
# <unit>.<object_key>.<hash of the object>.o: most releases that make Set up build again change few of the generated files, or none.
def compile_inputs(runner, env, variant):
    """What every object depends on besides its module's generated files: Zig, the flags and the shared headers."""
    rc, version = runner.run([ZIG, 'version'], env=env)
    if rc != 0:
        raise Fail('The bundled compiler does not run (exit %d):\n%s' % (rc, version))
    shared = [version, cxxflags(variant), tree_hash(RECOMP, ['include'])]
    if WINE:
        shared.append(['proton', PROTON_FORMAT])
    return shared


def object_key(shared, headers, src):
    """The name part that says what an object was built from: shared (compile_inputs), the module's generated headers (every
    file the lifter wrote there that is not a unit; module_headers) and the unit's source."""
    return hashlib.sha256(json.dumps([shared, headers, sha256(src)]).encode()).hexdigest()[:16]


def module_headers(d):
    return [(f, sha256(os.path.join(d, f))) for f in sorted(os.listdir(d)) if not f.endswith('.cpp') and f != '.lifted']


def cached_objects(d):
    """{(unit, key): path} of the objects in d that are still what was written (a power loss can leave a renamed file short or
    zeroed); the rest, and the half-written files of a stopped build, are removed."""
    found = {}
    for f in os.listdir(d):
        path = os.path.join(d, f)
        parts = f.split('.')
        try:
            if len(parts) == 4 and parts[3] == 'o' and sha256(path)[:12] == parts[2]:
                found[parts[0], parts[1]] = path
            else:
                os.remove(path)
        except OSError:                  # held open (an antivirus): not used this time
            pass
    return found


def prune_objects(cache, objects):
    """After a successful link: remove the objects this build did not use."""
    keep = {os.path.normcase(p) for paths in objects.values() for p in paths}
    for name, _, _, _, _ in MODULES:
        d = os.path.join(cache, name)
        for f in os.listdir(d):
            path = os.path.join(d, f)
            if os.path.normcase(path) not in keep:
                try:
                    os.remove(path)
                except OSError:          # held open (an antivirus): the next build removes it
                    pass


# A release that changes only the runtime or the files of the link step (tool_stamp: 'runtime', 'sdk') leaves the lifted code as it
# was, and a mod's hook sites or patches change only the modules they are in (mostly main), yet Set up used to lift all six
# modules again just to find their objects already in the cache (the generated sources are deleted after each build). So a finished
# build records per module what its objects were made from in <objcache>/units.json, and a later build neither lifts nor compiles
# the modules whose inputs are the same; when that is all of them it goes straight to the link.
UNITS_FORMAT = 2


def lift_keys(exefs, sites, plain_ranges=None, layout=None, entries=None, facts=False):
    """{module: everything the lifter's output for it depends on, as one hash}: the lifter with its headers and game files (LIFTER),
    this script (which writes the lifter's arguments and input files), the Python and capstone that run it, NXRECOMP_* settings in
    the environment, main's build ID (the game config picks its lists by it for every module: Config.for_input), and the module's own
    lifter arguments (lift_args) with its NSO as lifted (after the mods' patches) and every input file hashed. Output folders and
    the job count do not change the output and are left out."""
    try:
        from importlib import metadata
        capstone = metadata.version('capstone')
    except Exception:                    # not installed or unreadable: the lifter fails on its own if it needs it
        capstone = None
    main_nso = os.path.join(exefs, 'main')
    build_id = None
    if os.path.isfile(main_nso):
        with open(main_nso, 'rb') as f:
            build_id = f.read(0x60)[0x40:].hex()
    common = [UNITS_FORMAT, tree_hash(RECOMP, LIFTER), sha256(os.path.abspath(__file__)), list(sys.version_info[:3]), capstone,
              sorted((k, v) for k, v in os.environ.items() if k.upper().startswith('NXRECOMP')), build_id]
    keys = {}
    for name, nso, _, _, _ in MODULES:
        args = hashed_args(lift_args(name, exefs, '', 0, sites, plain_ranges, layout, entries, '' if facts else None))
        nso_path = os.path.join(exefs, nso)
        args[1] = sha256(nso_path) if os.path.isfile(nso_path) else None
        if name == 'main' and checks_renderer():
            args += [sha256(HOOK_CHECK), sha256(os.path.join(SDK, 'fefw_rt_api.h'))]
        keys[name] = hashlib.sha256(json.dumps(common + [args]).encode()).hexdigest()
    return keys


def kept_objects(cache, keys, shared):
    """{module: [object paths]} for the modules the last finished build lifted from the same inputs (lift_keys) and compiled with
    the same compiler, flags and headers (compile_inputs), and whose objects are all still intact. The others are lifted and compiled."""
    rec = read_json(os.path.join(cache, 'units.json'))
    if not isinstance(rec, dict) or rec.get('format') != UNITS_FORMAT or rec.get('shared') != shared or not isinstance(rec.get('modules'), dict):
        return {}
    objects = {}
    for name, _, _, _, _ in MODULES:
        d = os.path.join(cache, name)
        m = rec['modules'].get(name)
        if not isinstance(m, dict) or m.get('lift') != keys[name] or not os.path.isdir(d):
            continue
        names = m.get('objects')
        if name == 'main' and checks_renderer():
            if not isinstance(names, list) or not m.get('renderer') or m.get('record') != renderer_units_key(keys[name], names, m['renderer']):
                continue
            if not all(isinstance(n, str) for n in names) or sum(n.startswith('renderer_hooks.') for n in names) != 1:
                continue
        if names and isinstance(names, list) and set(names) <= {os.path.basename(p) for p in cached_objects(d).values()}:
            objects[name] = [os.path.join(d, n) for n in names]
    return objects


def modules_to_keep(build, cache, keys, shared):
    """kept_objects, or nothing when this build is to lift everything: FEFW_BUILD_ALWAYS_LIFT, or no done.json (the launcher's
    "Rebuild the game code" moves it aside). The record goes then too: the launcher puts done.json back when such a build is
    paused or fails, and the next one must not keep the modules the player wanted lifted again."""
    always = os.environ.get('FEFW_BUILD_ALWAYS_LIFT', '').strip() not in ('', '0')
    if not always and os.path.isfile(os.path.join(build, 'done.json')):
        return kept_objects(cache, keys, shared)
    try:
        os.remove(os.path.join(cache, 'units.json'))
    except OSError:                      # there is none, or an antivirus holds it: this build lifts everything all the same
        pass
    return {}


def renderer_units_key(lift, names, result):
    """Keep the record with its exact set of compiled shards under the selected lift."""
    return hashlib.sha256(json.dumps([lift, names, result]).encode()).hexdigest()


def write_units(cache, keys, shared, objects, renderer, hooks=()):
    """Record what the objects of a finished build were made from (kept_objects)."""
    modules = {n: {'lift': keys[n], 'objects': sorted(os.path.basename(p) for p in ps)} for n, ps in objects.items()}
    if hooks and 'main' in modules:
        modules['main']['hooks'] = sorted(hooks)
    if checks_renderer() and 'main' in modules:
        modules['main']['renderer'] = renderer
        modules['main']['record'] = renderer_units_key(keys['main'], modules['main']['objects'], renderer)
    write_json(os.path.join(cache, 'units.json'), {'format': UNITS_FORMAT, 'shared': shared, 'modules': modules})


def compile_all(runner, gen, cache, jobs, env, variant, kept=None):
    """Compile every unit that has no object in the cache yet -> {module: [object paths]} for link. The modules in `kept`
    (kept_objects) were not lifted: their objects are taken as they are."""
    kept = kept or {}
    units = []
    for name, _, _, _, shards in MODULES:
        if name in kept:
            continue
        d = os.path.join(gen, name)
        for f in sorted(os.listdir(d)):
            if f.endswith('.cpp'):
                units.append((name, os.path.join(d, f)))
    total = len(units)
    shared = compile_inputs(runner, env, variant)
    headers, cached = {}, {}
    for name, _, _, _, _ in MODULES:
        if name in kept:
            continue
        d = os.path.join(cache, name)
        os.makedirs(d, exist_ok=True)
        cached[name] = cached_objects(d)
        headers[name] = module_headers(os.path.join(gen, name))
    objects = {name: list(kept.get(name, ())) for name, _, _, _, _ in MODULES}
    todo = []
    for name, src in units:
        unit = os.path.basename(src)[:-4]
        key = object_key(shared, headers[name], src)
        if (unit, key) in cached[name]:
            objects[name].append(cached[name][unit, key])
        else:
            todo.append((name, src, os.path.join(cache, name, '%s.%s' % (unit, key))))
    done = total - len(todo)
    if done:
        print('%d of %d units are unchanged since an earlier build: their objects are reused' % (done, total), flush=True)
    progress('compile', done, total, 'Compiling: %d of %d' % (done, total))
    # biggest first, so the long ones do not end up last on a single core
    todo.sort(key=lambda t: -os.path.getsize(t[1]))

    def one(t):
        name, src, stem = t
        tmp = stem + '.o.tmp'
        cmd = compiler('c++', cxxflags(variant)) + ['-I', os.path.join(RECOMP, 'include'), '-I', os.path.dirname(src), '-c', src, '-o', tmp]
        if os.path.basename(src) == 'renderer_hooks.cpp':
            cmd += ['-I', SDK]
        if PGO['gen'] and pgo_gen_skip(src):     # see pgo_gen_skip
            cmd = [x for x in cmd if x not in ('-fprofile-generate',)]
        rc, tail = runner.run(cmd, env=env)
        if rc != 0:
            return Crashed('Compiling %s/%s failed (exit %d):\n%s' % (name, os.path.basename(src), rc, tail))
        try:
            o = '%s.%s.o' % (stem, sha256(tmp)[:12])
            replace_retry(tmp, o)
            objects[name].append(o)
        except OSError as e:     # a failed unit, retried one at a time below, not an abort of the whole build
            return 'Compiling %s/%s: %s' % (name, os.path.basename(src), e)
        return None

    # a big unit takes a GB or two in clang; with too many at once memory runs out and clang dies on every unit with
    # exit 541541187 (0x20474343: an uncaught C++ exception, std::bad_alloc)
    # ponytail: 2 GiB per job is a guess from the unit sizes; measure if machines with plenty of RAM get capped
    # The free memory is looked at again before every start, not once at the beginning: a player who closes a browser while the
    # build runs gets the extra jobs, and one who opens something big gets fewer new ones (running jobs are never stopped).
    # At most one job is started per second, because a job that just started has not taken its memory yet.
    per_job = int(TUNE['job_gib'] * (1 << 30))   # build_options.json job_gib (the release: 2)
    failed = []                          # [(unit, its first error, or None when the compiler worked and the file system did not)]
    queue = list(todo)
    limited = False                      # the last start was held back by low memory
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        pending, started = {}, {}
        try:
            while queue or pending:
                if queue and len(pending) < jobs:
                    avail = free_memory()
                    # one job always runs, whatever the memory
                    held = (bool(pending) and avail is not None
                            and avail - owed_memory(per_job, [started[f] for f in pending], time.monotonic()) < per_job)
                    if not held:
                        t = queue.pop(0)
                        f = ex.submit(one, t)
                        pending[f], started[f] = t, time.monotonic()
                    if held != limited:
                        limited = held
                        progress('compile', done, total, 'Compiling: %d of %d%s' % (done, total, ' (free memory is low, %d at a time)' % len(pending) if limited else ''))
                # wake up soon to look at the memory again while jobs are held back or can still be added
                room = bool(queue) and len(pending) < jobs
                fin, _ = wait(pending, timeout=1.0 if room else None, return_when=FIRST_COMPLETED)
                for f in fin:
                    t = pending.pop(f)
                    if f.result():
                        failed.append((t, f.result() if isinstance(f.result(), Crashed) else None))
                        continue
                    done += 1
                    progress('compile', done, total, 'Compiling: %d of %d%s' % (done, total, ' (free memory is low, %d at a time)' % max(1, len(pending)) if limited else ''))
        except BaseException:
            for f in pending:
                f.cancel()
            raise
    retried = []
    for t, first in failed:              # again one at a time with all the memory: only a failure here is real
        err = one(t)
        if err:
            for l in retried_note(retried, total)[0]:     # what the earlier second tries said first
                print(l, flush=True)
            raise Fail(err)
        if first:
            retried.append(('%s/%s' % (t[0], os.path.basename(t[1])), first))
        done += 1
        progress('compile', done, total, 'Compiling: %d of %d' % (done, total))
    lines, warning = retried_note(retried, total)
    for l in lines:
        print(l, flush=True)
    if warning:
        say('warn', warning)
    return objects


def replace_retry(src, dst):
    """os.replace, retried for a few seconds: an antivirus scanning a freshly written file holds it open (PermissionError)."""
    retry_held(os.replace, src, dst)


def retry_held(action, *args, **kwargs):
    delay = 0.1
    while True:
        try:
            return action(*args, **kwargs)
        except PermissionError:
            if delay > 3.2:
                raise
            time.sleep(delay)
            delay *= 2


def check_elf_exec(exe):
    """The Linux ObeliskChamber must be a non-PIE executable (ELF type ET_EXEC): the static data and the brk heap are then below 39 bits, where
    host pointers that reach the guest (IPC descriptors) must stay. Reads the ELF header; no tool needed."""
    with open(exe, 'rb') as f:
        h = f.read(20)
    if h[:4] != b'\x7fELF' or h[4] != 2:
        raise Fail('ObeliskChamber is not a 64-bit ELF file')
    if int.from_bytes(h[16:18], 'little') != 2:
        raise Fail('ObeliskChamber was linked as a position-independent executable (ELF type %d, not EXEC)' % int.from_bytes(h[16:18], 'little'))


def clear_high_entropy_va(exe):
    """ObeliskChamber.exe keeps host allocations low (the guest ranges at 0x71_0000_0000 must stay free): no high-entropy ASLR,
    as /HIGHENTROPYVA:NO does for the clang-cl build. zig's linker has no flag for it, so clear the PE bit."""
    with open(exe, 'r+b') as f:
        f.seek(0x3c)
        pe = int.from_bytes(f.read(4), 'little')
        f.seek(pe + 24)
        if f.read(2) != b'\x0b\x02':
            raise Fail('ObeliskChamber.exe is not a PE32+ image')
        off = pe + 24 + 70
        f.seek(off)
        dc = int.from_bytes(f.read(2), 'little') & ~0x20
        f.seek(off)
        f.write(dc.to_bytes(2, 'little'))


# The first link with an empty Zig cache builds Zig's own Windows libraries (libc++, compiler-rt, MinGW's start code), which took 66 to
# 109 s of a link command that takes 0.5 s once they are there (i7-13700K, 3 runs each). Zig keeps them in its global cache, about
# 100 MB: <game>/build/zig-cache, which stays from one build to the next. What it caches per build goes to build/zig-local, deleted
# with the other build files.
def open_zig_cache(build, version):
    """Get <game>/build/zig-cache and zig-local ready for a build -> whether zig-cache holds libraries from before. It is emptied when
    another package's Zig filled it (another version, folder or unpacking: Zig would build its libraries again beside the old ones),
    and when there is no finished build (build/done.json), so the launcher's Rebuild makes them again too."""
    d = os.path.join(build, 'zig-cache')
    mark = os.path.join(d, 'made_by.json')
    shutil.rmtree(os.path.join(build, 'zig-local'), ignore_errors=True)
    try:
        st = os.stat(ZIG)                # st_ino: unpacking again makes new files, with the old times when the zip's are restored
        zig = {'zig': version.strip(), 'path': os.path.normcase(ZIG), 'file': [st.st_ino, st.st_mtime_ns]}
        if os.path.isfile(os.path.join(build, 'done.json')) and read_json(mark) == zig:
            return True
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d, exist_ok=True)
        left = bool(os.listdir(d))
        write_json(mark, zig)
        return left
    except OSError:                      # an antivirus holds a file there: the build goes on with what is left, the next one empties it
        return True


def empty_zig_cache(build):
    """Zig's caches, removed: it does not notice a damaged library (a power loss while it was written), so every link would fail."""
    d = os.path.join(build, 'zig-cache')
    for n in os.listdir(d) if os.path.isdir(d) else ():
        if n != 'made_by.json':
            shutil.rmtree(os.path.join(d, n), ignore_errors=True)
    shutil.rmtree(os.path.join(build, 'zig-local'), ignore_errors=True)


def fma_object(runner, src, o, env, variant):
    """Compiles sdk/<src>, one of the variant's own link sources (CPU_VARIANTS 'link'), to o."""
    cmd = compiler('cc', ['-target', ZIG_TARGET, '-mcpu=' + mcpu(variant), '-O1', '-ffp-contract=off', '-fno-math-errno'])
    rc, tail = runner.run(cmd + ['-c', os.path.join(SDK, src), '-o', o], env=env)
    if rc != 0:
        raise Fail('Compiling %s failed (exit %d):\n%s' % (src, rc, tail))


def link(runner, objects, obj, game, env, variant, before_replace=None, before_retry=None):
    """ObeliskChamber.exe from the lifted code's objects (compile_all) and the SDK; the archives and other objects go to obj.
    before_replace: called with the new exe's path once it is linked, before it goes to <game>.
    before_retry: called when the link command fails, which is then run once more (empty_zig_cache)."""
    progress('link', 0, 1, 'Linking %s' % EXE)
    os.makedirs(obj, exist_ok=True)
    libs = []
    for name, _, _, _, _ in MODULES:
        a = os.path.join(obj, 'fefw_%s.a' % name)
        if os.path.isfile(a):
            os.remove(a)
        objs = sorted(objects[name])
        rsp = os.path.join(obj, '%s.rsp' % name)
        # UTF-8, not the ANSI code page: zig ar reads the response file as UTF-8, so a game folder path with non-ASCII
        # characters (an accented user name) failed the archive step.
        with open(rsp, 'w', encoding='utf-8') as f:
            f.write('\n'.join('"%s"' % p.replace('\\', '/') for p in objs))
        rc, tail = runner.run([ZIG, 'ar', 'rcs', a, '@' + rsp], env=env)
        if rc != 0:
            raise Fail('Archiving %s failed (exit %d):\n%s' % (name, rc, tail))
        libs.append(a)
    # the variant's own sources (compat: sdk/fefw_fma.c), as C and ahead of the libraries, so their fma / fmaf are the ones linked
    extra = []
    # the native routines (sdk/fefw_hle.cpp) and the zstd decoder they use
    zdir = os.path.join(SDK, 'zstd')
    hle = [(os.path.join(SDK, 'fefw_hle.cpp'), 'c++')] + [(os.path.join(zdir, sub, f), 'cc') for sub in ('common', 'decompress')
                                                       for f in sorted(os.listdir(os.path.join(zdir, sub))) if f.endswith('.c')]
    for src, lang in hle:
        o = os.path.join(obj, 'hle_' + os.path.basename(src) + '.o')
        cmd = compiler(lang, ['-target', ZIG_TARGET, '-mcpu=' + CPU_VARIANTS[variant]['mcpu'], '-O2', '-g0', '-w', '-DZSTD_DISABLE_ASM',
                              '-DZSTD_LEGACY_SUPPORT=0', '-I', zdir, '-I', os.path.join(RECOMP, 'include')])
        if lang == 'c++':
            cmd += ['-std=c++20', '-fno-exceptions', '-fno-rtti', '-DFEFW_BUILD_' + MAIN_BUILD]   # fefw_hle_build.h: main's addresses
            if variant == 'compat' and TUNE['fast_fma'] and not TUNE['cpu']:
                cmd += ['-DNX_FAST_FMA']   # fefw_hle.cpp's culling tests: fused multiply-adds as the lifted code of this build does them
        rc, tail = runner.run(cmd + ['-c', src, '-o', o], env=env)
        if rc != 0:
            raise Fail('Compiling %s failed (exit %d):\n%s' % (os.path.basename(src), rc, tail))
        extra.append(o)
    for src in CPU_VARIANTS[variant]['link']:
        o = os.path.join(obj, os.path.splitext(src)[0] + '.o')
        fma_object(runner, src, o, env, variant)
        extra.append(o)
    tmp = os.path.join(obj, EXE)
    # FEFW_CPU_NEEDS: what fefw_rt.dll checks the processor for before the game starts (fefw_rt_api.h)
    record = ['-DFEFW_RENDERER_RECORD=fefw_renderer_' + MAIN_BUILD] if checks_renderer() else []
    needs = ['-DFEFW_CPU_NEEDS=' + CPU_VARIANTS[variant]['needs'], '-DFEFW_BUILD_' + MAIN_BUILD]
    if LINUX_TARGET:
        # one non-PIE executable: stub + lifted code + libfefw_rt.a (the whole runtime, no shared library of ours), so every host address is low.
        # -rdynamic: the runtime's symbols are in the dynamic table for .so code mods and dladdr. Zig links its libc++ statically; the system
        # libraries are the ones libfefw_rt.syslibs lists (libc, libm, libdl, libpthread of the glibc 2.31 floor). The 128 MiB game thread is
        # fefw_rt_main's, so there is no stack option.
        try:
            syslibs = open(os.path.join(SDK, 'libfefw_rt.syslibs'), encoding='utf-8').read().split()
        except OSError:
            syslibs = ['dl', 'pthread', 'm']
        cmd = ([ZIG, 'c++', '-target', ZIG_TARGET, '-mcpu=x86_64+cx16', '-O1', '-g0', '-fno-exceptions', '-fno-rtti', '-I', SDK] + needs + record +
               [os.path.join(SDK, 'fefw_stub.cpp')] + extra + libs + [os.path.join(SDK, 'libfefw_rt.a')] +
               ['-no-pie', '-rdynamic', '-o', tmp] + ['-l' + l for l in syslibs])
    elif WINE:
        stub = os.path.join(obj, 'fefw_stub.o')
        cmd = compiler('c++', ['-target', ZIG_TARGET, '-mcpu=x86_64+cx16', '-O1', '-g0', '-fno-exceptions', '-fno-rtti', '-I', SDK])
        if PGO['gen']:
            cmd.append('-DFEFW_PGO_GEN')
        rc, tail = runner.run(cmd + needs + record + ['-c', os.path.join(SDK, 'fefw_stub.cpp'), '-o', stub], env=env)
        if rc != 0:
            raise Fail('Compiling fefw_stub.cpp failed (exit %d):\n%s' % (rc, tail))
        cmd = proton_link(tmp, [stub] + extra + libs + ([PGO['gen']] if PGO['gen'] else []))
    else:
        cmd = ([ZIG, 'c++', '-target', ZIG_TARGET, '-mcpu=x86_64+cx16', '-O1', '-fno-exceptions', '-fno-rtti', '-I', SDK] + needs +
               (['-DFEFW_PGO_GEN'] if PGO['gen'] else []) + record +
               [os.path.join(SDK, 'fefw_stub.cpp'), os.path.join(SDK, 'fefw.rc')] + extra + libs + ([PGO['gen']] if PGO['gen'] else []) +
               [os.path.join(SDK, 'fefw_rt.lib'), '-o', tmp, '-Wl,--stack,134217728', '-Wl,--subsystem,windows'])
    rc, tail = runner.run(cmd, env=env, cwd=SDK)
    if rc != 0 and before_retry:
        print('The link failed (exit %d):\n%s' % (rc, tail), flush=True)
        progress('link', 0, 1, 'The link failed: trying once more with new copies of the compiler\'s own libraries')
        before_retry()
        rc, tail = runner.run(cmd, env=env, cwd=SDK)
    if rc != 0:
        raise Fail('Linking %s failed (exit %d):\n%s' % (EXE, rc, tail))
    if LINUX_TARGET:
        check_elf_exec(tmp)
        os.chmod(tmp, 0o755)
    else:
        clear_high_entropy_va(tmp)
    if before_replace:
        before_replace(tmp)            # the other version's finished build is set aside only now (shelve_other)
    dst = os.path.join(game, EXE)
    replace_retry(tmp, dst)
    progress('link', 1, 1, '%s built' % EXE)
    return dst


SHELVED = [EXE, 'ObeliskChamber.sites', 'ObeliskChamber.swap', 'exefs', 'mod_swap']   # in <game>; with build/done.json, the finished build of one version


def published_outputs(game, report=False, swap=False):
    # Unlike the dump hashes, these describe exactly what the runtime will load, after patching.
    outputs = {name: sha256(os.path.join(game, name)) for name in
               ['ObeliskChamber.sites'] + ['exefs/' + n for n in EXEFS_FILES]}
    for name in (*SWAP_RECORDS, 'exefs/' + EXEFS_RECORD):
        try:
            outputs[name] = sha256(os.path.join(game, name))
        except FileNotFoundError:
            if (swap if name in SWAP_RECORDS else report):
                raise
            outputs[name] = None
    return outputs


def check_outputs(game, done):
    try:
        if sha256(os.path.join(game, EXE)) != done.get('exe_sha256'):
            return '%s does not match the last completed build' % EXE
        if published_outputs(game) != done.get('outputs'):
            return 'The game files do not match the last completed build'
    except OSError as e:
        return 'Cannot read the finished game files: %s' % e


def begin_publication(game):
    # Rebuild can restore the previous done.json after a pause, even if some live files have already changed.
    Path(game, 'build', 'publishing').touch()


def end_publication(game):
    retry_held(Path(game, 'build', 'publishing').unlink, missing_ok=True)


def settle_publication(game):
    """Release a refused publication only if the installed game still matches its finished record."""
    build = Path(game, 'build')
    if not (build / 'publishing').exists():
        return
    record = build / 'done.json'
    done = read_json(record if os.path.lexists(record) else build / 'done.json.prev')
    if isinstance(done, dict) and done.get('outputs') and not check_outputs(game, done) and swap_in_place(game, done.get('swap')):
        try:
            end_publication(game)
        except OSError:  # Keep the original error. An outstanding marker still prevents Play.
            pass


def shelve_other(game, bid):
    """A build for another version than the finished one, about to put its files in place (link, unshelve): the finished build's
    ObeliskChamber.exe, exefs/, ObeliskChamber.sites and done.json move to build/versions/<its build ID>/ (replacing an older shelved
    build of it), so this version overwrites none of them and switching back needs no new build (unshelve). It happens only then, so
    a build that is cancelled or fails leaves the finished one playable. A file that cannot be moved (the game running, an antivirus
    holding it) puts back what was moved and stops Set up. Nothing happens when there is no finished build or it is this version's."""
    done_p = os.path.join(game, 'build', 'done.json')
    done = read_json(done_p)
    if not isinstance(done, dict) or not done.get('main_build_id') or done['main_build_id'][:40].lower() == bid[:40].lower():
        return
    _, shelf = build_paths(game, done['main_build_id'])
    shutil.rmtree(shelf, ignore_errors=True)
    os.makedirs(shelf)
    moved = []
    try:
        for n in SHELVED + [os.path.join('build', 'done.json')]:
            src = os.path.join(game, n)
            if os.path.exists(src):
                replace_retry(src, os.path.join(shelf, os.path.basename(n)))
                moved.append(n)
    except OSError as err:
        for n in reversed(moved):
            os.replace(os.path.join(shelf, os.path.basename(n)), os.path.join(game, n))
        raise Fail('Could not set aside the finished build of the other version (%s). Close the game and run Set up again.' % err)
    e = hash_build(done['main_build_id'])
    progress('link', 0, 1, 'Note: the build for %s is kept in %s' % (e['version'] if e else done['main_build_id'], shelf))


def unshelve(game, shelf, stamp):
    """The shelved build of this version back in place when it was built from the same dump with the same tools (stamp) and its
    ObeliskChamber.exe is the one it recorded; the finished build of the other version is shelved first. -> whether it was put back
    (nothing else to build then)."""
    done = read_json(os.path.join(shelf, 'done.json'))
    exe = os.path.join(shelf, EXE)
    if not isinstance(done, dict) or any(done.get(k) != v for k, v in stamp.items()) or not os.path.isfile(exe):
        return False
    if check_outputs(shelf, done) or not swap_in_place(shelf, done.get('swap')):
        return False
    begin_publication(game)
    shelve_other(game, stamp['main_build_id'])
    for d in ('exefs', 'mod_swap'):       # left by a build that never finished: made from the dump again any time
        if os.path.isdir(os.path.join(game, d)):
            shutil.rmtree(os.path.join(game, d))
    write_swap(os.path.join(game, SWAP_RECORDS[0]), None)
    for n in SHELVED:
        if os.path.exists(os.path.join(shelf, n)):
            replace_retry(os.path.join(shelf, n), os.path.join(game, n))
    replace_retry(os.path.join(shelf, 'done.json'), os.path.join(game, 'build', 'done.json'))
    end_publication(game)
    shutil.rmtree(shelf, ignore_errors=True)
    return True


# ---- mod swap (build_options.json "mod_swap") ------------------------------------------------------------------------------------------
# ObeliskChamber.exe is built from the game without mods, and main's lift saves what it learned (recomp/nxrecomp/delta.py: the "facts").
# When the installed mods patch main or add hook sites, the lifter takes the patched main with those facts and writes only the functions
# that must be replaced; they become a DLL, <game>/mod_swap/<swap key>.<hash of the file>.dll, named by <game>/ObeliskChamber.swap and by
# exefs/mod_swap.txt beside the patched main. The runtime puts its functions in place of the exe's when the game starts
# (runtime/src/core/mod_swap.cpp); when only one of the two is there, or they differ, it does not start the game: one was lost, or Set up was
# stopped between the exe's side and the files'. DLLs of earlier sets of mods are kept (SWAPS_KEPT), so going back to one builds nothing. <game>/exefs and ObeliskChamber.sites hold the patched files and the full site
# list, as in a build with the mods in the exe, and done.json's stamp is the same; its "swap" entry says what the exe alone was built from.
# What can't be swapped (patches to another module, to a routine the exe replaces with its own, to unwind tables, ..., or a DLL that can't be
# built) is built into the exe as without the option. The runtime refuses a DLL made for another exe, and the game then does not start: its patched files need the code.
SWAP_FORMAT = 1
SWAPS_KEPT = 8
SWAP_RECORDS = ('ObeliskChamber.swap', 'exefs/mod_swap.txt')


class SwapFailed(Exception):
    """The DLL could not be built: the mods then go into the exe."""


def facts_saved(facts, key):
    """Whether the facts at `facts` are those of a lift of main with this lift key, undamaged."""
    rec = read_json(facts + '.json')
    return isinstance(rec, dict) and rec.get('lift') == key and os.path.isfile(facts) and sha256(facts) == rec.get('sha256')


def swap_blocked(plain_ranges, entries, grows):
    """Why the installed mods can't go into a mod swap, as far as the files show (lift_swap finds the rest), or None."""
    others = sorted(({m for m, p in plain_ranges.items() if p} | set(entries)) - {'main'})
    if others:
        return 'a mod changes %s, and only main can be swapped' % ', '.join(others)
    if grows:
        return 'a mod replaces a whole code file with one of another size'
    return None


def swap_base(variant):
    """What ObeliskChamber.exe itself is built from under mod swap: the package without the mods."""
    what = [SWAP_FORMAT, tool_stamp(variant), cxxflags(variant)]
    return hashlib.sha256(json.dumps(what, sort_keys=True).encode()).hexdigest()


def swap_exe_current(game, stamp, base, facts):
    """The finished build's done.json when its ObeliskChamber.exe is the one a mod swap would build for this dump with these tools (`base`,
    swap_base) and the facts of its lift are there, else None."""
    if os.environ.get('FEFW_BUILD_ALWAYS_LIFT', '').strip() not in ('', '0'):
        return None
    done = read_json(os.path.join(game, 'build', 'done.json'))
    swap = done.get('swap') if isinstance(done, dict) else None
    exe = os.path.join(game, EXE)
    if not isinstance(swap, dict) or swap.get('base') != base or any(done.get(k) != stamp[k] for k in ('format', 'main_build_id', 'sha256')):
        return None
    if not facts_saved(facts, swap.get('lift')) or not os.path.isfile(exe) or sha256(exe) != done.get('exe_sha256'):
        return None
    return done


def read_swap(path):
    """The DLL a record (SWAP_RECORDS) names; None when there is no such file, '' when it can't be read."""
    try:
        with open(path, encoding='utf-8') as f:
            return f.read().splitlines()[-1]
    except FileNotFoundError:
        return None
    except (OSError, UnicodeDecodeError, IndexError):
        return ''


def write_swap(path, name):
    """One of the SWAP_RECORDS: a file that names the DLL, or no file (None)."""
    if name is None:
        if os.path.isfile(path):
            replace_retry(path, path + '.tmp')
            os.remove(path + '.tmp')
        return
    with open(path + '.tmp', 'w', encoding='utf-8') as f:
        f.write('# The code of the installed mods, in mod_swap/ (written by Set up)\n%s\n' % name)
    replace_retry(path + '.tmp', path)


def swap_in_place(game, swap):
    """Whether the SWAP_RECORDS name what the finished build recorded (done.json's `swap`, None without mod swap), and that DLL and the exe
    are the ones it made."""
    swap = swap if isinstance(swap, dict) else {}
    name = read_swap(os.path.join(game, SWAP_RECORDS[0]))
    try:
        return (name == read_swap(os.path.join(game, SWAP_RECORDS[1])) == swap.get('dll') and (not name or sha256(os.path.join(game, 'mod_swap', name))[:12] == name.split('.')[1])
                and (not swap or list(exe_header(os.path.join(game, EXE))) == swap.get('exe')))
    except (OSError, IndexError, Fail):
        return False


def exe_header(exe):
    """(link time, image size, entry point) from the exe's PE header: what the runtime tells a DLL made for another exe by."""
    with open(exe, 'rb') as f:
        head = f.read(4096)
    pe = int.from_bytes(head[0x3c:0x40], 'little')
    if head[pe:pe + 4] != b'PE\0\0' or head[pe + 24:pe + 26] != b'\x0b\x02':
        raise Fail('ObeliskChamber.exe is not a PE32+ image')
    return tuple(int.from_bytes(head[o:o + 4], 'little') for o in (pe + 8, pe + 24 + 56, pe + 24 + 16))


def kept_swap(game, key):
    """The DLL an earlier Set up built for this swap key, undamaged, else None."""
    d = os.path.join(game, 'mod_swap')
    for n in sorted(os.listdir(d)) if os.path.isdir(d) else ():
        t = n.split('.')
        if len(t) == 3 and t[0] == key and t[2] == 'dll' and sha256(os.path.join(d, n))[:12] == t[1]:
            return n
    return None


def lift_swap(runner, exefs, out, facts, sites, plain_ranges, layout, entries, hooks):
    """The sources of the DLL for the patched main in `exefs` (delta.py) -> None, or why it can't be swapped in."""
    progress('lift', 0, 1, 'Translating what the mods change')
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    args = lift_args('main', exefs, out, 0, sites, plain_ranges, layout, entries, facts)
    for flag in ('--shards', '--jobs'):
        i = args.index(flag)
        del args[i:i + 2]
    args[0] = 'delta'
    cmd = [sys.executable, '-I', '-X', 'utf8', os.path.abspath(__file__), '--lift-one', json.dumps(args)]
    rc, tail = runner.run(cmd, cwd=RECOMP, idle=LIFT_IDLE, priority=NORMAL, on_line=hooks.collect)
    if rc == 0:
        if checks_renderer() and renderer_checker().swap_changes_renderer(MAIN_BUILD, Path(out)):
            return 'a mod changes a verified renderer function, so its hooks must be checked with the game'
        return None
    last = (tail.strip().splitlines() or [''])[-1]
    return last[len('refused: '):] if rc == 3 and last.startswith('refused: ') else 'the lifter stopped (exit %s): %s' % (rc, last)


def build_swap(runner, src, obj, exe, jobs, env, variant, before_retry=None):
    """The DLL for `exe` from its sources (lift_swap) -> its path in obj, or None when the mods change no code."""
    units = [os.path.join(src, f) for f in sorted(os.listdir(src)) if f.endswith('.cpp')]
    if not units:
        return None
    os.makedirs(obj, exist_ok=True)
    progress('compile', 0, len(units), 'Compiling what the mods change')
    stamp = ['-DNX_SWAP_EXE_%s=%dU' % (n, v) for n, v in zip(('TIME', 'SIZE', 'ENTRY'), exe_header(exe))]
    done = []

    def one(u):
        o = os.path.join(obj, os.path.basename(u)[:-4] + '.o')
        rc, tail = runner.run(compiler('c++', cxxflags(variant)) + stamp + ['-I', os.path.join(RECOMP, 'include'), '-I', src, '-c', u, '-o', o], env=env)
        if rc != 0:
            return 'Compiling %s failed (exit %d):\n%s' % (os.path.basename(u), rc, tail)
        done.append(o)
        progress('compile', len(done), len(units), 'Compiling what the mods change: %d of %d' % (len(done), len(units)))
        return None
    with ThreadPoolExecutor(max_workers=max(1, min(jobs, len(units)))) as ex:
        failed = [(u, err) for u, err in zip(units, list(ex.map(one, units))) if err]
    retried = []
    for u, first in failed:              # again one at a time, as compile_all: only a failure here is real
        err = one(u)
        if err:
            raise Fail(err)
        retried.append(('mod swap/' + os.path.basename(u), first))
    lines, warning = retried_note(retried, len(units))
    for l in lines:
        print(l, flush=True)
    if warning:
        say('warn', warning)
    objects = sorted(done)
    for f in CPU_VARIANTS[variant]['link']:              # the compat build's fma / fmaf, as in the exe
        o = os.path.join(obj, os.path.splitext(f)[0] + '.o')
        fma_object(runner, f, o, env, variant)
        objects.append(o)
    progress('link', 0, 1, 'Linking what the mods change')
    tmp = os.path.join(obj, 'mod_swap.dll')
    cmd = proton_link(tmp, objects, dll=True) if WINE else [
        ZIG, 'c++', '-target', 'x86_64-windows-gnu', '-mcpu=x86_64+cx16', '-O1', '-shared'] + objects + [
            os.path.join(SDK, 'fefw_rt.lib'), '-o', tmp]
    rc, tail = runner.run(cmd, env=env, cwd=SDK)
    if rc != 0 and before_retry:
        before_retry()
        rc, tail = runner.run(cmd, env=env, cwd=SDK)
    if rc != 0:
        raise Fail('Linking what the mods change failed (exit %d):\n%s' % (rc, tail))
    progress('link', 1, 1, 'What the mods change is built')
    return tmp


def place_swap(game, name, new, hooks):
    """The DLL Set up just built (`new`; None when it was there already) to <game>/mod_swap under its name, and ObeliskChamber.swap naming it.
    The first of the game's files to change, before the exe: from here to the end of Set up the two SWAP_RECORDS differ when a DLL comes or
    goes, so the runtime does not start what is half done."""
    if new:
        try:
            os.makedirs(os.path.join(game, 'mod_swap'), exist_ok=True)
            dll = os.path.join(game, 'mod_swap', name)
            # The DLL can be reused even after a stop before done.json. Keep its notes under the same lift and DLL hashes.
            if hooks:
                try:
                    write_json(dll + '.hooks', sorted(hooks))
                except OSError as e:
                    print('Note: cannot save the hook notes for %s: %s' % (name, e), file=sys.stderr, flush=True)
            replace_retry(new, dll)
        except OSError as e:
            raise SwapFailed(str(e))
    write_swap(os.path.join(game, SWAP_RECORDS[0]), name)


def prune_swaps(game, name, new_exe):
    """Removes the DLLs of other exes (new_exe: this one was just built) and all but the SWAPS_KEPT used last."""
    d = os.path.join(game, 'mod_swap')
    if not os.path.isdir(d):
        return
    if name:
        try:
            os.utime(os.path.join(d, name))
        except OSError as e:
            raise Fail('The code Set up built for your mods (mod_swap\\%s) was removed or locked right after it was made (%s). An antivirus may do '
                       'that: allow the game\'s folder there and press Set up again. Or set "mod_swap" to false in build_options.json and press '
                       'Set up: the mods are then built into the game.' % (name, e))
    old = sorted((n for n in os.listdir(d) if n != name and n.endswith('.dll')), key=lambda n: -os.path.getmtime(os.path.join(d, n)))
    for n in old if new_exe else old[SWAPS_KEPT - bool(name):]:
        try:
            os.remove(os.path.join(d, n))
            Path(d, n + '.hooks').unlink(missing_ok=True)
        except OSError:                  # held open (an antivirus, the game running): next time
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exefs')
    ap.add_argument('--base-exefs', help='the exefs of a dump of the base build, for a patch dump (the update\'s main and main.npdm only)')
    ap.add_argument('--game')
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) - 1))
    ap.add_argument('--keep', action='store_true', help='keep the generated sources and all build files (of the modules this build lifts: all of them with '
                    'FEFW_BUILD_ALWAYS_LIFT=1)')
    ap.add_argument('--check', action='store_true', help='only say whether <game>/build/done.json matches these tools')
    ap.add_argument('--cpu', default='auto', help='the build for the processor: fma, compat, auto, or one processor family (only for that family or newer): znver2, znver3, znver4, znver5 (CPU_VARIANTS)')
    ap.add_argument('--pgo-gen', help='developer: build instrumented for a profile, linking this profile runtime library (.a)')
    ap.add_argument('--pgo-use', help='developer: build with this profile (.profdata)')
    ap.add_argument('--mcpu', help='developer: -mcpu for the lifted code instead of the variant one (e.g. znver2: this PC only)')
    ap.add_argument('--lift-one', help=argparse.SUPPRESS)
    a = ap.parse_args()
    PGO['gen'] = os.path.abspath(a.pgo_gen) if a.pgo_gen else None
    PGO['use'] = os.path.abspath(a.pgo_use) if a.pgo_use else None
    PGO['mcpu'] = a.mcpu
    if a.lift_one:                       # child process: one lifter run (keeps the lifter's own pool out of this process)
        sys.stdout.reconfigure(line_buffering=True)   # each line reaches Runner.run's stall watch as it is printed (a pipe buffers)
        sys.path.insert(0, RECOMP)
        from nxrecomp.__main__ import main as nx_main
        return nx_main(json.loads(a.lift_one)) or 0
    if a.check:
        if not a.game:
            ap.error('--check needs --game')
        variant, why = pick_variant(a.cpu)
        report = {}
        try:
            want_bid = nso_build_id(os.path.join(a.exefs, 'main')) if a.exefs else None
            current, reason = check(os.path.abspath(a.game), variant, want_bid, report) if variant else (False, why)
        except OSError as e:                 # a tool file that cannot be read: Set up then runs and names it
            current, reason = False, 'cannot read the build tools: %s' % e
        print(json.dumps(dict(report, current=current, reason=reason)), flush=True)
        return 0 if current else 3
    if not a.exefs or not a.game:
        ap.error('--exefs and --game are required')
    if not WINDOWS:
        try:
            os.nice(10)                  # as BELOW_NORMAL on Windows; the lifter inherits it too here (raising it again needs rights)
        except OSError:
            pass
    game = os.path.abspath(a.game)
    build = os.path.join(game, 'build')
    os.makedirs(build, exist_ok=True)
    cancel_file = os.path.join(build, 'cancel')
    if os.path.exists(cancel_file):
        os.remove(cancel_file)
    t0 = time.time()
    times = {}
    try:
        # zig reads the compiler's Makefile-style .d files back and chokes on a ':' in a path ("illegal char ... expected_colon"),
        # which fails the link only after the whole compile. Only a Windows drive letter ('C:') may have one.
        if ':' in os.path.splitdrive(game)[1]:
            raise Fail('The game folder path contains a ":" (%s), which the bundled compiler cannot handle. '
                       'Rename the folder so it has no ":" and run Set up again.' % game)
        if not os.path.isfile(ZIG):
            raise Fail('The bundled compiler is missing (%s). Extract the release zip again.' % ZIG)
        if WINE:
            if not all((PROTON / f).is_file() for f in ('crt2.obj', 'dllcrt2.obj', 'fefw.res', 'c++.lib', 'libmingw32.lib')):
                raise Fail('The Proton build files are missing. Extract the complete Windows release zip again.')
            progress('verify', 0, 1, 'Building the Windows game through Proton / Wine')
        variant, why = pick_variant(a.cpu)
        if not variant:
            raise Fail(why)
        if variant == 'compat':
            progress('verify', 0, 1, 'Building the compatible version of the game (for processors without FMA3)')
        load_tune(game)
        want = verify(a.exefs, a.base_exefs)
        select_build(want['main_build_id'])
        a.exefs = gather_exefs(want, a.exefs, os.path.join(build, 'dump_exefs'))
        cache_dir, shelf = build_paths(game, want['main_build_id'])
        # the NSOs are written, patched and lifted in build/exefs and move to <game>/exefs only once ObeliskChamber.exe is linked: a
        # cancelled or failed build leaves the old ObeliskChamber.exe with the main it was built from (upstream 5cf14f7)
        plain = os.path.join(build, 'exefs')
        patch_notes = []
        rules_by_mod = {}
        inputs = ModInputs(game)
        for name, why in inputs.unreadable.items():
            progress('verify', 0, 1, 'Note: %s left out: %s' % (name, why))
        patches, left_out, unused = collect_exefs_patches(game, want['main_build_id'], patch_notes, rules_by_mod, inputs)
        # the other modules' patches ([mods] module_patches): each NSO is unpacked, patched like main and lifted with its patched
        # ranges. Their build IDs come from the dump's NSO headers (never compressed; check() reads the copies in <game>/exefs).
        modules = collect_module_patches(game, a.exefs, patch_notes, inputs)
        read_notes = list(patch_notes)
        for n in patch_notes:
            progress('verify', 0, 1, 'Note: %s' % n)
        for name in sorted(left_out):
            progress('verify', 0, 1, 'Note: %s left out: %s' % (name, left_out[name]))
        sites_left = {}
        # a site in the padding after the code counts only once a patch has put code there (below)
        mod_sites = collect_mod_sites(game, want['main_build_id'], code_range(os.path.join(a.exefs, 'main'), True), sites_left, inputs)
        mod_sites = sites_for_patches(mod_sites, patches, rules_by_mod)
        stamp_patches, stamp_left, stamp_rules = list(patches), dict(left_out), dict(rules_by_mod)
        for mname, (mp, mleft, mrules) in modules.items():
            stamp_patches += module_stamp_rows(mname, mp)
            stamp_left.update({'%s (%s)' % (n, mname): why for n, why in mleft.items()})
            stamp_rules.update(mrules)
        grows = {}
        if layered_exefs(game):          # whole exefs files ([mods] layered_exefs): their changed bytes become patch records
            seen = len(patch_notes)
            lmods, lleft, lstamp, grows = collect_layered(game, a.exefs, rules_by_mod, patch_notes, module_patches(game), inputs)
            for n in patch_notes[seen:]:
                progress('verify', 0, 1, 'Note: %s' % n)
            stamp_patches += lstamp
            used_whole = {m for recs in lmods.values() for m, _, _ in recs} | {m for m, _ in grows.values()}
            unused = [n for n in unused if n not in used_whole]
            for n in sorted(lleft):
                if n not in left_out:
                    left_out[n] = lleft[n]
                    progress('verify', 0, 1, 'Note: %s left out: %s' % (n, lleft[n]))
            # as on Eden, the whole file is the base and every mod's IPS / pchtxt goes on top: its records come first
            patches = lmods.get('main', []) + patches
            for mname, recs in lmods.items():
                if mname != 'main':
                    mp, mleft, mrules = modules.get(mname, ([], {}, {}))
                    modules[mname] = (recs + mp, mleft, dict(mrules, **{m: 'emulator' for m, _, _ in recs}))
        replaced, checked_writes = set(), {}
        requested = mod_sites
        initial_notes = list(patch_notes)

        dropped = {}
        while True:
            patch_notes[:] = initial_notes
            applied, left_out_all, plain_ranges = apply_mod_patches(
                a.exefs, plain, build, patches, left_out, rules_by_mod, modules, mod_sites, patch_notes,
                bss_patches(game), grows, replaced=replaced, checked_writes=checked_writes)
            if not mod_sites:
                break
            # Releasing a patch can change the extent of the code again. Each retry removes at least one entire list.
            kept_sites = drop_sites_outside(mod_sites, code_range(os.path.join(plain, 'main')), dropped)
            if len(kept_sites) == len(mod_sites):
                break
            mod_sites = kept_sites
        sites_left.update(dropped)
        omitted = {pc for _, pc in replaced}
        for name, pc in sorted(replaced):
            note = ('%s: applied. Its patch at main+0x%x replaces a Tessera hook. Game will run. '
                    'To use Tessera, disable the patch and run Set up again.' % (name, pc - MODULES[0][2]))
            patch_notes.append(note)
            progress('verify', 0, 1, 'Note: ' + note)
        unused = [n for n in unused if n not in applied and n not in left_out_all]
        layout_path, entry_paths = None, {}
        if cross_file_jumps_on(game) and any(plain_ranges.values()):      # mod code lifted for Eden's module layout
            layout = emulator_file_layout(plain)
            layout_path = write_emulator_file_layout(os.path.join(build, 'file_layout.txt'), layout)
            ranges = {m: read_plain_ranges(p) for m, p in plain_ranges.items() if p}
            for m, es in sorted(mod_code_entries(plain, layout, ranges).items()):
                entry_paths[m] = write_mod_entries(os.path.join(build, 'mod_entries_%s.txt' % m), es, m)
                n = '%d entr%s in %s that mod code reaches from another code file or in .data (Eden\'s layout of the code files)' % (
                    len(es), 'y' if len(es) == 1 else 'ies', m)
                progress('verify', 0, 1, 'Note: %s' % n)
                patch_notes.append(n)
        for name in sorted(sites_left):
            progress('verify', 0, 1, 'Note: the hooks of %s are left out: %s' % (name, sites_left[name]))
        sites = write_sites(os.path.join(plain, 'main'), mod_sites, build, omitted)
        stamp = {'format': FORMAT, 'main_build_id': want['main_build_id'], 'sha256': want['sha256'],   # sha256: every module, borrowed ones too
                 'tools': tool_stamp(variant, exefs_patch_stamp(stamp_patches, stamp_left, stamp_rules, bss_patches(game),
                                                                cross_file_jumps_on(game)),
                                     mod_sites_stamp(requested, bool(dropped)))}
        if dropped:
            stamp['dropped_sites'] = dropped
        if PATCH_BLOCKERS:               # check(): once one of these hooks is gone, the patch can go in
            stamp['patch_blockers'] = sorted(PATCH_BLOCKERS)

        def explain_changes(result):
            # A write in the surrounding code is relevant only if verification failed.
            # Use the final record, including when the main object was already built.
            if result == 'function changed':
                for name, off in sorted(checked_writes.items()):
                    note = ('%s: applied. It changes code that Tessera checks at main+0x%x. '
                            'To use Tessera, disable the patch and run Set up again.' % (name, off))
                    patch_notes.append(note)
                    progress('verify', 0, 1, 'Note: ' + note)

        if unshelve(game, shelf, stamp):
            restored = read_json(os.path.join(build, 'done.json'))
            explain_changes(restored.get('renderer'))
            mod_results(game, want['main_build_id'], inputs, restored.get('patch_results', {}), read_notes, unused, mod_sites, sites_left, announce=True)
            progress('finish', 1, 1, '%s for %s is ready: the earlier build with these tools was kept' % (EXE, want['version']))
            return 0
        # mod swap: the exe is built from the game without the mods (`source`), whose changes then become a DLL
        source = (plain, sites, plain_ranges, layout_path, entry_paths)
        facts, base, exe_done, swap_dll = None, None, None, None
        with_mods = bool(mod_sites or any(plain_ranges.values()))
        if TUNE['mod_swap'] and (PGO['gen'] or PGO['use']):   # a profile lets clang inline a function behind a pointer, past the jump
            raise Fail('build_options.json: "mod_swap" does not go together with --pgo-gen and --pgo-use')
        if TUNE['mod_swap']:
            why = 'a patch replaces a Tessera hook' if omitted else swap_blocked(plain_ranges, entry_paths, grows)
            if why:
                progress('verify', 0, 1, 'Note: the mods are built into %s: %s' % (EXE, why))
            else:
                facts, base = cache_dir + '.facts', swap_base(variant)
                exe_done = swap_exe_current(game, stamp, base, facts)
                source = (os.path.join(build, 'exefs_base'), os.path.join(RECOMP, *SITES.split('/')), {}, None, {})
                if not exe_done:
                    write_exefs(a.exefs, source[0])
        state_p = os.path.join(build, 'state.json')
        # another dump or another release (or no readable state): start over. Removing lift/ drops the modules' .lifted
        # markers too, so a changed lifter or main.sites lifts everything again, not only recompiles
        state = dict(stamp, tools=base) if base else stamp
        if read_json(state_p) != state:
            for d in ('lift', 'obj'):
                shutil.rmtree(os.path.join(build, d), ignore_errors=True)
            write_json(state_p, state)
        times['verify'] = round(time.time() - t0, 1)
        runner = Runner(cancel_file)
        env = dict(os.environ)
        env['ZIG_GLOBAL_CACHE_DIR'] = os.path.join(build, 'zig-cache')
        env['ZIG_LOCAL_CACHE_DIR'] = os.path.join(build, 'zig-local')
        gen, obj = os.path.join(build, 'lift'), os.path.join(build, 'obj')
        t = time.time()
        # a profile-guided build's objects are not kept: the key does not cover the profile's contents
        pgo = bool(PGO['gen'] or PGO['use'])
        cache = os.path.join(obj, 'objcache') if pgo else cache_dir
        shared = compile_inputs(runner, env, variant)
        zig_kept = not WINE and open_zig_cache(build, shared[0])
        before_retry = (lambda: empty_zig_cache(build)) if zig_kept else None

        renderer = exe_done.get('renderer') if exe_done else None

        def build_code(step, *args, **kwargs):
            try:
                return step(*args, **kwargs)
            except (Fail, OSError) as e:
                mods = set(applied) | {site_mod(w) for w, _, _ in mod_sites}
                if facts or not mods:  # A mod swap translates and compiles the original game separately.
                    raise
                raise Fail('%s\nThis build includes code from %s. To test without it, switch these mods off and run Set up again. '
                           'If their hooks remain, move their folders out of %s and run Set up again.'
                           % (e, ', '.join(sorted(mods)), mods_dir(game))) from e

        hooks = HookWarnings()

        def translate():
            """Lifts what ObeliskChamber.exe needs of `source` -> (lift keys, the kept modules' objects). A module with the same code as in
            the last finished build (lift_keys), compiled the same way, is not lifted: its objects are linked as they are."""
            nonlocal renderer
            keys = lift_keys(*source, facts=bool(facts))
            kept = {} if pgo else modules_to_keep(build, cache, keys, shared)
            if facts and 'main' in kept and not facts_saved(facts, keys['main']):
                del kept['main']
            if 'main' in kept:
                unit = read_json(os.path.join(cache, 'units.json'))['modules']['main']
                if checks_renderer():
                    renderer = unit['renderer']
                if not facts:
                    hooks.restore(unit.get('hooks'))
            if len(kept) == len(MODULES):
                progress('lift', len(MODULES), len(MODULES), 'The game code is unchanged since the last build: nothing to translate or compile')
                return keys, kept
            if kept:
                print('Unchanged since the last build, not translated or compiled again: %s' % ', '.join(kept), flush=True)
            build_code(lift, runner, source[0], gen, a.jobs, *source[1:], kept=kept, facts=facts, keys=keys, hooks=None if facts else hooks)
            if checks_renderer() and 'main' not in kept:
                renderer = renderer_unit(os.path.join(source[0], 'main'), source[1], Path(gen) / 'main')
            return keys, kept

        modded = (plain, sites, plain_ranges, layout_path, entry_paths)
        swap_src, why, delta = os.path.join(gen, 'swap'), None, False
        if facts:
            base_key = exe_done['swap']['lift'] if exe_done else lift_keys(*source, facts=True)['main']
        if facts and with_mods:
            swap_key = hashlib.sha256(json.dumps([base, lift_keys(*modded)['main']]).encode()).hexdigest()[:16]
            delta = not (exe_done and kept_swap(game, swap_key + exe_done['exe_sha256'][:8]))
        # Before the exe's own lift, which a mod that can't be swapped in makes useless. Without saved facts (the first Set up, or a new
        # lifter) that lift has to come first, since it saves them.
        if delta and facts_saved(facts, base_key):
            why, delta = lift_swap(runner, plain, swap_src, facts, *modded[1:], hooks), False
        if not (exe_done or why):
            units_keys, kept = translate()
        if delta:
            why = lift_swap(runner, plain, swap_src, facts, *modded[1:], hooks)
        swap_new = None

        def into_exe(why):
            """The other way: the mods are built into the exe."""
            nonlocal source, facts, base, exe_done, units_keys, kept, swap_dll, swap_new
            progress('lift', 0, 1, 'Note: the mods are built into %s, which takes longer: %s' % (EXE, why))
            hooks.clear()
            source, facts, base, exe_done, swap_dll, swap_new = modded, None, None, None, None, None
            units_keys, kept = translate()
        if why:
            into_exe(why)
        times['lift'] = round(time.time() - t, 1)

        def make_swap(exe):
            """The DLL for `exe`, when the mods need one: `swap_dll`, its name in <game>/mod_swap, and `swap_new`, where it is until then
            when it was not there from an earlier build. Raises SwapFailed."""
            nonlocal swap_dll, swap_new
            if not (facts and with_mods):
                return
            t = time.time()
            key = swap_key + sha256(exe)[:8]
            swap_dll = kept_swap(game, key) if exe_done else None      # a new exe (the launcher's Rebuild): a new DLL too
            if swap_dll:
                hooks.restore(read_json(os.path.join(game, 'mod_swap', swap_dll + '.hooks')))
            else:
                try:
                    swap_new = build_swap(runner, swap_src, os.path.join(obj, 'swap'), exe, a.jobs, env, variant, before_retry)
                    swap_dll = swap_new and '%s.%s.dll' % (key, sha256(swap_new)[:12])
                except (Fail, OSError) as e:
                    raise SwapFailed(str(e))
            times['swap'] = round(time.time() - t, 1)

        def exe_linked(new):             # the DLL comes first: when it fails, the old ObeliskChamber.exe stays, with its files
            make_swap(new)
            begin_publication(game)
            shelve_other(game, want['main_build_id'])
            place_swap(game, swap_dll, swap_new, hooks)

        def make_exe():
            if omitted and renderer == 'verified':
                raise Fail('Tessera verification succeeded despite a missing hook. Run Set up again with a fresh copy of the release.')
            if exe_done:
                times['compile'], times['link'] = 0.0, 0.0
                print('%s is unchanged since the last build' % EXE, flush=True)
                make_swap(os.path.join(game, EXE))
                begin_publication(game)
                place_swap(game, swap_dll, swap_new, hooks)
                return os.path.join(game, EXE)
            t = time.time()
            objects = kept if len(kept) == len(MODULES) else build_code(compile_all, runner, gen, cache, a.jobs, env, variant, kept)
            times['compile'] = round(time.time() - t, 1)
            t = time.time()
            record = os.path.join(game, SWAP_RECORDS[0])
            before = read_swap(record)
            try:
                exe = link(runner, objects, obj, game, env, variant, exe_linked, before_retry)
            except BaseException:        # the exe is still the old one (the game running holds it): so is its DLL
                if read_swap(record) != before and os.path.isfile(os.path.join(game, 'build', 'done.json')):
                    write_swap(record, before or None)
                raise
            prune_objects(cache, objects)
            if not pgo:
                write_units(cache, units_keys, shared, objects, renderer, () if facts else hooks)
            times['link'] = round(time.time() - t - times.get('swap', 0), 1)
            return exe
        try:
            exe = make_exe()
        except SwapFailed as e:
            settle_publication(game)
            print('What the mods change could not be built as a DLL: %s' % e, flush=True)
            into_exe('their DLL could not be built (if this happens each time, "mod_swap": false in build_options.json saves the first try)')
            exe = make_exe()
        live = os.path.join(game, 'exefs')
        os.makedirs(live, exist_ok=True)
        for n in EXEFS_FILES:
            if os.path.isfile(os.path.join(plain, n)):
                replace_retry(os.path.join(plain, n), os.path.join(live, n))
        explain_changes(renderer)
        write_exefs_record(live, applied, left_out_all, unused, patch_notes)
        write_lifted_sites(game, sites, want['main_build_id'])
        write_swap(os.path.join(game, SWAP_RECORDS[1]), swap_dll)       # the last of them (place_swap)
        prune_swaps(game, swap_dll, not exe_done)
        if not a.keep:
            progress('finish', 0, 1, 'Removing the build files')
            for d in ('lift', 'obj', 'zig-local', 'dump_exefs', 'exefs_base'):
                shutil.rmtree(os.path.join(build, d), ignore_errors=True)
        outputs = published_outputs(game, applied or left_out_all or unused, swap_dll)
        done = dict(stamp, exe_sha256=sha256(exe), outputs=outputs, seconds=times, finished=time.strftime('%Y-%m-%d %H:%M:%S'))
        if renderer:
            done['renderer'] = renderer
        if TUNE['mod_swap']:             # base: None when the mods are in the exe
            done['swap'] = {'base': base, 'lift': base_key if facts else None, 'dll': swap_dll, 'exe': exe_header(exe)}
        patch_results = dict(applied=applied, left=left_out_all, notes=patch_notes[len(read_notes):])
        if hooks:
            patch_results['hooks'] = list(hooks.with_owners(patches, applied))
        if applied or left_out_all or patch_results['notes'] or hooks:
            done['patch_results'] = patch_results
        write_json(os.path.join(build, 'done.json'), done)
        end_publication(game)
        mod_results(game, want['main_build_id'], inputs, patch_results, read_notes, unused, mod_sites, sites_left, announce=True)
        progress('finish', 1, 1, '%s ready (%d s)' % ('The mods are' if exe_done else EXE + ' is', time.time() - t0))
        return 0
    except Cancelled:
        settle_publication(game)
        say('cancelled', 'Build paused. Set up again continues where it stopped.')
        return 2
    except Fail as e:
        settle_publication(game)
        say('error', str(e).replace('\n', '\\n'))
        return 1
    except Exception as e:            # an unexpected failure: say what it was, plainly
        settle_publication(game)
        say('error', '%s: %s' % (type(e).__name__, str(e).replace('\n', '\\n')))
        return 1


if __name__ == '__main__':
    sys.exit(main())
