# SPDX-License-Identifier: GPL-3.0-or-later
"""program.mod_code_refs: mod code that only a pointer or an ADR / ADRP + ADD reaches becomes a lift entry, and nothing changes
without exefs patches. Made-up words only (no game data). Run: python recomp/tests/mod_code_refs_test.py"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
from nxrecomp import program  # noqa: E402

BASE = 0x7100000000
TEXT = 0x10000                        # module offsets: text [0, TEXT)
RELATIVE = 0x403
NOP, RET, MOVZ = 0xD503201F, 0xD65F03C0, 0xD2800020


def adr(pc, t, rd=0):
    imm = (t - pc) & 0x1FFFFF
    return 0x10000000 | ((imm & 3) << 29) | ((imm >> 2) << 5) | rd


def adrp(pc, t, rd=0):
    imm = (((t & ~0xFFF) - (pc & ~0xFFF)) >> 12) & 0x1FFFFF
    return 0x90000000 | ((imm & 3) << 29) | ((imm >> 2) << 5) | rd


def add_imm(rd, rn, imm12):
    return 0x91000000 | (imm12 << 10) | (rn << 5) | rd


class Img:
    def __init__(self, words, relocs):
        self.words, self._relocs = words, relocs

    def relocs(self):
        return self._relocs

    def word(self, addr):
        return self.words.get(addr, 0)


class FakeEnv:
    holds_plain = program.Env.holds_plain

    def __init__(self, words, relocs, plain, ends):
        self.img = Img(words, relocs)
        self.base, self.text_lo, self.text_hi = BASE, BASE, BASE + TEXT
        self.plain = sorted((BASE + lo, BASE + hi) for lo, hi in plain)
        self.ends = {BASE + a: BASE + b for a, b in ends.items()}

    def word(self, addr):
        return self.img.word(addr)


def main():
    game_fn, game_end = 0x1000, 0x1100              # a game function; mod code goes in the padding after it
    ptr_code, adr_code, adrp_code, branch_code = 0x1100, 0x1120, 0x1140, 0x1160
    stub = 0x2000                                     # mod stub that makes addresses (in a patched range)
    words = {BASE + stub: adr(BASE + stub, BASE + adr_code, 1),
             BASE + stub + 4: adrp(BASE + stub + 4, BASE + adrp_code, 2),
             BASE + stub + 8: 0xD503201F,             # nop between the pair
             BASE + stub + 12: add_imm(2, 2, adrp_code & 0xFFF),
             BASE + adr_code: NOP, BASE + adrp_code: NOP}      # code at both targets (a zero word is not taken)
    relocs = [(0x20000, RELATIVE, ptr_code),          # an edited pointer in data -> mod code
              (0x20008, RELATIVE, game_fn),           # a pointer to a function that is already an entry
              (0x20010, RELATIVE, 0x3000),            # a pointer into game code no mod touched
              (0x20018, RELATIVE, 0x30000)]           # a pointer outside text
    plain = [(0x1100, 0x1180), (stub, stub + 16), (0x20000, 0x20008)]
    ends = {game_fn: game_end, stub: stub + 16, branch_code: 0x1180}   # branch_code: discovery already lists it
    got = program.mod_code_refs(FakeEnv(words, relocs, plain, ends))
    assert got == [BASE + ptr_code, BASE + adr_code, BASE + adrp_code], [hex(a) for a in got]

    # no exefs patches: nothing, whatever the pointers say
    assert program.mod_code_refs(FakeEnv(words, relocs, [], ends)) == []

    # a pointer into game code the mod did not patch is left to funcs.analyse
    only = [(0x20010, RELATIVE, 0x3000)]
    assert program.mod_code_refs(FakeEnv({}, only, plain, ends)) == []

    # an ADRP whose register is set again by another ADRP before any ADD does not pair with a later ADD
    words2 = {BASE + stub: adrp(BASE + stub, BASE + adrp_code, 3),
              BASE + stub + 4: adrp(BASE + stub + 4, BASE + 0x5000, 3),
              BASE + stub + 8: add_imm(3, 3, adrp_code & 0xFFF)}
    got2 = program.mod_code_refs(FakeEnv(words2, [], plain, ends))
    assert BASE + adrp_code not in got2, [hex(a) for a in got2]
    # one ADRP, several ADDs of its register: every address is taken (adrp x9, p; add x0, x9, #f; add x1, x9, #g), up to where x9
    # stops holding the page (an ADD that writes x9, or a BL)
    two, other = 0x1100, 0x1140
    words2b = {BASE + stub: adrp(BASE + stub, BASE + two, 9),
               BASE + stub + 4: add_imm(0, 9, two & 0xFFF),
               BASE + stub + 8: add_imm(1, 9, other & 0xFFF),
               BASE + two: NOP, BASE + other: NOP}
    got2b = program.mod_code_refs(FakeEnv(words2b, [], plain, {}))
    assert got2b == [BASE + two, BASE + other], [hex(a) for a in got2b]
    for stop in (add_imm(9, 9, 0x10), 0x94000000 | 0x100, 0xF9400129, 0xD61F0200, 0xD65F03C0,
                 0xA94027E0, 0xF8408D20, 0xA8C127E0):   # add x9, x9 / bl / ldr x9, [x9] / br x16 / ret / ldp x0, x9, [sp] /
        #                                        ldr x0, [x9, #8]! / ldp x0, x9, [sp], #16
        words2c = dict(words2b)
        words2c[BASE + stub + 8], words2c[BASE + stub + 12] = stop, add_imm(1, 9, other & 0xFFF)
        got2c = program.mod_code_refs(FakeEnv(words2c, [], plain, {}))
        assert BASE + other not in got2c, ([hex(a) for a in got2c], hex(stop))
    # a plain load off x9 (adrp x9, g; ldr w2, [x9, #0x10]; add x1, x9, #g) leaves x9 the page: the ADD is still taken
    words2d = dict(words2b)
    words2d[BASE + stub + 8], words2d[BASE + stub + 12] = 0xB9401122, add_imm(1, 9, other & 0xFFF)
    got2d = program.mod_code_refs(FakeEnv(words2d, [], plain, {}))
    assert BASE + other in got2d, [hex(a) for a in got2d]
    # CASP x8, x9 (writes x9 as Rs + 1) and SVC (x0..x7) end it
    assert program.may_write_reg(0x48287C40, 9) and program.may_write_reg(0xD4000001, 0)
    assert not program.may_write_reg(0xB9401122, 9) and not program.may_write_reg(0xF9000120, 9)   # ldr w2 / str x0, [x9]
    # stores keep their sources: stp x0, x9, [sp] and str x9, [sp, #8] leave x9; ldr x9 / ldp x0, x9 / ldxr x9 write it,
    # stxr w9 (status) writes it, mov x9 writes it
    assert not program.may_write_reg(0xA90027E0, 9) and not program.may_write_reg(0xF90007E9, 9)
    assert program.may_write_reg(0xF94007E9, 9) and program.may_write_reg(0xA94027E0, 9) and program.may_write_reg(0xC85F7C49, 9)
    assert program.may_write_reg(0xC8097C40, 9) and program.may_write_reg(0xAA0003E9, 9)
    words2e = dict(words2b)
    words2e[BASE + stub + 8], words2e[BASE + stub + 12] = 0xA90027E0, add_imm(1, 9, other & 0xFFF)   # stp x0, x9, [sp] between
    assert BASE + other in program.mod_code_refs(FakeEnv(words2e, [], plain, {}))
    # an ADR into the middle of mod data (the word before is patched and falls through) is not code; after a RET it is
    table = 0x1100
    words3 = {BASE + stub: adr(BASE + stub, BASE + table + 8, 4), BASE + stub + 4: adr(BASE + stub + 4, BASE + table + 16, 5),
              BASE + table + 4: MOVZ, BASE + table + 8: 0x3F800000, BASE + table + 12: RET, BASE + table + 16: NOP}
    got3 = program.mod_code_refs(FakeEnv(words3, [], plain, {}))
    assert got3 == [BASE + table + 16], [hex(a) for a in got3]
    # a pointer slot the mod wrote counts wherever it points (here: the middle of an unpatched game function); a B from mod bytes
    # into mod bytes is listed (so its jump tables get resolved); a B from mod bytes back into game code is left to discovery
    mid_game = game_fn + 0x40
    hook = 0x2100
    words4 = {BASE + hook: 0x14000000 | (((branch_code + 0x10 - hook) >> 2) & 0x3FFFFFF), BASE + hook + 4: 0x14000000 | (((0x3000 - hook - 4) >> 2) & 0x3FFFFFF),
              BASE + branch_code + 0x10: NOP}
    relocs4 = [(0x20000, RELATIVE, mid_game)]
    got4 = program.mod_code_refs(FakeEnv(words4, relocs4, plain + [(hook, hook + 8)], ends))
    assert got4 == [BASE + mid_game, BASE + branch_code + 0x10], [hex(a) for a in got4]
    # DT_RELA: the loader writes base + addend over the slot, so only an edited addend in the table retargets the pointer
    e5 = FakeEnv({}, [(0x20000, RELATIVE, mid_game)], [(0x30010, 0x30018)], ends)
    e5.img.dt = {7: 0x30000, 8: 24}
    assert program.mod_code_refs(e5) == [BASE + mid_game], 'edited RELA addend'
    e6 = FakeEnv({}, [(0x20000, RELATIVE, mid_game)], [(0x20000, 0x20008)], ends)
    e6.img.dt = {7: 0x30000, 8: 24}
    assert program.mod_code_refs(e6) == [], 'a write over a RELA slot does nothing'
    # LDR x16, =literal; BR x16: the literal holds the address (or the module offset) of mod code
    pool, ldr_at, tgt = 0x1170, 0x2000, 0x1160
    imm = ((pool - ldr_at) >> 2) & 0x7FFFF
    words7 = {BASE + ldr_at: 0x58000000 | (imm << 5) | 16, BASE + ldr_at + 4: 0xD61F0200,
              BASE + pool: (BASE + tgt) & 0xFFFFFFFF, BASE + pool + 4: (BASE + tgt) >> 32, BASE + tgt: NOP}
    got7 = program.mod_code_refs(FakeEnv(words7, [], plain, {}))
    assert got7 == [BASE + tgt], [hex(a) for a in got7]
    words7[BASE + pool], words7[BASE + pool + 4] = tgt, 0        # a module offset
    assert program.mod_code_refs(FakeEnv(words7, [], plain, {})) == [BASE + tgt]
    print('mod_code_refs_test: ok')


if __name__ == '__main__':
    main()
