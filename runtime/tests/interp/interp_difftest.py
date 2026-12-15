# SPDX-License-Identifier: GPL-3.0-or-later
"""Differential test of the guest interpreter (runtime/src/core/interp) against Unicorn, on the lifter's difftest corpus.

Every A64 shape of recomp/oracle/difftest/corpus.json (the Cortex-A57 ISA + LSE atomics) is run from the same pseudo-random
states (recomp/oracle/difftest/common.py initial_state, and the special floating-point operands for FP shapes) once by Unicorn and
once by the interpreter, one instruction at a time; registers, NZCV, TPIDR / TPIDRRO / FPCR, the outcome of a conditional branch
and a memory window must match. Exclusive load / store sequences run as in the lifter's difftest. Linux or WSL: the test region is
mapped at its guest address in this process (guest pointers are host pointers, as in the game).

    runtime/tests/interp/build.sh                 build build/interp_difftest/libnxi.so
    python3 runtime/tests/interp/interp_difftest.py [--filter REGEX] [--states N] [--no-special] [--show N] [--json FILE]

Result per shape: pass, FAIL (first difference shown), unsupported (the interpreter does not decode the word), or skipped
(control transfers that leave the instruction: run by the run-loop test; words Unicorn faults on are expected to be refused).
Needs: pip install unicorn==2.1.4 capstone==5.0.9 (recomp/requirements.txt).
"""
import argparse
import collections
import ctypes
import json
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'recomp', 'oracle', 'difftest'))
sys.path.insert(0, os.path.join(ROOT, 'recomp'))
from common import (REGION, REGION_SIZE, CODE, WIN_LO, WIN_HI, SPECIAL, initial_state, fp_special_v, make_uc, md,  # noqa: E402
                    pattern, is_mem)
from difftest import fp_mode, reg_index, exclusive_sequences, smaxmin_fields, spec_smaxmin, SPECIAL_STEP  # noqa: E402

M64 = (1 << 64) - 1
CONTROL = ('b', 'bl', 'br', 'blr', 'ret')   # leave the instruction: the run loop handles them (test_run_loop)
COND = ('b.', 'cbz', 'cbnz', 'tbz', 'tbnz')


class V128(ctypes.Union):
    _fields_ = [('b', ctypes.c_uint8 * 16)]


class Ctx(ctypes.Structure):
    _fields_ = [('x', ctypes.c_uint64 * 32), ('v', V128 * 32), ('N', ctypes.c_uint32), ('Z', ctypes.c_uint32),
                ('C', ctypes.c_uint32), ('V', ctypes.c_uint32), ('fpcr', ctypes.c_uint64), ('fpsr', ctypes.c_uint64),
                ('tpidr', ctypes.c_uint64), ('tpidrro', ctypes.c_uint64), ('ex_addr', ctypes.c_uint64), ('ex_val', ctypes.c_uint64),
                ('ex_val_hi', ctypes.c_uint64), ('ex_fail', ctypes.c_uint64), ('fn', ctypes.c_uint64), ('in_import', ctypes.c_void_p),
                ('import_from', ctypes.c_uint64), ('_pad', ctypes.c_uint64)]   # Ctx is 16-byte aligned (V128)


def load_lib(path):
    lib = ctypes.CDLL(path)
    lib.nxi_ctx_size.restype = ctypes.c_size_t
    lib.nxi_ctx_off_n.restype = ctypes.c_size_t
    lib.nxi_ctx_off_fpcr.restype = ctypes.c_size_t
    assert lib.nxi_ctx_size() == ctypes.sizeof(Ctx), (lib.nxi_ctx_size(), ctypes.sizeof(Ctx))
    assert lib.nxi_ctx_off_n() == Ctx.N.offset and lib.nxi_ctx_off_fpcr() == Ctx.fpcr.offset
    lib.nxi_step.restype = ctypes.c_int
    lib.nxi_step.argtypes = [ctypes.POINTER(Ctx), ctypes.c_uint32, ctypes.c_uint64, ctypes.POINTER(ctypes.c_int),
                             ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_uint32)]
    return lib


def map_region():
    """The test region at its guest address in this process (MAP_FIXED_NOREPLACE)."""
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mmap.restype = ctypes.c_void_p
    libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
    p = libc.mmap(REGION, REGION_SIZE, 3, 0x22 | 0x100000, -1, 0)    # RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE
    if p != REGION:
        raise SystemExit('cannot map the test region at 0x%x (errno %d)' % (REGION, ctypes.get_errno()))
    ctypes.memmove(REGION, pattern(), REGION_SIZE)


class Ref:
    def __init__(self):
        self.models = {'a57': make_uc('a57'), 'max': make_uc('max')}

    def run(self, model, words, x, v, flags, tp0, tp1, window):
        from unicorn import UcError
        uc, A, xr, vr = self.models[model]
        for r, val in zip(xr, x[:31]):
            uc.reg_write(r, val)
        uc.reg_write(A.UC_ARM64_REG_SP, x[31])
        for r, val in zip(vr, v):
            uc.reg_write(r, int.from_bytes(val, 'little'))
        uc.reg_write(A.UC_ARM64_REG_NZCV, flags << 28)
        uc.reg_write(A.UC_ARM64_REG_TPIDR_EL0, tp0)
        uc.reg_write(A.UC_ARM64_REG_TPIDRRO_EL0, tp1)
        uc.reg_write(A.UC_ARM64_REG_FPCR, 0)
        uc.reg_write(A.UC_ARM64_REG_FPSR, 0)
        uc.mem_write(WIN_LO, window)
        uc.mem_write(CODE, b''.join(struct.pack('<I', w) for w in words))
        uc.reg_write(A.UC_ARM64_REG_PC, CODE)
        try:
            uc.emu_start(CODE, CODE + 4 * len(words), count=len(words))
        except UcError as e:
            return None, str(e)
        fields = smaxmin_fields(words[0]) if len(words) == 1 else None
        if fields:     # Unicorn 2.1.4 runs sub-64-bit LDSMAX / LDSMIN unsigned (recomp/docs/GAPS.md): the architectural result
            spec_smaxmin(uc, A, xr, window, x, fields)
        st = {'x': [uc.reg_read(r) for r in xr] + [uc.reg_read(A.UC_ARM64_REG_SP)],
              'v': [uc.reg_read(r).to_bytes(16, 'little') for r in vr],
              'nzcv': (uc.reg_read(A.UC_ARM64_REG_NZCV) >> 28) & 0xf,
              'tpidr': uc.reg_read(A.UC_ARM64_REG_TPIDR_EL0), 'tpidrro': uc.reg_read(A.UC_ARM64_REG_TPIDRRO_EL0),
              'fpcr': uc.reg_read(A.UC_ARM64_REG_FPCR), 'pc': uc.reg_read(A.UC_ARM64_REG_PC),
              'mem': bytes(uc.mem_read(WIN_LO, WIN_HI - WIN_LO))}
        return st, None


def run_interp(lib, words, x, v, flags, tp0, tp1, window):
    c = Ctx()
    for i in range(32):
        c.x[i] = x[i]
    for i in range(32):
        ctypes.memmove(ctypes.addressof(c.v[i]), v[i], 16)
    c.N, c.Z, c.C, c.V = (flags >> 3) & 1, (flags >> 2) & 1, (flags >> 1) & 1, flags & 1
    c.tpidr, c.tpidrro, c.fpcr, c.fpsr, c.ex_addr = tp0, tp1, 0, 0, M64
    ctypes.memmove(WIN_LO, window, len(window))
    flow, target, trapped, svc = ctypes.c_int(), ctypes.c_uint64(), ctypes.c_int(), ctypes.c_uint32()
    pc = CODE
    for w in words:
        ctypes.memmove(pc, struct.pack('<I', w), 4)
        if not lib.nxi_step(ctypes.byref(c), w, pc, ctypes.byref(flow), ctypes.byref(target), ctypes.byref(trapped), ctypes.byref(svc)):
            return None, 'unsupported %08x' % w
        if trapped.value:
            return None, 'trapped %08x' % w
        if flow.value == 1:
            pc = target.value
            break
        pc += 4
    st = {'x': list(c.x), 'v': [bytes(c.v[i].b) for i in range(32)],
          'nzcv': (c.N << 3) | (c.Z << 2) | (c.C << 1) | c.V, 'tpidr': c.tpidr, 'tpidrro': c.tpidrro, 'fpcr': c.fpcr, 'pc': pc,
          'mem': ctypes.string_at(WIN_LO, WIN_HI - WIN_LO)}
    return st, None


def diff(a, b):
    for i in range(32):
        if a['x'][i] != b['x'][i]:
            return '%s: unicorn 0x%x, interp 0x%x' % ('sp' if i == 31 else 'x%d' % i, a['x'][i], b['x'][i])
    for i in range(32):
        if a['v'][i] != b['v'][i]:
            return 'v%d: unicorn %s, interp %s' % (i, a['v'][i][::-1].hex(), b['v'][i][::-1].hex())
    for k in ('nzcv', 'tpidr', 'tpidrro', 'fpcr', 'pc'):
        if a[k] != b[k]:
            return '%s: unicorn 0x%x, interp 0x%x' % (k, a[k], b[k])
    if a['mem'] != b['mem']:
        i = next(i for i in range(len(a['mem'])) if a['mem'][i] != b['mem'][i])
        return 'memory at 0x%x: unicorn %s, interp %s' % (WIN_LO + i, a['mem'][i:i + 8].hex(), b['mem'][i:i + 8].hex())
    return None


def tests_for(key, info, w, states, special):
    """[(label, kwargs for initial_state or special)] for one corpus word."""
    mnem = key.split()[0]
    mem = int(is_mem(w))
    rm = reg_index(w)
    if 0 <= rm < 31 and rm == ((w >> 5) & 31):
        return []
    out = [('state %d' % s, dict(mem=mem, rm=rm, style=s)) for s in range(states)]
    if (w >> 25) & 0xf in (5, 8, 9, 13) and not mnem.startswith('f'):
        out += [('collide %d' % k, dict(mem=mem, rm=rm, style=2, seed_off=1000 + k)) for k in range(4)]
    if special and mnem.startswith('f'):
        mode = fp_mode(w)
        if mode in SPECIAL:
            unary = bool(re.match(r'^(fabs|fneg|fsqrt|fcvt|frint|frecpe|frsqrte|fmov|fcmp[a-z]*0|fcm\w+ .*#)', key)) or key.count(',') < 2
            n = len(SPECIAL[mode])
            for k in range(0, n if unary else n * n, 1 if unary else SPECIAL_STEP * 4):
                out.append(('special %d' % k, dict(mem=0, rm=-1, style=0, fpmode=mode, k=k, frm=-1 if unary else (w >> 16) & 31)))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--lib', default=os.path.join(ROOT, 'build', 'interp_difftest', 'libnxi.so'))
    ap.add_argument('--corpus', default=os.path.join(ROOT, 'recomp', 'oracle', 'difftest', 'corpus.json'))
    ap.add_argument('--filter', help='only shapes whose key matches this regex')
    ap.add_argument('--states', type=int, default=2)
    ap.add_argument('--no-special', action='store_true')
    ap.add_argument('--show', type=int, default=40, help='failures to print')
    ap.add_argument('--json', help='write per-shape results here')
    a = ap.parse_args()
    lib = load_lib(a.lib)
    map_region()
    ref = Ref()
    window = pattern()[WIN_LO - REGION:WIN_HI - REGION]
    corpus = json.load(open(a.corpus))
    cs = md()
    res = {}
    counts = collections.Counter()
    shown = 0
    idx = 0
    for key, info in sorted(corpus['shapes'].items()):
        if a.filter and not re.search(a.filter, key):
            continue
        mnem = key.split()[0]
        if mnem in CONTROL:
            res[key] = ('skipped', 'control transfer')
            counts['skipped'] += 1
            continue
        model = 'max' if info['class'] == 'lse' else 'a57'
        verdict, detail = 'pass', ''
        for w in info['words']:
            insn = next(cs.disasm(struct.pack('<I', w), CODE), None)
            text = '%s %s' % (insn.mnemonic, insn.op_str) if insn else '?'
            if re.match(r'^(ldx|ldax|stx|stlx)', mnem):
                continue                                    # exclusives: the sequence tests below
            for label, kw in tests_for(key, info, w, a.states, not a.no_special):
                idx += 1
                x, v, flags, tp0, tp1 = initial_state(idx, kw['mem'], (w >> 5) & 31, kw['rm'], kw['style'], w & 31)
                if 'fpmode' in kw:
                    v = fp_special_v({'fpmode': kw['fpmode'], 'k': kw['k'], 'frm': kw['frm'], 'rn': (w >> 5) & 31})
                want, uerr = ref.run(model, [w], x, v, flags, tp0, tp1, window)
                got, ierr = run_interp(lib, [w], x, v, flags, tp0, tp1, window)
                if want is None:
                    if got is not None:
                        verdict, detail = 'FAIL', '%08x %s: Unicorn faults (%s), interpreter ran it' % (w, text, uerr)
                    elif verdict == 'pass':
                        verdict, detail = 'refused', '%08x %s: %s' % (w, text, uerr)
                    continue
                if got is None:
                    if ierr.startswith('unsupported'):
                        if verdict in ('pass', 'refused'):
                            verdict, detail = 'unsupported', '%08x %s' % (w, text)
                    else:
                        verdict, detail = 'FAIL', '%08x %s: %s' % (w, text, ierr)
                    break
                d = diff(want, got)
                if d:
                    verdict, detail = 'FAIL', '%08x %s (%s): %s' % (w, text, label, d)
                    break
            if verdict == 'FAIL':
                break
        res[key] = (verdict, detail)
        counts[verdict] += 1
        if verdict == 'FAIL' and shown < a.show:
            print('FAIL %-40s %s' % (key, detail))
            shown += 1
    if not a.filter or re.search(a.filter, 'exclusive'):
        for name, words in exclusive_sequences():
            idx += 1
            x, v, flags, tp0, tp1 = initial_state(idx, 1, 1, -1, 0)
            want, uerr = ref.run('a57', words, x, v, flags, tp0, tp1, window)
            got, ierr = run_interp(lib, words, x, v, flags, tp0, tp1, window)
            d = ierr if got is None else diff(want, got) if want else 'unicorn: %s' % uerr
            verdict = 'unsupported' if got is None and ierr.startswith('unsupported') else 'FAIL' if d else 'pass'
            res['exclusive ' + name] = (verdict, d or '')
            counts[verdict] += 1
            if verdict == 'FAIL' and shown < a.show:
                print('FAIL %-40s %s' % ('exclusive ' + name, d))
                shown += 1
    unsup = collections.Counter(k.split()[0] for k, (r, _) in res.items() if r == 'unsupported')
    print('shapes: %s' % ', '.join('%s %d' % kv for kv in sorted(counts.items())))
    if unsup:
        print('unsupported mnemonics (%d): %s' % (len(unsup), ' '.join(sorted(unsup))))
    if a.json:
        with open(a.json, 'w') as f:
            json.dump(res, f, indent=0, sort_keys=True)
    return 1 if counts['FAIL'] else 0


if __name__ == '__main__':
    sys.exit(main())
