# SPDX-License-Identifier: GPL-3.0-or-later
"""Eden's module layout for mod code (program.Env.layout / pcrel, add_entries): a PC-relative target that leaves a module from
mod-patched bytes is mapped to this build's module bases; code a mod wrote in .data becomes a code range. Run:
python recomp/tests/cross_file_jumps_test.py"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
from nxrecomp.image import Image  # noqa: E402
from nxrecomp.lift import Lifter  # noqa: E402
from nxrecomp import program  # noqa: E402
from nxrecomp.program import Env, add_entries  # noqa: E402

MAIN, SDK = 0x7100000000, 0x7500000000
MAIN_SIZE, SDK_SIZE = 0x10000, 0x8000
# Eden: rtld (0x4000) at 0, main right after it, sdk after main
LAYOUT = [('rtld', 0x7700000000, 0, 0x4000), ('main', MAIN, 0x4000, MAIN_SIZE), ('sdk', SDK, 0x4000 + MAIN_SIZE, SDK_SIZE)]


def bl(pc, target):
    return 0x94000000 | (((target - pc) >> 2) & 0x3FFFFFF)


def env_for(words, plain=True, layout=True):
    mem = bytearray(MAIN_SIZE)
    for off, w in words.items():
        struct.pack_into('<I', mem, off, w)
    env = Env(Image('main', MAIN, bytes(mem), (0, 0x8000)))
    env.plain = [(MAIN + 0x100, MAIN + 0x200)] if plain else []
    env.layout = LAYOUT if layout else []
    env.ends = {MAIN + 0x100: MAIN + 0x200}
    env.starts = sorted(env.ends)
    return env


def main():
    pc = MAIN + 0x100
    emulator_sdk_entry = (0x4000 + MAIN_SIZE + 0x40) - (0x4000 + 0x100) + pc   # what the BL reaches on Eden, seen from our main base
    env = env_for({0x100: bl(pc, emulator_sdk_entry)})
    assert env.pcrel(pc, emulator_sdk_entry) == SDK + 0x40
    out = Lifter(pc, pc + 4, env).lift(env.word(pc), pc)
    assert 'call_indirect(c, 0x%xULL)' % (SDK + 0x40) in out, out
    # into rtld, below main on Eden
    assert env.pcrel(pc, pc - 0x100 - 0x1000) == 0x7700000000 + 0x3000
    # inside main: unchanged; outside every module: unchanged
    assert env.pcrel(pc, MAIN + 0x4000) == MAIN + 0x4000
    far = MAIN + 0x4000 + MAIN_SIZE + SDK_SIZE + 0x100000
    assert env.pcrel(pc, far) == far
    # the game's own code (not mod-patched) and no layout: unchanged
    assert env_for({}, plain=False).pcrel(pc, emulator_sdk_entry) == emulator_sdk_entry
    assert env_for({}, layout=False).pcrel(pc, emulator_sdk_entry) == emulator_sdk_entry
    # ADRP: the page is mapped, so ADRP + ADD lands at the same offset in sdk
    adrp_target_page = (pc & ~0xFFF) + 0x10000                            # main page 0x4000 on Eden + 0x10000 = sdk page 0x14000
    imm = (adrp_target_page - (pc & ~0xFFF)) >> 12
    w = 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | 3
    env2 = env_for({0x100: w})
    out = Lifter(pc, pc + 4, env2).lift(w, pc)
    assert '0x%xULL' % (SDK + 0x0) in out, out
    # code a mod wrote in .data: a code range with its end; text entries come back for discovery
    env3 = env_for({})
    text = add_entries(env3, [(MAIN + 0xC000, MAIN + 0xC100), (MAIN + 0x300, 0), (MAIN + 0x20000, MAIN + 0x20010)], log=lambda *a: None)
    assert text == [MAIN + 0x300], text
    assert env3.is_code(MAIN + 0xC080) and not env3.is_code(MAIN + 0xC100) and env3.code_hi == MAIN + 0xC100
    assert env3.extent(MAIN + 0xC000) == MAIN + 0xC100 and env3.region_end(MAIN + 0xC040) == MAIN + 0xC100
    assert 'f_%x(c);' % (MAIN + 0xC000) == env3.call(MAIN + 0xC000)
    # the worker processes rebuild the Env from the spec (make_env): the layout and the code ranges must come with it
    img = env3.img
    orig = program.open_image
    program.open_image = lambda spec: img
    try:
        w = program.make_env({'game': None, 'ends': env3.ends, 'jt': {}, 'pads': [], 'catchers': [], 'plain': [(0x100, 0x200)],
                              'layout': LAYOUT, 'code_extra': env3.code_extra})
    finally:
        program.open_image = orig
    assert w.layout == LAYOUT and w.code_extra == env3.code_extra and w.is_code(MAIN + 0xC080)
    assert w.pcrel(pc, emulator_sdk_entry) == SDK + 0x40
    print('cross_file_jumps_test: ok')


if __name__ == '__main__':
    main()
