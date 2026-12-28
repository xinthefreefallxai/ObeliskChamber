# SPDX-License-Identifier: GPL-3.0-or-later
"""Mods and natively replaced functions (GameConfig.inline_replace): a mod's patch or hook site in such a function, or in one its native
routine does the work of (GameConfig.native_absorbs), keeps the lifted original, so Set up finishes and the mod runs. Made-up code only.
Also: fefw's tables name addresses for every supported build. Run: python recomp/tests/native_mods_test.py"""
import os
import struct
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'recomp'))
from nxrecomp import program  # noqa: E402
from nxrecomp.config import GameConfig, load_game  # noqa: E402
from nxrecomp.image import Image  # noqa: E402

BASE = 0x7100000000
NOP, RET = 0xd503201f, 0xd65f03c0
A, B, C = (BASE + 0x40 * i for i in range(3))      # A: native, does B's work itself; B, C: lifted


def lift(sites='', mods='', plain=()):
    """{function: 'native' or 'lifted'} and the lifted texts, with sites of our own (`sites`) and of mods (`mods`)."""
    cfg = GameConfig()
    cfg.inline_replace = {A: ('native(c, NX_ORIG);', (NOP, NOP))}
    cfg.native_absorbs = {A: (B,)}
    mem = struct.pack('<48I', *([NOP] * 15 + [RET]) * 3)
    env = program.Env(Image('main', BASE, mem, (0, len(mem))), cfg)
    env.ends = {A: B, B: C, C: C + 0x40}
    env.starts = sorted(env.ends)
    env.plain = list(plain)
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, 'main.sites')
        with open(path, 'w', encoding='utf-8') as f:
            f.write('%s\n%s (exefs/*.sites)\n%s\n' % (sites, program.MOD_SITES_MARK, mods))
        program.load_sites(path, env)
    texts = {a: program.lift_function(env, a)[0] for a in (A, B, C)}
    return 'native' if 'native(c' in texts[A] else 'lifted', texts, env.replace_mismatch


def main():
    how, texts, kept = lift()
    assert how == 'native' and not kept
    for kind, at in (('entryhook', A), ('midhook', A), ('inline', A), ('inline', A + 8), ('midhook', A + 8), ('inline', A + 0x3c),
                     ('entryhook', B), ('inline', B + 0x10)):
        how, texts, kept = lift(mods='%s 0x%x' % (kind, at))
        assert how == 'lifted' and kept == [A], (kind, hex(at))
        call = {'entryhook': 'nx_hook_entry', 'midhook': 'nx_site_midhook', 'inline': 'nx_site_inline'}[kind]
        assert (kind, at) == ('midhook', A) or '%s(c, 0x%xULL)' % (call, at) in texts[A if at < B else B], (kind, hex(at))
    assert lift(mods='entryhook 0x%x' % C)[0] == 'native'                 # another function
    assert lift(sites='inline 0x%x' % (A + 8))[0] == 'native'             # our own sites know about the native routine
    for at, how in ((A, 'lifted'), (B + 4, 'lifted'), (C, 'native')):     # patches
        assert lift(plain=[(at, at + 4)])[0] == how, hex(at)

    # fefw: every function a native routine does the work of has an address in every build
    from importlib import util
    spec = util.spec_from_file_location('fefw_config', os.path.join(ROOT, 'recomp', 'games', 'fefw', 'config.py'))
    fefw = util.module_from_spec(spec)
    spec.loader.exec_module(fefw)
    for bid in fefw.BUILDS:
        with tempfile.TemporaryDirectory() as d:
            head = bytearray(0x60)
            head[:4] = b'NSO0'
            head[0x40:0x54] = bytes.fromhex(bid)
            with open(os.path.join(d, 'main'), 'wb') as f:
                f.write(head)
            cfg = load_game('fefw', {'path': os.path.join(d, 'main')})
        assert len(cfg.native_absorbs) == 2 and set(cfg.native_absorbs) <= set(cfg.inline_replace), bid
        moves = fefw.BUILD_ADDRESSES.get(bid, {})
        want = {moves.get(a, a): tuple(moves.get(f, f) for f in fs) for a, fs in fefw.Config.native_absorbs.items()}
        assert cfg.native_absorbs == want, bid
    print('native_mods_test: ok')


if __name__ == '__main__':
    main()
