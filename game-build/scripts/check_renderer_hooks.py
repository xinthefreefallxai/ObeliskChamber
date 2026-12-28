# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify the source build's renderer callouts in the final lifted functions and write their linked inventory."""
import hashlib
from pathlib import Path
import re
import struct
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / 'recomp' if (HERE / 'recomp').is_dir() else HERE.parents[1] / 'recomp'))
from nxrecomp.program import Env, Image, MOD_SITES_MARK, load_sites

BASE = 0x7100000000
# Whole guest functions, including the two frames between graph and depth. Offsets within each
# function are identical on both builds. Verify the input after applying the lift's patches.
BUILDS = {
    'DB93B0125F4850601D61C3EDDE012F8EB2ECFE77': (
        (0xb49340, 296, '4863e45cd6997b4f3c0b1213c6e99c62a15a021db2020ca39a0ae6348b647a2b'),
        (0xb6fa10, 528, '4f953c8ca6fd14a24cbb9e9b050a0625ab82777acbfaf13410b22b3fffc983b8'),
        (0xc77ae0, 1660, 'b4612b07b01c5d350c09e1ffb1049f5d5eba3a252385ace8d2f57fc19546a1f1'),
        (0x5cc7c0, 948, '350d4c765f8a858ddf2f82620c7b8e8e5d791c25d2b1e1bc674d0a57c2dab049'),
        (0xbaf410, 84, '541972d59ebffc1a300ed6e3bb8ae75a80741b5b15a596e1f2f24f2594c5d250'),
        (0xbaf170, 160, 'd1aa467deb04d6be65dd1566f13e3305b1ac03b926fc2002f3ea69a3d4e465bf'),
    ),
    'BDE67CF40E0FE77113188F3AA9D01DD545C6B536': (
        (0xb4f700, 296, '4863e45cd6997b4f3c0b1213c6e99c62a15a021db2020ca39a0ae6348b647a2b'),
        (0xb75dd0, 528, '68f882bfb394e907b9bcbfddd9e16b0f2855ba644994d77b488dbab2833e31fa'),
        (0xc7df40, 1660, 'c807a5837ee6cfc63fd184bba92b7a05d2b47d2955f5b033193bbde52a818684'),
        (0x5cc7c0, 948, '350d4c765f8a858ddf2f82620c7b8e8e5d791c25d2b1e1bc674d0a57c2dab049'),
        (0xbb5810, 84, 'e18cddd1b0137e6ec717a2fcda28b5d1c8e9c33983fdb45e1224f59ea2c3153a'),
        (0xbb5570, 160, 'fd84ff7a3323285fb196c828e824b74f103fd8f51aff5e7d5a4fd31532a03ea7'),
    ),
}
SITES = (('inline', 0, 0), ('inline', 0, 0xc8), ('inline', 0, 0xcc), ('inline', 0, 0x124),
         ('midhook', 1, 0x19c), ('midhook', 2, 0x3d0), ('inline', 3, 0))
CALL = re.compile(r'\bnx_site_(inline|midhook)\(c, 0x([0-9a-f]+)ULL\)')


def checked_input(functions, word):
    for start, size, digest in functions:
        data = b''.join(struct.pack('<I', word(BASE + pc)) for pc in range(start, start + size, 4))
        if len(data) != size or hashlib.sha256(data).hexdigest() != digest:
            print(f'main: experimental 3D renderer unavailable, changed function at main+0x{start:x}')
            return False
    return True


def required(functions):
    return [(kind, BASE + functions[i][0] + offset) for kind, i, offset in SITES]


def describe(calls):
    return ', '.join(f'{kind} 0x{pc:x}' for kind, pc in calls) or 'none'


class MissingCalls(ValueError):
    def __init__(self, message, missing):
        super().__init__(message)
        self.missing = missing


def emitted(functions, shards, module, midhooks=None):
    """Check each dispatch entry and every static copy independently. A mid continuation
    must start at the original instruction without calling its own hook a second time."""
    sites = required(functions)
    pairs = set(sites)
    roots = {BASE + start: BASE + start + size for start, size, _ in functions}
    # Older builds have additional mid hooks before these sites, hence additional
    # copies of later calls. Find their entries in the generated dispatch table.
    entries = {}
    for addr in re.findall(r'\{ 0x([0-9a-f]+)ULL, f_\1 \}', module):
        pc = int(addr, 16)
        for start, end in roots.items():
            if start <= pc < end:
                entries[pc] = end
    needed = roots.keys() | {pc for kind, pc in sites if kind == 'midhook'}
    if needed - entries.keys():
        raise ValueError('missing dispatch entries ' + ', '.join(hex(a) for a in sorted(needed - entries.keys())))
    # A midhook runs to its containing function's end. A branch out of that continuation
    # may discover another entry, which the lifter ends at the next known entry.
    if midhooks is not None:
        ordered = sorted(entries)
        for pc, following in zip(ordered, ordered[1:]):
            if pc not in roots and pc not in midhooks:
                entries[pc] = min(entries[pc], following)
    seen = set()
    found = []
    header = re.compile(r'\bvoid (f|fi|u|o)_(' + '|'.join(f'{pc:x}' for pc in entries) + r')\(Ctx [^\n{]*\) \{')
    for name, text in shards:
        for match in header.finditer(text):
            form, addr = match.groups()
            pc = int(addr, 16)
            body = text[match.end():text.index('\n}', match.end())]
            if form not in ('f', 'fi') or 'guest_unimpl(' in body or f'c->fn = 0x{addr}ULL;' not in body:
                raise ValueError(f'{name}: unexpected renderer function {form}_{addr}')
            calls = [(kind, int(a, 16)) for kind, a in CALL.findall(body) if (kind, int(a, 16)) in pairs]
            expected = [(k, a) for k, a in sites if pc <= a < entries[pc] and (k != 'midhook' or a != pc)]
            if calls != expected:
                raise MissingCalls(f'{name}: {form}_{addr} emitted {describe(calls)}, expected {describe(expected)}',
                                   set(expected) - set(calls))
            if form == 'f':
                if pc in seen:
                    raise ValueError(f'{name}: duplicate function {addr}')
                seen.add(pc)
                if pc in roots:
                    found.extend(calls)
    if seen != entries.keys() or sorted(found) != sorted(sites):
        raise ValueError('missing lifted functions ' + ', '.join(hex(a) for a in sorted(entries.keys() - seen)))
    return found


def mod_sources(sites, conflicts):
    names = []
    in_mods = False
    for line in Path(sites).read_text(encoding='utf-8').splitlines():
        if line.startswith(MOD_SITES_MARK):
            in_mods = True
        fields, _, source = line.partition('#')
        if in_mods and fields.strip() and source.strip():
            kind, addr = fields.split()[:2]
            if (kind, int(addr, 16)) in conflicts:
                names.append(source.strip())
    return ', '.join(names)


def inventory(env, functions, sites, shards, module):
    if not checked_input(functions, env.word):
        return [], 'function changed'
    try:
        return emitted(functions, shards, module, env.sites['midhook']), ''
    except ValueError as exc:
        # A working mod can share the function or even the hook. Only a different hook
        # at the exact instruction whose required call is absent is a site conflict.
        missing = exc.missing if isinstance(exc, MissingCalls) else set()
        conflicts = {(k, a) for k, a in env.mod_sites if k in ('inline', 'midhook', 'entryhook')
                     and any(a == pc and k != kind for kind, pc in missing)}
        mods = mod_sources(sites, conflicts) if conflicts else ''
        why = 'mod site conflict' if conflicts else 'missing hook'
        detail = f' with {mods}' if mods else ''
        warning = f'Warning: experimental 3D renderer unavailable{detail} ({why}): {exc}. Game remains available.'
        # Build tools on Windows can redirect stdout through a legacy code page.
        encoding = getattr(sys.stdout, 'encoding', None) or 'utf-8'
        print(warning.encode(encoding, errors='backslashreplace').decode(encoding))
        return [], why


def verify(main, build, sites, folder, count):
    data = main.read_bytes()
    if data[:4] != b'NSO0' or data[64:84].hex().upper() != build or build not in BUILDS:
        raise ValueError('main: mismatched renderer build ID')
    env = Env(Image.from_nso(data, BASE, 'main'))
    load_sites(sites, env)
    functions = BUILDS[build]
    shards = ((p.name, p.read_text(encoding='utf-8')) for p in
              (folder / f'c_{i:03d}.cpp' for i in range(count)))
    return inventory(env, functions, sites, shards, (folder / 'module_main.cpp').read_text(encoding='utf-8'))


def generate(main, build, sites, folder, count, output):
    calls, reason = verify(main, build, sites, folder, count)
    lines = ['#include "nxrt/hooks.h"', f'extern "C" void fefw_main_hooks_{build}() {{']
    if calls:
        lines.append('    static constexpr nxrt::EmittedHook sites[] = {')
        for kind, pc in calls:
            enum = 'Inline' if kind == 'inline' else 'Mid'
            lines.append(f'        {{0x{pc:x}ULL, nxrt::HookKind::{enum}}},')
        lines.extend(['    };', f'    nxrt::set_emitted_hooks("{build}", sites);'])
        print(f'main {build}: verified {len(calls)} renderer callouts')
    else:
        lines.append(f'    nxrt::set_emitted_hooks("{build}", {{}}, "{reason}");')
    lines.append('}')
    output.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def release_record(build, calls, reason):
    """A member of the same archive as the main functions, referenced by the release stub."""
    ordered = required(BUILDS[build])
    if calls and sorted(calls) != sorted(ordered):
        raise ValueError('incomplete renderer record')
    if not calls and reason not in ('function changed', 'mod site conflict', 'missing hook'):
        raise ValueError('missing reason for an empty renderer record')
    pcs = ', '.join(f'0x{pc:x}ULL' for _, pc in ordered) if calls else ''
    kinds = ', '.join('1' if kind == 'midhook' else '0' for kind, _ in ordered) if calls else ''
    return ('#include "fefw_rt_api.h"\n'
            f'extern "C" const FefwRendererHooks fefw_renderer_{build} = {{\n'
            f'    sizeof(FefwRendererHooks), {len(calls)}, "{build}", "{reason}",\n'
            f'    {{{pcs}}}, {{{kinds}}}\n}};\n')


def swap_changes_renderer(build, folder):
    """Changing a verified function needs a combined lift, including static copies.
    A replacement elsewhere can keep using the executable's verified main."""
    functions = BUILDS[build]
    table = folder / 'swap_table.cpp'
    sources = list(folder.glob('*.cpp'))
    if not sources:
        return False
    if not table.is_file():
        return True
    text = table.read_text(encoding='utf-8')
    targets = re.findall(r'\{ 0x([0-9a-f]+)ULL, f_\1 \}', text)
    count = re.search(r'fns, (\d+), imports,', text)
    if not count or len(targets) != int(count[1]):
        return True
    for source in sources:
        if source != table:
            targets.extend(re.findall(r'\bvoid (?:fi|u|o)_([0-9a-f]+)\(', source.read_text(encoding='utf-8')))
    return any(start <= int(addr, 16) - BASE < start + size
               for addr in targets for start, size, _ in functions)


if __name__ == '__main__':
    try:
        generate(Path(sys.argv[1]), sys.argv[2], sys.argv[3], Path(sys.argv[4]), int(sys.argv[5]), Path(sys.argv[6]))
    except (OSError, ValueError) as exc:
        sys.exit(f'Cannot verify main: {exc}')
