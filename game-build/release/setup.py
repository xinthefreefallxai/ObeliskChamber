# SPDX-License-Identifier: GPL-3.0-or-later
"""One-command setup for the native Linux build: the player's own dump (or .nup) becomes a playable install (run from a staged
tools/build folder, game-build/scripts/stage_release_linux.sh; Python with the lifter's packages, tools/.venv in a checkout).

    python3 -I tools/build/setup.py --game <dump folder | .nup file> [--install DIR] [--jobs N] [--cpu auto|fma|compat|znver2|znver3|znver4|znver5]
    python3 -I tools/build/setup.py --check --game <dump folder | .nup file> [--install DIR]

The package ships no game code. This is the launcher's Set up of the release package (launcher/src-tauri/src/setup.rs PACKAGE_STEPS,
nup.rs, dump.rs, settings.rs, ini.rs) for the native build, with no window. Steps, each skipped when its output is already there and
current, so running it again after a stop continues where it stopped:
  1. unpack   a .nup is unpacked into <install>/nup_dump (base/, updates/<version>/, dlc/<title id>/; only exefs and romfs, as nup.rs does).
              A dump folder is only read: a folder with exefs/ and romfs/, or a dump root with base/ and updates/<version>/ (dump.rs). The
              newest complete candidate whose main is the supported build (dump_hashes.json) is used.
  2. build    fefw_build.py: lift the six NSOs and compile them with the bundled Zig into the ELF <install>/ObeliskChamber.
  3. shaders  extract_corpus.py finds the shaders in the romfs and main, spirv_harness translates them to <install>/shader_cache/spirv.
              --lighting-edit also runs tools/shaders/lighting_edit.py (experimental, needs spirv-cross and glslang; off by default).
  4. ini      <install>/ObeliskChamber.ini: [fs] exefs/romfs/mods, [aoc] dir, [nvn] shader_cache/bc7_cache. A path inside the install folder is
              written relative to it (the runtime resolves relative paths against the working directory, which is the install folder),
              so the whole folder can be moved or copied to another machine. The fonts and locales of the package are copied into the
              install folder when it is not the package folder.

  5. farm     <install>/.farm/manifest (key=value: the game's main build id, the CPU variant, a romfs_id) and the two file lists a publisher
              needs: .farm/per-host (files that belong to the machine that plays: never published, never overwritten by a pull) and
              .farm/build-only (build intermediates a client does not need). Both are rsync filter patterns (--exclude-from).
              The install folder is relocatable when its ini paths are relative (a dump folder outside it keeps romfs absolute: manifest
              says relocatable=0).

Linux differences from the launcher: paths are plain host paths (no Z: prefix), and the default install folder is the package folder.
Tools: the Python that runs this script runs the others; Zig is tools/build/zig/zig, else FEFW_ZIG, else `zig` from PATH (development, farm).
--check prints one JSON line {"current": bool, "steps": {...}} and exits 0 when every step is current, 3 when not; nothing is changed.
Output, one per line on stdout:  @progress <phase> <done> <total> <text>  /  @error <text>   (fefw_build.py's lines pass through).
Exit codes: 0 done, 1 error, 2 cancelled (Ctrl-C or fefw_build.py cancelled).
"""
import argparse
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)                       # <package>/tools
PACKAGE = os.path.dirname(TOOLS)                    # <package>
EXE = 'ObeliskChamber'
INI = 'ObeliskChamber.ini'
EXEFS_FILES = ['main', 'sdk', 'subsdk0', 'subsdk1', 'subsdk2', 'rtld']
# the launcher's SHADER_TRANSLATOR_VERSION (setup.rs) and fefw_build.py's: the three are kept equal
SHADER_TRANSLATOR_VERSION = 4


def say(kind, *parts):
    print('@' + kind + ' ' + ' '.join(str(p) for p in parts), flush=True)


def progress(phase, done, total, text):
    say('progress', phase, done, total, text)


class Fail(Exception):
    pass


class Cancelled(Exception):
    pass


# ---- .nup (https://github.com/a55uka/nup, format 1): port of launcher/src-tauri/src/nup.rs ------------------------------------------

NO_DIR = 0xFFFFFFFF
KIND_BASE, KIND_UPDATE, KIND_ADDON = 0, 1, 2
MARKER = '.nup_done'
TRUNCATED = 'The .nup file is truncated.'


class Nup:
    pass


def _u32(b, o):
    if o < 0 or o + 4 > len(b):
        raise Fail(TRUNCATED)
    return struct.unpack_from('<I', b, o)[0]


def _u64(b, o):
    if o < 0 or o + 8 > len(b):
        raise Fail(TRUNCATED)
    return struct.unpack_from('<Q', b, o)[0]


def nup_parse(f):
    """The table of contents of an open .nup: packages, folders, files and the folder listings (Nup)."""
    real = os.fstat(f.fileno()).st_size
    sb = f.read(0x80)
    if len(sb) < 0x80:
        raise Fail('This file is too small to be a .nup package.')
    if sb[0:4] != b'NUP\x01':
        raise Fail('This is not a .nup package (wrong header).')
    toc_off, toc_size, file_size = _u64(sb, 0x08), _u64(sb, 0x10), _u64(sb, 0x40)
    if _u32(sb, 0x4C) != 0:
        raise Fail('This .nup uses features this setup does not know.')
    if file_size != real or toc_off + toc_size > real or toc_size > (1 << 30):
        raise Fail('The .nup file is damaged or incomplete (size mismatch).')
    n = Nup()
    n.uuid, n.file_size = bytes(sb[0x50:0x60]), file_size
    f.seek(toc_off)
    toc = f.read(toc_size)
    if len(toc) != toc_size:
        raise Fail(TRUNCATED)
    if toc[0:4] != b'TOC\x01':
        raise Fail('The .nup table of contents is invalid.')
    pkg_count, dir_count, file_count = _u32(toc, 4), _u64(toc, 8), _u64(toc, 0x10)
    pool_off, pool_size = _u64(toc, 0x18), _u64(toc, 0x20)
    if pool_off + pool_size > len(toc):
        raise Fail('The .nup string table is out of bounds.')
    pool = toc[pool_off:pool_off + pool_size]

    def name_at(off, ln):
        if off + ln > len(pool):
            raise Fail('A name in the .nup is out of bounds.')
        return pool[off:off + ln].decode('utf-8', 'replace')

    pos = 0x30
    n.packages = []
    for _ in range(pkg_count):
        if pos + 0x19 > len(toc):
            raise Fail(TRUNCATED)
        n.packages.append({'title_id': _u64(toc, pos), 'root': _u32(toc, pos + 8), 'exefs': _u32(toc, pos + 0xC),
                           'romfs': _u32(toc, pos + 0x10), 'version': _u32(toc, pos + 0x14), 'kind': toc[pos + 0x18]})
        pos += 0x40
    n.dirs = []
    for _ in range(dir_count):
        n.dirs.append({'name': name_at(_u32(toc, pos), _u32(toc, pos + 4)), 'first': _u32(toc, pos + 8), 'count': _u32(toc, pos + 0xC)})
        pos += 0x18
    n.files = []
    for _ in range(file_count):
        if pos + 0x41 > len(toc):
            raise Fail(TRUNCATED)
        n.files.append({'name': name_at(_u32(toc, pos), _u32(toc, pos + 4)), 'size': _u64(toc, pos + 8), 'offset': _u64(toc, pos + 0x10),
                        'extent': _u64(toc, pos + 0x18), 'codec': toc[pos + 0x40]})
        pos += 0x50
    if pool_off < pos or (pool_off - pos) % 4:
        raise Fail('The .nup table of contents is invalid.')
    n.children = list(struct.unpack_from('<%dI' % ((pool_off - pos) // 4), toc, pos))
    return n


def safe_name(name):
    """Names in a package are labels, never paths."""
    if not name or name in ('.', '..') or any(c in name for c in '/\\:\0'):
        raise Fail('The .nup contains an unsafe file name: %r' % name)
    return name


class Extent:
    """The first `size` bytes of f from its current position, as a file object (what Rust's Read::take is)."""

    def __init__(self, f, size):
        self.f, self.left = f, size

    def read(self, n=-1):
        if self.left <= 0:
            return b''
        n = self.left if n is None or n < 0 else min(n, self.left)
        b = self.f.read(n)
        self.left -= len(b)
        return b


def nup_stamp(n):
    """The unpack's marker: the package's id and size; ':dlc' marks unpacks that include the add-ons."""
    return '%s:%d%s' % (n.uuid.hex(), n.file_size, ':dlc' if any(p['kind'] == KIND_ADDON for p in n.packages) else '')


def nup_current(nup_path, out):
    with open(nup_path, 'rb') as f:
        n = nup_parse(f)
    try:
        return open(os.path.join(out, MARKER), encoding='utf-8').read().strip() == nup_stamp(n)
    except OSError:
        return False


def nup_extract(nup_path, out, report):
    """Unpacks nup_path into out (base/, updates/<version>/, dlc/<title id>/: exefs and romfs only). A finished unpack of the same
    package is reused. report(done bytes, total bytes, file name) is called per file."""
    try:
        import zstandard
    except ImportError:
        zstandard = None
    f = open(nup_path, 'rb')
    with f:
        n = nup_parse(f)
        stamp = nup_stamp(n)
        try:
            if open(os.path.join(out, MARKER), encoding='utf-8').read().strip() == stamp:
                return out
        except OSError:
            pass
        if os.path.exists(out):
            shutil.rmtree(out)
        os.makedirs(out)
        jobs = []
        for p in n.packages:
            if p['kind'] == KIND_BASE:
                jobs.append((p, os.path.join(out, 'base')))
            elif p['kind'] == KIND_UPDATE:
                jobs.append((p, os.path.join(out, 'updates', str(p['version']))))
            elif p['kind'] == KIND_ADDON:
                jobs.append((p, os.path.join(out, 'dlc', '%016X' % p['title_id'])))
        if not any(p['kind'] != KIND_ADDON for p, _ in jobs):
            raise Fail('This .nup has no base game or update in it.')
        dc = len(n.dirs)

        def dir_total(d, depth):
            if depth > 64:
                return 0
            dr, t = n.dirs[d], 0
            for s in range(dr['first'], dr['first'] + dr['count']):
                if s < len(n.children):
                    i = n.children[s]
                    t += dir_total(i, depth + 1) if i < dc else (n.files[i - dc]['size'] if i - dc < len(n.files) else 0)
            return t

        total = 0
        for p, _ in jobs:
            for d in (p['exefs'], p['romfs']):
                if d != NO_DIR and d < dc:
                    total += dir_total(d, 0)
        state = {'done': 0}

        def write_file(fn, dest):
            report(state['done'], total, fn['name'])
            with open(dest, 'wb') as o:
                if fn['size'] > 0:
                    if fn['offset'] + fn['extent'] > n.file_size:
                        raise Fail('%s points outside the .nup file.' % fn['name'])
                    f.seek(fn['offset'])
                    part = Extent(f, fn['extent'])
                    written = 0
                    if fn['codec'] == 0:
                        src = part
                    elif fn['codec'] == 1:
                        if zstandard is None:
                            raise Fail('The zstandard module is missing from this Python (tools/python).')
                        src = zstandard.ZstdDecompressor().stream_reader(part, read_across_frames=True)
                    else:
                        raise Fail('%s uses an unknown compression (%d).' % (fn['name'], fn['codec']))
                    try:
                        while True:
                            b = src.read(1 << 20)
                            if not b:
                                break
                            o.write(b)
                            written += len(b)
                    except Exception as e:
                        if isinstance(e, Fail):
                            raise
                        raise Fail('%s could not be decompressed: %s' % (fn['name'], e))
                    if written != fn['size']:
                        raise Fail('%s has the wrong size after unpacking.' % fn['name'])
            state['done'] += fn['size']

        def walk(d, dest, depth):
            if depth > 64:
                raise Fail('The .nup folder tree is too deep.')
            if d >= dc:
                raise Fail('The .nup refers to a folder that does not exist.')
            os.makedirs(dest, exist_ok=True)
            dr = n.dirs[d]
            for s in range(dr['first'], dr['first'] + dr['count']):
                if s >= len(n.children):
                    raise Fail('The .nup folder listing is out of bounds.')
                i = n.children[s]
                if i < dc:
                    walk(i, os.path.join(dest, safe_name(n.dirs[i]['name'])), depth + 1)
                else:
                    if i - dc >= len(n.files):
                        raise Fail('The .nup refers to a file that does not exist.')
                    fn = n.files[i - dc]
                    write_file(fn, os.path.join(dest, safe_name(fn['name'])))

        for p, dest in jobs:
            if p['root'] >= dc:
                raise Fail('The .nup package tree is invalid.')
            for d, name in ((p['exefs'], 'exefs'), (p['romfs'], 'romfs')):
                if d != NO_DIR:
                    if d >= dc:
                        raise Fail('The .nup package tree is invalid.')
                    walk(d, os.path.join(dest, name), 0)
        report(total, total, '')
        with open(os.path.join(out, MARKER), 'w', encoding='utf-8') as m:
            m.write(stamp)
    return out


# ---- the dump: port of launcher/src-tauri/src/dump.rs ------------------------------------------------------------------------------

def is_title_id(s):
    return len(s) == 16 and all(c in '0123456789abcdefABCDEF' for c in s)


def has_romfs(addon):
    if os.path.isdir(os.path.join(addon, 'romfs')):
        return True
    try:
        names = os.listdir(addon)
    except OSError:
        return False
    return any(x.isdigit() and os.path.isdir(os.path.join(addon, x, 'romfs')) for x in names)


def scan_dlc(dlc):
    """The add-ons in dlc: folders named by a title id that hold a romfs/. Upper-case ids, sorted."""
    try:
        names = os.listdir(dlc)
    except OSError:
        return []
    return sorted(x.upper() for x in names if is_title_id(x) and os.path.isdir(os.path.join(dlc, x)) and has_romfs(os.path.join(dlc, x)))


def build_id(main):
    """Build id of an NSO (20 bytes at 0x40), lower-case hex; None if the file is missing, short or not a decrypted NSO."""
    try:
        with open(main, 'rb') as f:
            h = f.read(0x54)
    except OSError:
        return None
    return h[0x40:0x54].hex() if len(h) == 0x54 and h[:4] == b'NSO0' else None


def check_candidate(kind, version, d, want_id, want_version):
    exefs, romfs = os.path.join(d, 'exefs'), os.path.join(d, 'romfs')
    checks = [('exefs/%s' % n, os.path.isfile(os.path.join(exefs, n))) for n in EXEFS_FILES]
    checks.append(('romfs/', os.path.isdir(romfs)))
    if os.path.isfile(os.path.join(exefs, 'main')):
        bid = build_id(os.path.join(exefs, 'main'))
        checks.append(('exefs/main is decrypted', bid is not None))
        if bid is not None and want_id:
            checks.append(('supported version (%s)' % want_version, bid == want_id.lower()))
    return {'kind': kind, 'version': version, 'path': d, 'exefs': exefs, 'romfs': romfs, 'ok': all(ok for _, ok in checks), 'checks': checks}


def version_key(v):
    # newest first: numbers by value (descending), then names (descending)
    return (0, -int(v)) if v.isdigit() else (1, tuple(-ord(c) for c in v))


def scan_dump(root, want_id, want_version):
    """(chosen candidate or raises Fail, dlc folder or None). Read-only."""
    root = root.strip()
    if not os.path.isdir(root):
        raise Fail('The game files folder %s does not exist or cannot be read.' % root)
    cands = []
    if os.path.isdir(os.path.join(root, 'exefs')):
        cands.append(check_candidate('folder', '', root, want_id, want_version))
    upd = os.path.join(root, 'updates')
    if os.path.isdir(upd):
        for v in sorted((x for x in os.listdir(upd) if os.path.isdir(os.path.join(upd, x))), key=version_key):
            cands.append(check_candidate('update', v, os.path.join(upd, v), want_id, want_version))
    if os.path.isdir(os.path.join(root, 'base')):
        cands.append(check_candidate('base', '', os.path.join(root, 'base'), want_id, want_version))
    if not cands:
        raise Fail('%s has no exefs/ folder, and no base/ or updates/ folder holding one. Pick the folder of your dump that contains '
                   'exefs/ and romfs/.' % root)
    chosen = next((c for c in cands if c['ok']), None)
    if chosen is None:
        if any(label.startswith('supported version') and not ok for c in cands for label, ok in c['checks']):
            raise Fail('These game files are a different version from the one this release supports (%s). Dump the supported update.'
                       % want_version)
        raise Fail('No usable game files found in %s. The folder needs exefs/ (%s, decrypted) and romfs/.' % (root, ', '.join(EXEFS_FILES)))
    dlc = os.path.join(root, 'dlc')
    return chosen, (dlc if scan_dlc(dlc) else None)


# ---- ObeliskChamber.ini: port of the careful line editor launcher/src-tauri/src/ini.rs ---------------------------------------------

class Ini:
    """Lines are kept as they are; set() changes only the value text of one `key = value` line or inserts a new one. Comments, blank
    lines, unknown keys and the line-ending style survive. Section and key names are case-insensitive."""

    def __init__(self, text=''):
        self.eol = '\r\n' if '\r\n' in text else '\n'
        self.final_eol = text.endswith('\n')
        self.lines = text.splitlines()

    @staticmethod
    def section_name(line):
        t = line.strip()
        if t.startswith('[') and ']' in t:
            return t[1:t.index(']')].strip().lower()
        return None

    @staticmethod
    def key_eq(line):
        t = line.lstrip()
        if not t or t[0] in ';#[':
            return None
        i = line.find('=')
        return i if i >= 0 else None

    @staticmethod
    def split_value(rest):
        """(value, tail): the tail is the blanks and comment after the value."""
        if rest.startswith('"'):
            close = rest.find('"', 1)
            if close >= 0:
                return rest[:close + 1], rest[close + 1:]
        for i in range(1, len(rest)):
            if rest[i] in ';#' and rest[i - 1] in ' \t':
                s = i
                while s > 0 and rest[s - 1] in ' \t':
                    s -= 1
                return rest[:s], rest[s:]
        t = rest.rstrip()
        return t, rest[len(t):]

    @staticmethod
    def unquote(v):
        v = v.strip()
        return v[1:-1] if len(v) >= 2 and v[0] == '"' and v[-1] == '"' else v

    @staticmethod
    def format_value(v):
        v = v.replace('\r', '').replace('\n', '')
        needs = v != v.strip() or any(x in v for x in (' ;', ' #', '\t;', '\t#')) or v.startswith('"')
        return '"%s"' % v if needs and '"' not in v else v

    def find(self, section, key):
        section, key, cur, hit = section.lower(), key.lower(), '', None
        for i, line in enumerate(self.lines):
            s = self.section_name(line)
            if s is not None:
                cur = s
                continue
            if cur == section:
                eq = self.key_eq(line)
                if eq is not None and line[:eq].strip().lower() == key:
                    hit = i
        return hit

    def get(self, section, key):
        i = self.find(section, key)
        if i is None:
            return None
        line = self.lines[i]
        eq = self.key_eq(line)
        return self.unquote(self.split_value(line[eq + 1:].lstrip())[0])

    def set(self, section, key, value):
        value = self.format_value(value)
        i = self.find(section, key)
        if i is not None:
            line = self.lines[i]
            eq = self.key_eq(line)
            after = line[eq + 1:]
            blanks = len(after) - len(after.lstrip())
            _, tail = self.split_value(after[blanks:])
            self.lines[i] = line[:eq + 1] + after[:blanks] + value + tail
            return
        new, target, cur, last, found = '%s = %s' % (key, value), section.lower(), '', None, False
        for j, line in enumerate(self.lines):
            s = self.section_name(line)
            if s is not None:
                cur = s
                if cur == target:
                    found, last = True, j
                continue
            if cur == target and line.strip():
                last = j
        if found:
            self.lines.insert(last + 1, new)
        else:
            if self.lines and self.lines[-1].strip():
                self.lines.append('')
            self.lines += ['[%s]' % section, new]

    def text(self):
        return self.eol.join(self.lines) + (self.eol if self.final_eol else '')


def read_ini(path):
    try:
        with open(path, 'rb') as f:
            return Ini(f.read().decode('utf-8', 'replace'))
    except OSError:
        return None


def write_atomic(path, text):
    os.makedirs(os.path.dirname(path) or '.', exist_ok=True)
    tmp = path + '.tmp'
    with open(tmp, 'w', encoding='utf-8', newline='') as f:
        f.write(text)
    os.replace(tmp, path)


def read_json(path):
    try:
        with open(path, encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def write_json(path, value):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + '.tmp'
    with open(tmp, 'w', encoding='utf-8') as f:
        json.dump(value, f)
    os.replace(tmp, path)


# ---- the install ------------------------------------------------------------------------------------------------------------------

class Install:
    """Every path the steps use, from the install folder and the chosen dump."""

    def __init__(self, install, exefs, romfs, dlc, nup_dir=None):
        self.dir = install
        self.dump_exefs, self.romfs, self.dlc, self.nup_dir = exefs, romfs, dlc, nup_dir

    def p(self, *rel):
        return os.path.join(self.dir, *rel)

    exe = property(lambda s: s.p(EXE))
    exefs = property(lambda s: s.p('exefs'))
    mods = property(lambda s: s.p('mods'))
    corpus = property(lambda s: s.p('shader_cache', 'corpus'))
    spirv = property(lambda s: s.p('shader_cache', 'spirv'))
    bc7 = property(lambda s: s.p('shader_cache', 'bc7'))
    edited = property(lambda s: s.p('shader_cache', 'edited'))
    stamp = property(lambda s: s.p('shader_cache', 'setup.json'))
    ini = property(lambda s: s.p(INI))
    log = property(lambda s: s.p('setup.log'))

    def ini_path(self, path):
        """A path as the ini holds it: relative to the install folder when it is inside it, else absolute."""
        path = os.path.abspath(path)
        rel = os.path.relpath(path, self.dir)
        return path if rel == '.' or rel.startswith('..' + os.sep) or rel == '..' else rel.replace(os.sep, '/')

    def owned(self):
        """The ini values setup owns (settings.rs owned)."""
        return [('fs', 'exefs', self.ini_path(self.exefs)), ('fs', 'main', ''), ('fs', 'romfs', self.ini_path(self.romfs)),
                ('fs', 'mods', self.ini_path(self.mods)), ('aoc', 'dir', self.ini_path(self.dlc) if self.dlc else ''),
                ('nvn', 'shader_cache', self.ini_path(self.spirv)), ('nvn', 'bc7_cache', self.ini_path(self.bc7))]


def python_exe():
    return sys.executable


def fefw_build_cmd(inst, *args):
    return [python_exe(), '-I', os.path.join(HERE, 'fefw_build.py'), '--game', inst.dir, *args]


def build_current(inst, cpu):
    """fefw_build.py --check: ObeliskChamber was built by this package's tools for this processor."""
    if not os.path.isfile(inst.exe) or not os.path.isfile(inst.p('build', 'done.json')):
        return False
    r = subprocess.run(fefw_build_cmd(inst, '--check', '--cpu', cpu), stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
    return r.returncode == 0


def file_stamp(path):
    """Size and modification time of a file ('' when missing): enough to tell that it was replaced."""
    try:
        st = os.stat(path)
    except OSError:
        return ''
    return '%d:%d' % (st.st_size, int(st.st_mtime))


def intel_shaders(inst):
    ini = read_ini(inst.ini)
    v = ini.get('setup', 'intel_shaders') if ini else None
    return (v or '').strip().lower() in ('true', '1', 'on', 'yes')


def extractor():
    return os.path.join(TOOLS, 'shaders', 'extract_corpus.py')


def harness():
    return os.path.join(TOOLS, 'spirv_harness', 'spirv_harness')


def lighting_tool():
    return os.path.join(TOOLS, 'shaders', 'lighting_edit.py')


def shaders_current(inst):
    v = read_json(inst.stamp)
    return (isinstance(v, dict) and os.path.isfile(os.path.join(inst.spirv, 'results.tsv')) and v.get('complete') is True and
            v.get('translator_version') == SHADER_TRANSLATOR_VERSION and v.get('romfs') == inst.ini_path(inst.romfs) and
            bool(v.get('intel_shaders', False)) == intel_shaders(inst))


def lighting_marker(inst):
    return {'tool': file_stamp(lighting_tool()), 'shaders': file_stamp(os.path.join(inst.spirv, 'results.tsv'))}


def edited_modules(inst):
    try:
        return [os.path.join(inst.edited, f) for f in os.listdir(inst.edited) if f.endswith('.spv')]
    except OSError:
        return []


def lighting_current(inst, want):
    if want:
        return read_json(os.path.join(inst.edited, 'setup.json')) == lighting_marker(inst)
    return not edited_modules(inst)


def ini_current(inst):
    ini = read_ini(inst.ini)
    return ini is not None and all((ini.get(s, k) or '').replace('\\', '/') == v for s, k, v in inst.owned())


def locales_current(inst):
    return PACKAGE == inst.dir or all(os.path.isfile(inst.p('locales', f)) for f in _tables()) and os.path.isfile(inst.p('fonts', 'DejaVuSans.ttf'))


def _tables():
    try:
        return [f for f in os.listdir(os.path.join(PACKAGE, 'locales')) if f.lower().endswith('.ini')]
    except OSError:
        return []


class Runner:
    """Runs one command to its end, passing its output through (and into setup.log); Ctrl-C ends the child's group."""

    def __init__(self, log):
        self.log = log

    def run(self, cmd, cwd=None, env=None, phase=None):
        self.log.write('> %s\n' % ' '.join(cmd))
        e = dict(os.environ, PYTHONUNBUFFERED='1')
        e.update(env or {})
        proc = subprocess.Popen(cmd, cwd=cwd, env=e, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                start_new_session=True)
        err = None
        try:
            for raw in proc.stdout:
                line = raw.decode('utf-8', 'replace').rstrip('\r\n')
                self.log.write(line + '\n')
                if line.startswith('@error '):
                    err = line[7:].replace('\\n', '\n')
                    continue                        # reported once, by the step
                if line.startswith('@cancelled'):
                    continue
                print(line, flush=True)
            rc = proc.wait()
        except BaseException:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except OSError:
                pass
            proc.wait()
            raise
        self.log.flush()
        return rc, err


# ---- the steps --------------------------------------------------------------------------------------------------------------------

def step_build(inst, runner, jobs, cpu):
    if build_current(inst, cpu):
        return
    cmd = fefw_build_cmd(inst, '--exefs', inst.dump_exefs, '--jobs', str(jobs), '--cpu', cpu)
    rc, err = runner.run(cmd, cwd=inst.dir)
    if rc == 2:
        raise Cancelled()
    if rc != 0:
        raise Fail(err or 'Recompiling the game code failed (exit %d). The full log is %s.' % (rc, inst.log))


def corpus_marker(inst):
    return {'translator_version': SHADER_TRANSLATOR_VERSION, 'romfs': inst.ini_path(inst.romfs), 'exefs': inst.ini_path(inst.exefs),
            'main': file_stamp(os.path.join(inst.exefs, 'main')), 'extractor': file_stamp(extractor())}


def crashed_shaders(inst):
    try:
        lines = open(os.path.join(inst.spirv, 'results.tsv'), encoding='utf-8', errors='replace').read().splitlines()[1:]
    except OSError:
        return 0
    return sum(1 for ln in lines if len(ln.split('\t')) > 4 and ln.split('\t')[4] == 'crash')


def step_shaders(inst, runner, jobs, lighting):
    if not shaders_current(inst):
        if not os.path.isfile(harness()):
            raise Fail('The shader translator is missing (%s). Extract the release package again so tools/ is complete.' % harness())
        try:
            os.remove(inst.stamp)
        except OSError:
            pass
        marker = os.path.join(inst.corpus, 'setup-corpus.json')
        want = corpus_marker(inst)
        # The corpus is deleted once the shaders are translated, so one that is still there is from a run that stopped in the
        # translation. Its marker (written only after the extractor finished) says which dump and extractor made it.
        if read_json(marker) == want and os.path.isfile(os.path.join(inst.corpus, 'unique.tsv')):
            progress('shaders', 0, 0, 'Reusing the shaders found earlier')
        else:
            try:
                os.remove(marker)
            except OSError:
                pass
            progress('shaders', 0, 0, 'Finding the shaders in your romfs')
            cmd = [python_exe(), '-I', extractor(), '--romfs', inst.romfs, '--main', os.path.join(inst.exefs, 'main'), '--exefs', inst.exefs,
                   '--out', inst.corpus, '--jobs', str(min(jobs, 8)), '--progress']
            rc, err = runner.run(cmd, cwd=inst.dir)
            if rc != 0:
                raise Fail(err or 'Finding the shaders failed (exit %d). The full log is %s.' % (rc, inst.log))
            write_json(marker, want)
        intel = intel_shaders(inst)
        if intel:
            progress('shaders', 0, 0, '[setup] intel_shaders is on: 64-bit floats lowered to 32-bit, no barriers in divergent branches')

        def translate(n):
            cmd = [harness(), '--batch', inst.corpus, '--out', inst.spirv, '--jobs', str(n), '--no-val']   # the package never validates
            if intel:
                cmd += ['--no-float64', '--no-divergent-barriers']
            return runner.run(cmd, cwd=inst.dir)

        progress('shaders', 0, 0, 'Translating the shaders to SPIR-V')
        rc, err = translate(jobs)
        if rc != 0:
            # The harness survives translator crashes itself; once more with one job, from where it stopped (journal.tsv)
            progress('shaders', 0, 0, 'The shader translation failed (%s); trying again with one job' % (err or 'exit %d' % rc).splitlines()[0])
            rc, err = translate(1)
            if rc != 0:
                raise Fail(err or 'Translating the shaders failed (exit %d). The full log is %s.' % (rc, inst.log))
        crashed = crashed_shaders(inst)
        if crashed:
            progress('shaders', 0, 0, '%d shaders crashed the translator and were left out; the game draws without them (status "crash" in %s)'
                     % (crashed, os.path.join(inst.spirv, 'results.tsv')))
        write_json(inst.stamp, {'complete': True, 'translator_version': SHADER_TRANSLATOR_VERSION, 'romfs': inst.ini_path(inst.romfs),
                                'crashed': crashed, 'intel_shaders': intel})
        # the corpus is only the extractor's output for the translator: several GB the game never reads
        shutil.rmtree(inst.corpus, ignore_errors=True)
    lighting_step(inst, runner, lighting)


def lighting_step(inst, runner, want):
    """The optional experimental lighting shader edit. It never stops setup: when the tool cannot run, the game uses the translated shader."""
    if lighting_current(inst, want):
        return
    if not want:
        for f in edited_modules(inst):
            os.remove(f)
        for n in ('setup.json', 'edit.json'):
            try:
                os.remove(os.path.join(inst.edited, n))
            except OSError:
                pass
        progress('shaders', 0, 0, 'Decompiled lighting shader: not asked for, so the edited shader was removed.')
        return
    bindir = os.path.join(TOOLS, 'shaders', 'bin')
    have = [t for t in ('spirv-cross', 'glslang') if shutil.which(t, path=bindir + os.pathsep + os.environ.get('PATH', ''))]
    if not os.path.isfile(lighting_tool()) or len(have) < 2:
        progress('shaders', 0, 0, 'Decompiled lighting shader: skipped. It needs tools/shaders/lighting_edit.py and spirv-cross and glslang '
                 '(not in this package; put them in tools/shaders/bin or on PATH). The game uses the translated shader.')
        return
    rc, err = runner.run([python_exe(), '-I', lighting_tool(), '--spirv', inst.spirv, '--out', inst.edited], cwd=inst.dir)
    if rc != 0:
        progress('shaders', 0, 0, 'Decompiled lighting shader: the tool did not finish (%s). The game uses the translated shader.'
                 % ((err or 'exit %d' % rc).splitlines() or [''])[0])
    os.makedirs(inst.edited, exist_ok=True)
    write_json(os.path.join(inst.edited, 'setup.json'), lighting_marker(inst))


def install_locales(inst):
    """The package's language tables and fonts, when the install folder is not the package folder. A table already there is the player's own."""
    if PACKAGE == inst.dir:
        return
    for sub in ('locales', 'fonts'):
        src = os.path.join(PACKAGE, sub)
        if not os.path.isdir(src):
            continue
        os.makedirs(inst.p(sub), exist_ok=True)
        for f in os.listdir(src):
            if os.path.isfile(os.path.join(src, f)) and (sub == 'fonts' or f.lower().endswith('.ini')) and not os.path.exists(inst.p(sub, f)):
                shutil.copyfile(os.path.join(src, f), inst.p(sub, f))


def step_ini(inst):
    """Writes the ini's paths (kept: every other key, and a save folder the player chose); a first ini also gets the defaults."""
    path = inst.ini
    ini = read_ini(path)
    new = ini is None
    if new:
        ini = Ini('; ObeliskChamber.ini: settings of ObeliskChamber. Every key is described in runtime/docs/CONFIG.md. Setup writes the [fs], [aoc] and [nvn] paths.\n')
    os.makedirs(inst.mods, exist_ok=True)
    install_locales(inst)
    changed = new
    for s, k, v in inst.owned():
        if (ini.get(s, k) or '').replace('\\', '/') != v:
            ini.set(s, k, v)
            changed = True
    if not (ini.get('fs', 'save_dir') or '').strip():
        os.makedirs(inst.p('save'), exist_ok=True)
        ini.set('fs', 'save_dir', 'save')                 # relative to the install folder
        changed = True
    if new:
        # a first ini: the log next to it, the built-in temporal upscaler, the game's own frame rate
        for s, k, v in (('log', 'path', 'ObeliskChamber.log'), ('log', 'level', 'info'), ('boot', 'gfx', 'window'), ('dlss', 'upscaler', 'taau'),
                        ('fefw', 'fps60', '0'), ('fefw', 'output', 'console')):
            ini.set(s, k, v)
    if changed:
        write_atomic(path, ini.text())


# ---- the build farm's files (.farm/) ----------------------------------------------------------------------------------------------

# Files that belong to the machine that plays: a publisher drops them from what it publishes and a client's pull never overwrites or
# deletes them. rsync filter syntax, anchored at the install folder.
PER_HOST = [
    '/ObeliskChamber.ini', '/controls.ini', '/fefw.ini',              # the player's settings and key bindings
    '/pipeline_cache.bin', '/pipeline_keys.bin*',                    # Vulkan pipeline cache and its keys: this GPU and driver
    '/ObeliskChamber.log*', '/ObeliskChamber_crash*.txt', '/setup.log', '/shot_*', '/shots/', '/album/',
    '/save/',                                                         # saves
    '/mods/',                                                         # the player's mods
    '/build_options.json',                                            # build tuning of the machine that builds
    '/shader_cache/bc7/', '/shader_cache/spirv.preload.pack*',        # made while playing (texture transcodes, preload order), GPU-specific
    '/shader_cache/shader_order.txt', '/shader_order.txt',
]
# Intermediates of a build that the game does not read: left out of a publish.
BUILD_ONLY = [
    '/build/', '/nup_dump/base/', '/nup_dump/.nup_done', '/shader_cache/corpus/', '/shader_cache/.dotnet/', '/*.tmp',
]


def romfs_id(romfs):
    """A hash of every romfs file's path, size and modification time (16 hex digits): a client that has the same id skips comparing
    the files (the Longshot farm's romfs_id, docs/longshot-farm.md). A romfs unpacked again gets new times, so a new id."""
    import hashlib
    h = hashlib.sha256()
    rows = []
    stack = [romfs]
    while stack:
        d = stack.pop()
        with os.scandir(d) as it:
            for e in it:
                if e.is_dir(follow_symlinks=False):
                    stack.append(e.path)
                else:
                    st = e.stat(follow_symlinks=False)
                    rows.append((os.path.relpath(e.path, romfs), st.st_size, st.st_mtime_ns))
    for rel, size, mt in sorted(rows):
        h.update(('%s\0%d\0%d\n' % (rel, size, mt)).encode('utf-8', 'surrogateescape'))
    return h.hexdigest()[:16]


def farm_files(inst):
    want = read_json(os.path.join(HERE, 'dump_hashes.json')) or {}
    done = read_json(inst.p('build', 'done.json')) or {}
    rom = inst.ini_path(inst.romfs)
    fields = [('format', 1), ('game', '%s (%s)' % (want.get('title', ''), want.get('program_id', ''))), ('version', want.get('version', '')),
              ('main_build_id', want.get('main_build_id', '')), ('variant', (done.get('tools') or {}).get('cpu', '')),
              ('exe', EXE), ('exe_sha256', done.get('exe_sha256', '')), ('built', done.get('finished', '')),
              ('build_id', '%s.%s' % ((done.get('tools') or {}).get('cpu', ''), done.get('exe_sha256', '')[:12])),
              ('romfs', rom), ('romfs_id', romfs_id(inst.romfs)), ('relocatable', 0 if any(os.path.isabs(v) for _, _, v in inst.owned() if v) else 1)]
    return {'manifest': ''.join('%s=%s\n' % kv for kv in fields), 'per-host': '\n'.join(PER_HOST) + '\n', 'build-only': '\n'.join(BUILD_ONLY) + '\n'}


def step_farm(inst):
    for name, text in farm_files(inst).items():
        path = inst.p('.farm', name)
        try:
            if open(path, encoding='utf-8').read() == text:
                continue
        except OSError:
            pass
        write_atomic(path, text)


def farm_current(inst):
    return all(os.path.isfile(inst.p('.farm', n)) for n in ('manifest', 'per-host', 'build-only')) and \
        open(inst.p('.farm', 'per-host'), encoding='utf-8').read() == '\n'.join(PER_HOST) + '\n'


def resolve(args, inst_dir):
    """The dump to use: (Install, the .nup to unpack or None, whether that unpack is still to do)."""
    want = read_json(os.path.join(HERE, 'dump_hashes.json')) or {}
    want_id, want_version = want.get('main_build_id', ''), want.get('version', '')
    given = os.path.abspath(args.game)
    nup = given if os.path.isfile(given) and given.lower().endswith('.nup') else None
    if os.path.isfile(given) and nup is None:
        raise Fail('%s is a file, not a game folder or a .nup package.' % given)
    if nup:
        root = os.path.join(inst_dir, 'nup_dump')
        todo = not nup_current(nup, root)
        if todo:
            return None, nup, root, want_id, want_version
    else:
        root = given
    chosen, dlc = scan_dump(root, want_id, want_version)
    return Install(inst_dir, chosen['exefs'], chosen['romfs'], dlc), nup, root, want_id, want_version


def steps_current(inst, nup, root, cpu, lighting):
    cur = {'unpack': True if nup is None else nup_current(nup, root)}
    cur['build'] = build_current(inst, cpu)
    cur['shaders'] = shaders_current(inst) and lighting_current(inst, lighting)
    cur['ini'] = ini_current(inst) and locales_current(inst)
    cur['farm'] = farm_current(inst)
    return cur


def main():
    ap = argparse.ArgumentParser(description='Native Linux setup: your dump or .nup becomes a playable install.')
    ap.add_argument('--game', required=True, help='your decrypted dump (a folder with exefs/ and romfs/, or a dump root) or a .nup package; only read')
    ap.add_argument('--install', help='the install folder (default: the package folder); the ELF, exefs, shader cache, save/ and the ini go here')
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) - 1), help='parallel compile and translation jobs (memory: about 2 GiB each)')
    ap.add_argument('--cpu', default='auto', help='the build for the processor: fma, compat, auto, or a family for a build farm: znver2 (Steam Deck), znver3, znver4, znver5')
    ap.add_argument('--lighting-edit', action='store_true', help='experimental decompiled lighting shader (needs spirv-cross and glslang)')
    ap.add_argument('--check', action='store_true', help='only say whether every step is current (JSON line); exit 0 current, 3 not')
    args = ap.parse_args()
    inst_dir = os.path.abspath(args.install or PACKAGE)
    if ':' in inst_dir:
        say('error', 'The install folder path contains a ":" (%s), which the bundled compiler cannot handle. Rename the folder.' % inst_dir)
        return 1
    t0 = time.time()
    times = {}
    log = None
    try:
        if not os.path.isfile(os.path.join(HERE, 'fefw_build.py')):
            raise Fail('fefw_build.py is missing next to setup.py: run this from the release package (tools/build/setup.py).')
        if not os.path.isfile(os.path.join(HERE, 'zig', 'zig')) and not os.environ.get('FEFW_ZIG'):
            zig = shutil.which('zig')
            if zig:
                os.environ['FEFW_ZIG'] = zig               # development and farm builders: the system Zig
            elif not args.check:
                raise Fail('No Zig compiler: tools/build/zig/zig is missing, FEFW_ZIG is not set and there is no zig on PATH.')
        if args.check:
            inst, nup, root, _, _ = resolve(args, inst_dir)
            if inst is None:
                print(json.dumps({'current': False, 'steps': {'unpack': False}}), flush=True)
                return 3
            cur = steps_current(inst, nup, root, args.cpu, args.lighting_edit)
            print(json.dumps({'current': all(cur.values()), 'steps': cur}), flush=True)
            return 0 if all(cur.values()) else 3
        os.makedirs(inst_dir, exist_ok=True)
        log = open(os.path.join(inst_dir, 'setup.log'), 'a', encoding='utf-8')
        log.write('--- setup %s: %s\n' % (time.strftime('%Y-%m-%d %H:%M:%S'), args.game))
        runner = Runner(log)
        try:
            os.nice(10)                      # the BELOW_NORMAL of the Windows setup: the lifter and the compilers inherit it
        except OSError:
            pass
        # 1. unpack
        inst, nup, root, _, _ = resolve(args, inst_dir)
        if inst is None:
            t = time.time()
            last = {'at': 0.0, 'f': -1.0}

            def report(done, total, name):
                f = done / total if total else 1.0
                if f - last['f'] >= 0.005 or time.time() - last['at'] > 5 or done == total:
                    last['f'], last['at'] = f, time.time()
                    progress('unpack', done, total, 'Unpacking your .nup package: %s' % name if name else 'Unpacked your .nup package')

            nup_extract(nup, root, report)
            times['unpack'] = round(time.time() - t, 1)
            inst, nup, root, _, _ = resolve(args, inst_dir)
        else:
            progress('unpack', 1, 1, 'Game files: %s' % inst.dump_exefs)
        say('progress', 'dump', 1, 1, 'exefs %s, romfs %s' % (inst.dump_exefs, inst.romfs))
        # 2. build
        t = time.time()
        step_build(inst, runner, args.jobs, args.cpu)
        times['build'] = round(time.time() - t, 1)
        # 3. shaders
        t = time.time()
        step_shaders(inst, runner, args.jobs, args.lighting_edit)
        times['shaders'] = round(time.time() - t, 1)
        # 4. ini
        progress('ini', 0, 1, 'Writing %s' % INI)
        step_ini(inst)
        step_farm(inst)
        progress('ini', 1, 1, 'Ready: run ./%s in %s (%d s; %s)' % (EXE, inst.dir, time.time() - t0,
                                                                     ', '.join('%s %ss' % kv for kv in times.items())))
        return 0
    except (Cancelled, KeyboardInterrupt):
        say('cancelled', 'Setup stopped. Run it again to continue where it stopped.')
        return 2
    except Fail as e:
        say('error', str(e).replace('\n', '\\n'))
        return 1
    except Exception as e:                     # an unexpected failure: say what it was, plainly
        say('error', '%s: %s' % (type(e).__name__, str(e).replace('\n', '\\n')))
        return 1
    finally:
        if log:
            log.close()


if __name__ == '__main__':
    sys.exit(main())
