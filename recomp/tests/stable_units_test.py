# SPDX-License-Identifier: GPL-3.0-or-later
"""The functions the mods' hook sites make leave funcs.h and the split into units as they are (program.split_units,
local_decls, load_sites' mod section), so Set up recompiles only the units a mod's sites change. Made-up addresses only.
Run: python recomp/tests/stable_units_test.py"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
from nxrecomp import program  # noqa: E402

BASE = 0x7100000000


class Env:
    pass


def scan_check():
    import struct
    from nxrecomp.image import Image
    nop, ret = 0xd503201f, 0xd65f03c0
    mem = bytearray(0x1000)
    for off in range(0x100, 0x118, 4):
        struct.pack_into('<I', mem, off, nop)
    struct.pack_into('<I', mem, 0x118, 0x14000000 | (((0x104 - 0x118) >> 2) & 0x3FFFFFF))    # b +0x104
    struct.pack_into('<I', mem, 0x11c, ret)
    env = program.Env(Image('main', BASE, bytes(mem), (0, 0x1000)))
    c, h = BASE + 0x100, BASE + 0x110
    env.sites['midhook'].add(h)
    env.ends = {c: BASE + 0x120, h: BASE + 0x120}
    env.starts = sorted(env.ends)
    env.site_boxes = [(c, BASE + 0x120)]
    program._worker_env = env
    _, _, wanted, _, by, _ = program._worker_scan([(h, None), (c, None)])
    assert wanted == [BASE + 0x104] and by == [(BASE + 0x104, h)], (wanted, by)
    env.site_boxes = []
    assert program._worker_scan([(h, None)])[4] == []


def main():
    funcs = [BASE + i * 0x40 for i in range(100)]
    sizes = {a: 16 + (i * 7) % 23 for i, a in enumerate(funcs)}
    plain = program.split_units(funcs, sizes, 8)
    assert sorted(plain) == list(range(8)) and sum(len(v) for v in plain.values()) == 100
    # the original split before this change (sum over every function), for a build without mod sites
    target = sum(sizes.values()) / 8.0
    old, k, acc = {}, 0, 0
    for a in funcs:
        if acc >= target and k < 7:
            k, acc = k + 1, 0
        old.setdefault(k, []).append(a)
        acc += sizes[a]
    assert dict(plain) == old

    # a mod's midhook in the middle of function 41: a new function there, as long as the rest of 41
    hook = funcs[41] + 0x20
    with_hook = sorted(funcs + [hook])
    sizes2 = dict(sizes); sizes2[hook] = 8
    split = program.split_units(with_hook, sizes2, 8, {hook})
    unit_of = {a: k for k, v in split.items() for a in v}
    assert {a: k for k, v in plain.items() for a in v} == {a: unit_of[a] for a in funcs}       # every other function stays put
    assert unit_of[hook] == unit_of[funcs[41]]                                                  # beside its containing function
    # counted like any function, it would have moved later functions to other units
    big = dict(sizes2); big[hook] = 400
    moved = program.split_units(with_hook, big, 8)
    assert any(k != unit_of[a] for k, v in moved.items() for a in v)

    # the entries discovery finds inside the function a mod's midhook sits in (the hook's function branching back before the
    # hook) are candidates; entries elsewhere, and a hook at a function's entry, are not
    ends = {a: a + 0x40 for a in funcs}
    assert program.mod_site_containers(ends, [hook]) == [(funcs[41], funcs[41] + 0x40)]
    assert program.mod_site_containers(ends, [funcs[7]]) == []
    assert program.mod_site_containers(ends, [funcs[-1] + 0x80]) == []
    cont = program.mod_site_containers(ends, [hook, funcs[60] + 0x10])
    inside = {funcs[41] + 0x8, funcs[41] + 0x10, funcs[60] + 0x30}
    outside = {funcs[40] + 0x8, funcs[42] + 0x4, funcs[61]}
    assert program.site_pieces(inside | outside, cont) == inside
    assert program.site_pieces(inside, []) == set()
    pieces = sorted(funcs + [hook] + sorted(inside))
    sizes3 = dict(sizes); sizes3.update({a: 4 for a in inside | {hook}})
    split3 = program.split_units(pieces, sizes3, 8, inside | {hook})
    unit3 = {a: k for k, v in split3.items() for a in v}
    assert {a: k for k, v in plain.items() for a in v} == {a: unit3[a] for a in funcs}
    assert all(unit3[a] == unit3[funcs[41] if a < funcs[42] else funcs[60]] for a in inside)

    # only what nothing outside the set branches to counts as made by the sites (else it is a function without the mod too)
    p1, p2, p3 = funcs[41] + 0x8, funcs[41] + 0x10, funcs[41] + 0x18
    assert program.made_by_sites({hook}, {p1, p2}, {p1: {hook}, p2: {p1}}) == {hook, p1, p2}
    assert program.made_by_sites({hook}, {p1, p2, p3}, {p1: {hook}, p2: {p1, funcs[3]}, p3: {p2}}) == {hook, p1}
    assert program.made_by_sites({hook}, {p1}, {hook: {funcs[9]}, p1: {hook}}) == set()     # discovery finds the hook's address anyway
    assert program.made_by_sites({hook}, set(), {}) == {hook}
    # q (found without the mod too, before the hook) is cut short at a piece; its branch past the piece, and its fall-through
    # into it, would stay inside q without the mod, so they don't count; a branch back before q does
    q = funcs[41] + 0x4
    ents = sorted(funcs + [q, p1, p2, hook])
    assert program.made_by_sites({hook}, {p1, p2}, {p1: {q}, p2: {q}, hook: {q}}, ents) == {hook, p1, p2}
    assert program.made_by_sites({hook}, {p1}, {p1: {hook}, hook: {funcs[42]}}, ents) == set()

    # the discovery scan reports who branches to an address inside such a function: a hook at +0x10 whose code branches back to
    # +0x4 (made-up code: nops, b, ret); the containing function itself branches nowhere outside
    scan_check()

    env = Env()
    env.site_made = {hook}
    text = 'void f_%x(Ctx *c) { if (nx_site_midhook(c, 0x%xULL)) return; f_%x(c); }' % (funcs[41], hook, hook)
    decls = program.local_decls(env, text)
    assert decls.count('void f_%x(' % hook) == 1 and 'f_%x(' % funcs[41] not in decls
    assert program.local_decls(env, 'f_%x(c);' % funcs[3]) == ''
    env.site_made = set()
    assert program.local_decls(env, text) == ''

    # load_sites: the sites after Set up's marker line are the mods'
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, 'main.sites')
        with open(path, 'w', encoding='utf-8') as f:
            f.write('# ours\nmidhook 0x%x\ninline 0x%x\n\n%s (exefs/*.sites)\nmidhook 0x%x   # mod.sites:3\n'
                    % (funcs[5] + 8, funcs[6], program.MOD_SITES_MARK, hook))
        env = Env()
        env.patches = {}
        program.load_sites(path, env)
        assert env.sites['midhook'] == {funcs[5] + 8, hook} and env.mod_sites == {('midhook', hook)}
    print('stable_units_test: ok')


if __name__ == '__main__':
    main()
