# SPDX-License-Identifier: GPL-3.0-or-later
"""Discovery lifts a function without the function-level optimisation (program.lift_function scan=True) and still gets everything it
reads: the branch targets, the calls, the counts and touches_cs_unsaved. Made-up code only.
Run: python recomp/tests/scan_no_opt_test.py"""
import collections
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
from nxrecomp import opt, program  # noqa: E402
from nxrecomp.image import Image  # noqa: E402

BASE = 0x7100000000
CALLEE, TAIL = BASE + 0x200, BASE + 0x300
# stp x29, x30, [sp, #-32]! ; str x19, [sp, #16] ; mov x19, x0 ; cmp x0, #0 ; b.eq +8 ; bl CALLEE ; add x0, x19, #1 ; ldr x19, [sp, #16] ;
# ldp x29, x30, [sp], #32 ; b TAIL
SAVES = [0xA9BE7BFD, 0xF9000BF3, 0xAA0003F3, 0xF100001F, 0x54000040, 'bl', 0x91000660, 0xF9400BF3, 0xA8C27BFD, 'b']
# add x19, x19, #1 ; bl CALLEE ; b TAIL: writes x19 without saving it, as a cold part of another function does
NO_SAVE = [0x91000673, 'bl', 'b']


def env_for(code):
    mem = bytearray(0x1000)
    for i, w in enumerate(code):
        pc = BASE + 0x100 + 4 * i
        if w == 'bl':
            w = 0x94000000 | ((CALLEE - pc) >> 2)
        elif w == 'b':
            w = 0x14000000 | ((TAIL - pc) >> 2)
        struct.pack_into('<I', mem, 0x100 + 4 * i, w)
    env = program.Env(Image('main', BASE, bytes(mem), (0, 0x1000)))
    env.opt = ('flags', 'vstore', 'tregs', 'loopbar', 'nvlocal')
    env.ends = {BASE + 0x100: BASE + 0x100 + 4 * len(code)}
    env.starts = sorted(env.ends)
    return env


def lifted(code, **kw):
    env = env_for(code)
    env.wanted = collections.OrderedDict()
    text, n, bad, resume = program.lift_function(env, BASE + 0x100, **kw)
    return text, (n, bad, resume, list(env.wanted), env.last_cs_alien, program._DIRECT_CALL.findall(text))


def main():
    for code, alien in ((SAVES, False), (NO_SAVE, True)):
        full, a = lifted(code)
        scan, b = lifted(code, scan=True)
        assert a == b, (a, b)
        assert b[3] == [CALLEE, TAIL] and b[4] is alien and b[1] == [], b
        assert full != scan                              # the optimisation does change this function

    # the discovery worker never optimises; the worker that writes the files does
    calls = []
    real = opt.optimize
    opt.optimize = lambda *a, **k: (calls.append(1), real(*a, **k))[1]
    try:
        program._worker_env = env_for(SAVES)
        out = program._worker_scan([(BASE + 0x100, None)])
        assert out[2] == [CALLEE, TAIL] and out[3] == {BASE + 0x100: (False, [CALLEE, TAIL])} and not calls, (out, calls)
        program._worker_text([BASE + 0x100])
        assert calls
    finally:
        opt.optimize = real
    print('scan_no_opt_test: ok')


if __name__ == '__main__':
    main()
