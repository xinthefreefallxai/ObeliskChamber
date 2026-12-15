# SPDX-License-Identifier: GPL-3.0-or-later
"""One rule, three copies: Eden's module layout for PC-relative targets that leave their module. Set up builds the layout from the
patched NSOs (game-build/release/fefw_build.py emulator_file_layout) and maps addresses with map_cross_file_target; the lifter maps them in lifted code
(recomp/nxrecomp/program.py Env.pcrel); the guest interpreter maps them at run time (runtime/src/core/interp/cross_file_jumps.h
map_cross_file_target, built here as cross_file_jumps_check). This feeds the same layouts and addresses to all three and checks they agree: forward
and backward branches into every other module, ADRP pages next to module boundaries, a module whose .bss a whole file made smaller,
targets in pc's own module, and targets outside the whole layout. Run (Linux / WSL, clang++ or g++):
python3 runtime/tests/interp/cross_file_jumps_check.py"""
import os
import shutil
import subprocess
import sys
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'game-build', 'release'))
sys.path.insert(0, os.path.join(ROOT, 'recomp'))
import fefw_build as fb  # noqa: E402
from nxrecomp import program  # noqa: E402

PAGE = 0x1000


def nso(text, ro, data, bss):
    """A plain NSO with segments of these sizes back to back (page-aligned memory offsets) and this .bss."""
    hdr = bytearray(0x100)
    hdr[0:4] = b'NSO0'
    body, fo, mo = bytearray(), 0x100, 0
    for i, sz in enumerate((text, ro, data)):
        hdr[0x10 + 0x10 * i:0x1C + 0x10 * i] = fo.to_bytes(4, 'little') + mo.to_bytes(4, 'little') + sz.to_bytes(4, 'little')
        hdr[0x60 + 4 * i:0x64 + 4 * i] = sz.to_bytes(4, 'little')
        body += bytes(sz)
        fo += sz
        mo = (mo + sz + PAGE - 1) & ~(PAGE - 1)
    hdr[0x3C:0x40] = bss.to_bytes(4, 'little')
    return bytes(hdr + body)


# text, rodata, data, .bss per module: odd sizes so the page rounding of data's end + .bss matters
SIZES = {'rtld': (0x3100, 0x800, 0x240, 0x1000), 'main': (0x52000, 0x9100, 0x2280, 0x33000), 'subsdk0': (0x8000, 0x1000, 0x400, 0x800),
         'subsdk1': (0x4100, 0x700, 0x300, 0), 'subsdk2': (0x2000, 0x900, 0x180, 0x2200), 'sdk': (0x41000, 0x7000, 0x1900, 0x15000)}


def layouts(tmp):
    """(name, Set up's layout) for the plain NSOs as dumped, and after a whole file gave main and sdk a smaller .bss."""
    plain = os.path.join(tmp, 'plain')
    os.makedirs(plain)
    files = {m[0]: os.path.join(plain, m[1]) for m in fb.MODULES}
    for name, (t, r, d, b) in SIZES.items():
        with open(files[name], 'wb') as f:
            f.write(nso(t, r, d, b))
    out = [('as dumped', fb.emulator_file_layout(plain))]
    for name in ('main', 'sdk'):                    # the module now ends 0x2000 / 0x10000 earlier (fb.grow_image resizes both ways)
        with open(files[name], 'rb') as f:
            data = f.read()
        end = fb.nso_image_end(data, fb.nso_segments(data))
        fb.grow_image(files[name], end - (0x2000 if name == 'main' else 0x10000))
    out.append(('smaller .bss in main and sdk', fb.emulator_file_layout(plain)))
    return out


def queries(layout):
    """(pc, target) pairs: from a few pcs in every module (start, middle, last word, in .data), to the Eden position of points in
    every other module (start, middle, last byte, one past the end) as a branch or as an ADRP page, plus own-module and outside
    targets."""
    qs = []
    for _, base, off, size in layout:
        for pc in (base, base + (size // 2 & ~3), base + size - 4):
            for _, _, o2, s2 in layout:
                for p in (o2, o2 + s2 // 2, o2 + s2 - 1, o2 + s2):
                    t = pc + (p - (off + (pc - base)))            # what a branch at pc reaches on Eden
                    qs.append((pc, t))
                    qs.append((pc, t & ~(PAGE - 1)))               # ADRP: the page of that address
                    qs.append((pc, (t & ~(PAGE - 1)) - PAGE))      # and the page before it (boundaries)
            qs.append((pc, base + 0x40))                           # own module
            qs.append((pc, pc - (off + (pc - base)) - 0x1000))      # before rtld's start in Eden's layout
    end = max(o + s for _, _, o, s in layout)
    _, base, off, size = layout[0]
    qs.append((base, base + (end - off) + 0x5000))                 # past sdk's end
    qs.append((0x7300000000, 0x7300001000))                        # pc in no module
    return qs


def lifter_pcrel(layout, pc, target):
    """recomp/nxrecomp/program.py Env.pcrel for the module holding pc, with pc's instruction in mod-patched bytes."""
    m = next((m for m in layout if m[1] <= pc < m[1] + m[3]), None)
    if m is None:
        return target
    env = types.SimpleNamespace(layout=layout, base=m[1], img=types.SimpleNamespace(end=m[1] + m[3]), holds_plain=lambda lo, hi: True)
    return program.Env.pcrel(env, pc, target)


def setup_map(layout, pc, target):
    m = next((m for m in layout if m[1] <= pc < m[1] + m[3]), None)
    return fb.map_cross_file_target(layout, m[1] if m else 0, pc, target)[1]


def main():
    tmp = tempfile.mkdtemp()
    try:
        exe = os.path.join(tmp, 'cross_file_jumps_check')
        subprocess.check_call([os.environ.get('CXX', 'clang++'), '-std=c++20', '-O1', '-Wall', os.path.join(HERE, 'cross_file_jumps_check.cpp'),
                               '-o', exe])
        bad = total = 0
        for name, layout in layouts(tmp):
            qs = queries(layout)
            text = 'L %d\n' % len(layout) + ''.join('%x %x %x\n' % (b, o, s) for _, b, o, s in layout)
            text += ''.join('Q %x %x\n' % (pc, t & (2**64 - 1)) for pc, t in qs)
            got = subprocess.run([exe], input=text, capture_output=True, text=True, check=True).stdout.split()
            mapped = 0
            for (pc, t), g in zip(qs, got):
                a, b_, c = lifter_pcrel(layout, pc, t) & (2**64 - 1), setup_map(layout, pc, t) & (2**64 - 1), int(g, 16)
                total += 1
                mapped += a != t & (2**64 - 1)
                if not a == b_ == c:
                    bad += 1
                    if bad <= 10:
                        print('DIFF %s: pc 0x%x target 0x%x: lifter 0x%x, Set up 0x%x, runtime 0x%x' % (name, pc, t, a, b_, c))
            if len(got) != len(qs):
                print('runtime answered %d of %d' % (len(got), len(qs)))
                bad += 1
            print('%s: %d queries, %d mapped to another module' % (name, len(qs), mapped))
        print('cross_file_jumps_check: %s (%d queries)' % ('ok' if not bad else '%d differ' % bad, total))
        return 1 if bad else 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
