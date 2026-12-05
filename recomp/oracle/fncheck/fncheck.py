# SPDX-License-Identifier: GPL-3.0-or-later
"""fncheck: whole-function differential tests of the lifter. A recorded call of a guest function (its entry registers and
the memory it may touch) is run twice, as lifted code (runner.cpp) and under Unicorn (uc_replay.py), and the end states
are compared: registers, flags and every writable page.

    python fncheck.py check --base B.fnc --cases DIR --runner EXE [--work DIR] [--filter HEX,...] [--jobs N]
        run every case in DIR (*.fnc) against B with the lifted runner EXE (a runner linked with the module that holds the
        functions); report per function: done-and-equal, differ, incomplete, leaves, and the first differences
    python fncheck.py seeds --base B.fnc --cases DIR --out seeds.txt [--jobs N]
        for the incomplete cases (Unicorn only): the module words (globals) that point at or just before the missing page,
        written as `<function> <address>` lines for the next recording's [diag] fn_record_seeds
    python fncheck.py show <unicorn_result.fnc> <lifted_result.fnc>
        every register and byte that differs between two results
    python fncheck.py selftest [--build DIR] [--progs 01_int,03_fp] [--calls N]
        no game data: builds oracle/e2e test programs, records calls of their functions under Unicorn the way the runtime's
        recorder does ([diag] fn_record), lifts and builds a runner for each, and checks every case. Exit code 0 = no difference.

A case is judged only when both sides finish (`done`). Statuses that are not a verdict on the lifter: `incomplete` (the
recording lacks a page the call touched), `leaves` on both sides (the call reached code outside the recorded module).
A status that differs between the sides (one finishes, the other traps or leaves) is a difference. Registers the ABI leaves
undefined after a return are skipped when the lifter is told to rely on that (NXRECOMP_OPT: tregs = x8..x17, flags = NZCV),
the same rule as oracle/e2e. FPSR is not compared (not modelled, docs/GAPS.md).
"""
import argparse
import collections
import concurrent.futures
import glob
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))       # recomp/
sys.path.insert(0, HERE)
sys.path.insert(0, ROOT)
import fncase                   # noqa: E402
import uc_replay                # noqa: E402
from fncase import PAGE, W, X   # noqa: E402

ST_NAMES = {0: 'done', 1: 'incomplete', 2: 'leaves', 3: 'trap'}
_OPT = set((os.environ.get('NXRECOMP_OPT') or 'flags,vstore,tregs,loopbar').split(','))


def dead_regs(opt=None):
    opt = _OPT if opt is None else opt
    return (set(range(8, 18)) if 'tregs' in opt else set()), ('flags' in opt)


# ---- the lifted side ----------------------------------------------------------------------------------------------------

def pack_input(base, case, path):
    """The runner's input (runner.cpp): registers, then the regions of the case laid over the base."""
    (_, bm), (ch, cm) = base, case
    runs = bm.overlay(cm).runs()
    r = ch['regs']
    out = [struct.pack('<Q', ch['fn'])]
    x = list(r['x'])
    x[30] = uc_replay.SENTINEL      # the return address both sides see (Unicorn stops there; lifted code just returns)
    out += [struct.pack('<Q', v & ((1 << 64) - 1)) for v in x]
    out.append(struct.pack('<Q', r['sp']))
    for s in r['v']:
        v = int(s, 16)
        out.append(struct.pack('<QQ', v & ((1 << 64) - 1), v >> 64))
    out.append(struct.pack('<QQQQQ', r['nzcv'], r['fpcr'], r['fpsr'], r['tpidr'], r['tpidrro']))
    out.append(struct.pack('<Q', len(runs)))
    for a, b, f in runs:
        out.append(struct.pack('<QQQ', a, len(b), f))
    out += [b for _, b, _ in runs]
    with open(path, 'wb') as f:
        f.write(b''.join(out))
    return runs


def read_output(path, runs):
    data = open(path, 'rb').read()
    st, = struct.unpack_from('<Q', data, 0)
    detail = data[8:264].split(b'\0')[0].decode(errors='replace')
    p = 264
    q = lambda: struct.unpack_from('<Q', data, p)[0]   # noqa: E731
    fn = q(); p += 8
    x = list(struct.unpack_from('<31Q', data, p)); p += 31 * 8
    sp = q(); p += 8
    v = []
    for _ in range(32):
        lo, hi = struct.unpack_from('<QQ', data, p); p += 16
        v.append('%032x' % ((hi << 64) | lo))
    nzcv, fpcr, fpsr, tpidr, tpidrro = struct.unpack_from('<5Q', data, p); p += 40
    mem = fncase.Mem()
    for a, b, f in runs:
        if f & W:
            mem.add(a, data[p:p + len(b)], W)
            p += len(b)
    hdr = {'kind': 'result', 'side': 'lifted', 'fn': fn, 'status': ST_NAMES.get(st, str(st)), 'detail': detail,
           'regs': {'x': x, 'sp': sp, 'v': v, 'nzcv': nzcv, 'fpcr': fpcr, 'fpsr': fpsr, 'tpidr': tpidr, 'tpidrro': tpidrro}}
    return hdr, mem


def run_lifted(runner, base, case, work, timeout=20):
    os.makedirs(work, exist_ok=True)
    fd, inp = tempfile.mkstemp(suffix='.in', dir=work)
    os.close(fd)
    out = inp[:-3] + '.out'
    try:
        runs = pack_input(base, case, inp)
        try:
            env = dict(os.environ)
            if base[0].get('_follow'):          # --modules: the runner follows imports, in the recording's load order like link_imports
                env['FNC_MODULE_ORDER'] = ','.join(m[0] for m in base[0]['modules'])
            else:
                env.pop('FNC_MODULE_ORDER', None)
            r = subprocess.run([runner, inp, out, str(timeout)], capture_output=True, text=True, timeout=timeout + 10, env=env)
            code, err = r.returncode, (r.stderr or '').strip()
        except subprocess.TimeoutExpired:
            code, err = 21, 'timeout'
        if code == 0 and os.path.exists(out):
            return read_output(out, runs)
        status = 'timeout' if code == 21 else ('unmappable' if code == 5 else 'crash')
        return {'kind': 'result', 'side': 'lifted', 'fn': case[0]['fn'], 'status': status,
                'detail': 'exit %d %s' % (code, err[-200:]), 'regs': None}, fncase.Mem()
    finally:
        for p in (inp, out):
            if os.path.exists(p):
                os.remove(p)


# ---- imports: calls into the other modules (sdk, subsdk*, rtld) ----------------------------------------------------------

DT_NULL, DT_HASH, DT_STRTAB, DT_SYMTAB, DT_JMPREL, DT_PLTRELSZ = 0, 4, 5, 6, 23, 2
R_AARCH64_JUMP_SLOT = 1026


def _rd(mem, addr, n):
    out = b''
    while n:
        page = mem.pages.get(addr & ~(PAGE - 1))
        if page is None:
            raise KeyError(addr)
        o = addr & (PAGE - 1)
        k = min(n, PAGE - o)
        out += page[o:o + k]
        addr, n = addr + k, n - k
    return out


def _wr64(mem, addr, value):
    a = addr & ~(PAGE - 1)
    page = bytearray(mem.pages[a])
    struct.pack_into('<Q', page, addr - a, value)
    mem.pages[a] = bytes(page)


def _dynamic(mem, base):
    """The dynamic section of the module image at `base` (Horizon layout: u32 at +4 = offset of MOD0, MOD0 +4 = offset of
    _DYNAMIC from MOD0). Returns {tag: value}, the values made absolute where they are addresses."""
    mod0 = base + struct.unpack('<I', _rd(mem, base + 4, 4))[0]
    if _rd(mem, mod0, 4) != b'MOD0':
        raise ValueError('no MOD0 at %#x' % mod0)
    p = mod0 + struct.unpack('<i', _rd(mem, mod0 + 4, 4))[0]
    dyn = {}
    while True:
        tag, val = struct.unpack('<qQ', _rd(mem, p, 16))
        if tag == DT_NULL:
            return dyn
        dyn.setdefault(tag, val)
        p += 16


def _symbols(mem, base):
    """(dynamic, [(name, value or None)]) of the module at `base`; value None: not a definition the runner's DynSym.defined
    would call (undefined, TLS, absolute)."""
    d = _dynamic(mem, base)
    symtab, strtab = base + d[DT_SYMTAB], base + d[DT_STRTAB]
    n = struct.unpack('<I', _rd(mem, base + d[DT_HASH] + 4, 4))[0] if DT_HASH in d else (strtab - symtab) // 24
    tab = []
    for i in range(n):
        st_name, info, _, shndx, value, _ = struct.unpack('<IBBHQQ', _rd(mem, symtab + 24 * i, 24))
        end = strtab + st_name
        sname = b''
        while True:
            chunk = _rd(mem, end, min(64, PAGE - (end & (PAGE - 1))))
            z = chunk.find(b'\0')
            if z >= 0:
                sname += chunk[:z]
                break
            sname += chunk
            end += len(chunk)
        ok = shndx != 0 and shndx != 0xfff1 and (info & 0xf) != 6 and sname     # defined; not SHN_ABS, not STT_TLS
        tab.append((sname, base + value if ok else None))
    return d, tab


def link_imports(mem, modules):
    """The PLT bindings of every module ([(slot address, target)]), as runner.cpp's host_import resolves them: the calling
    module's own definition first (the lifter calls those directly), else the first module in load order that defines the
    symbol. `modules`: the base header's [[name, base, size]]. Returns (bindings, slots left unbound)."""
    syms = {}
    for name, base, size in modules:
        try:
            syms[base] = _symbols(mem, base)
        except (KeyError, ValueError, struct.error):
            continue                            # not readable in this recording: its slots stay as recorded
    exports = {}
    for name, base, size in modules:
        for sname, value in syms.get(base, (None, []))[1]:
            if value is not None and sname not in exports:
                exports[sname] = value
    binds, left = [], 0
    for name, base, size in modules:
        if base not in syms or DT_JMPREL not in syms[base][0]:
            continue
        d, tab = syms[base]
        own = {n: v for n, v in tab if v is not None}
        rel = base + d[DT_JMPREL]
        try:
            for i in range(d.get(DT_PLTRELSZ, 0) // 24):
                off, info, _ = struct.unpack('<QQq', _rd(mem, rel + 24 * i, 24))
                k = info >> 32
                if (info & 0xffffffff) != R_AARCH64_JUMP_SLOT or k >= len(tab):
                    left += 1
                    continue
                target = own.get(tab[k][0]) or exports.get(tab[k][0])
                if target is None:
                    left += 1
                    continue
                binds.append((base + off, target))
        except (KeyError, struct.error):
            continue
    return binds, left


def apply_bindings(mem, binds):
    """Writes the bindings into the slots `mem` holds (a base, or a case whose pages replace the base's)."""
    for slot, target in binds:
        if slot & ~(PAGE - 1) in mem.pages:
            _wr64(mem, slot, target)


def load_base(path, modules_path=''):
    """base.fnc, with modules.fnc's code laid in and the imports bound when modules_path is given. The header then carries
    '_binds' (applied to each case too, check_case) and '_follow' (the runner follows imports)."""
    hdr, mem = fncase.read(path)
    if modules_path:
        mh, mm = fncase.read(modules_path)
        if mh.get('rec') != hdr.get('rec'):
            raise SystemExit('%s is from another recording than %s' % (modules_path, path))
        mem = mem.overlay(mm)
        binds, left = link_imports(mem, hdr.get('modules', []))
        apply_bindings(mem, binds)
        hdr['_binds'], hdr['_follow'] = binds, True
        print('imports: %d PLT slots bound, %d left unbound' % (len(binds), left))
    return hdr, mem


# ---- comparison ---------------------------------------------------------------------------------------------------------

def compare(ur, lr, opt=None, limit=8):
    """ur, lr: (header, Mem) results of Unicorn and the lifted side. Returns a list of differences (empty = equal)."""
    (uh, um), (lh, lm) = ur, lr
    if uh['status'] != lh['status']:
        return ['status: unicorn %s (%s), lifted %s (%s)' % (uh['status'], uh['detail'], lh['status'], lh['detail'])]
    if uh['status'] != 'done':
        return []
    dx, dflags = dead_regs(opt)
    a, b = uh['regs'], lh['regs']
    d = []
    for i in range(31):
        if i not in dx and a['x'][i] != b['x'][i]:
            d.append('x%d: unicorn %#x, lifted %#x' % (i, a['x'][i], b['x'][i]))
    if a['sp'] != b['sp']:
        d.append('sp: unicorn %#x, lifted %#x' % (a['sp'], b['sp']))
    for i in range(32):
        if int(a['v'][i], 16) != int(b['v'][i], 16):
            d.append('v%d: unicorn %s, lifted %s' % (i, a['v'][i], b['v'][i]))
    if not dflags and a['nzcv'] != b['nzcv']:
        d.append('nzcv: unicorn %x, lifted %x' % (a['nzcv'], b['nzcv']))
    for k in ('fpcr', 'tpidr', 'tpidrro'):
        if a[k] != b[k]:
            d.append('%s: unicorn %#x, lifted %#x' % (k, a[k], b[k]))
    for addr in sorted(um.pages):
        pu, pl = um.pages[addr], lm.pages.get(addr)
        if pl is None:
            d.append('page %#x: missing on the lifted side' % addr)
        elif pu != pl:
            idx = [i for i in range(PAGE) if pu[i] != pl[i]]
            d.append('page %#x: %d bytes differ, first at %#x (unicorn %02x, lifted %02x)'
                     % (addr, len(idx), addr + idx[0], pu[idx[0]], pl[idx[0]]))
    return d[:limit] + (['... %d more' % (len(d) - limit)] if len(d) > limit else [])


CALLER_SAVED = ['x%d:' % i for i in range(1, 19)] + ['v%d:' % i for i in list(range(8)) + list(range(16, 32))]


def check_case(runner, base, case_path, work, steps):
    case = fncase.read(case_path)
    apply_bindings(case[1], base[0].get('_binds', ()))    # a case's copy of a PLT page would bring the recorded slots back
    ur = uc_replay.replay(base, case, steps)
    if ur[0]['status'] == 'incomplete':
        return case[0]['fn'], 'incomplete', [ur[0]['detail']]
    if ur[0]['status'] == 'timeout':          # Unicorn's step limit: no verdict (the lifted side would only be judged alone)
        return case[0]['fn'], 'timeout', [ur[0]['detail']]
    lr = run_lifted(runner, base, case, work)
    if lr[0]['status'] == 'unmappable':       # the runner could not map the recording on this PC: no verdict on the lifter
        return case[0]['fn'], 'unmappable', [lr[0]['detail']]
    d = compare(ur, lr, limit=10 ** 6)
    if d and lr[0]['detail'].startswith('imports ') and all(x.startswith(tuple(CALLER_SAVED)) for x in d):
        # only registers a call may clobber, after the call followed an import: the linked sdk has native string routines
        # (config.py inline_replace) that leave them as they were, where Unicorn runs the guest's. No verdict.
        return case[0]['fn'], 'import-regs', d[:8]
    if d:
        return case[0]['fn'], 'differ', d[:8] + (['... %d more' % (len(d) - 8)] if len(d) > 8 else [])
    if ur[0]['status'] == 'done':
        return case[0]['fn'], 'equal', []
    return case[0]['fn'], ur[0]['status'], [ur[0]['detail']]


def report(results, out=sys.stdout):
    """results: [(case path, fn, verdict, notes)]. Prints a per-function table and every difference."""
    per = collections.defaultdict(collections.Counter)
    for _, fn, v, _ in results:
        per[fn][v] += 1
    kinds = ('equal', 'differ', 'incomplete', 'leaves', 'trap', 'timeout', 'unmappable', 'import-regs')
    out.write('%-14s %s\n' % ('function', ' '.join('%10s' % k for k in kinds)))
    for fn in sorted(per):
        out.write('%#-14x %s\n' % (fn, ' '.join('%10d' % per[fn][k] for k in kinds)))
    tot = collections.Counter(v for _, _, v, _ in results)
    out.write('total: %s\n' % ', '.join('%s %d' % (k, tot[k]) for k in sorted(tot)))
    for path, fn, v, notes in results:
        if v == 'differ':
            out.write('\nDIFFER %#x  %s\n' % (fn, path))
            for n in notes:
                out.write('    %s\n' % n)
    return tot


def cmd_check(a):
    base = load_base(a.base, a.modules)
    paths = sorted(glob.glob(os.path.join(a.cases, '**', '*.fnc'), recursive=True))
    # the recorder writes base.fnc into the same folder as the cases: keep only files of kind 'case'
    paths = [p for p in paths if os.path.abspath(p) != os.path.abspath(a.base) and fncase.read_header(p).get('kind') == 'case']
    rec = base[0].get('rec')                  # the recorder tags a run's base and cases alike
    stale = {p for p in paths if rec is not None and fncase.read_header(p).get('rec', rec) != rec}
    if stale:                                 # from another recording into the same folder: their memory is not this base's
        print('skipping %d case files of another recording than %s' % (len(stale), a.base))
        paths = [p for p in paths if p not in stale]
    if a.filter:
        want = {int(x, 16) for x in a.filter.split(',')}
        paths = [p for p in paths if fncase.read_header(p)['fn'] in want]
    work = a.work or os.path.join(a.cases, '..', 'fncheck_work')
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = list(ex.map(lambda p: (p,) + check_case(a.runner, base, p, work, a.steps), paths))
    tot = report(res)
    return 1 if tot['differ'] else 0


MODULE_LO, MODULE_HI = 0x7100000000, 0x7800000000   # main .. rtld (runtime/include/nxrt/memory.h): addresses stable between runs
SEED_REACH = 0x4000                                   # how far before the missing address an object may start


def module_words(mem, pages):
    """[(value, slot)] of every 8-byte word in the given writable module pages that points outside the modules."""
    import array
    out = []
    for a in pages:
        words = array.array('Q', mem.pages[a])
        if sys.byteorder != 'little':
            words.byteswap()
        for i, v in enumerate(words):
            if v >= MODULE_HI and v < 0x8000000000:
                out.append((v, a + 8 * i))
    return out


def cmd_seeds(a):
    import bisect
    base = load_base(a.base, a.modules)
    bh, bm = base
    paths = sorted(glob.glob(os.path.join(a.cases, '**', '*.fnc'), recursive=True))
    paths = [p for p in paths if os.path.abspath(p) != os.path.abspath(a.base) and fncase.read_header(p).get('kind') == 'case']
    base_pages = [p for p, f in bm.flags.items() if f & W and MODULE_LO <= p < MODULE_HI]
    base_words = sorted(module_words(bm, base_pages))

    def one(path):
        case = fncase.read(path)
        apply_bindings(case[1], base[0].get('_binds', ()))
        ur = uc_replay.replay(base, case, a.steps)
        if ur[0]['status'] != 'incomplete':
            return case[0]['fn'], None, []
        miss = int(ur[0]['detail'], 16)
        cm = case[1]
        own = [p for p, f in cm.flags.items() if f & W and MODULE_LO <= p < MODULE_HI]
        words = sorted([w for w in base_words if w[1] & ~(PAGE - 1) not in cm.pages] + module_words(cm, own))
        hits = words[bisect.bisect_left(words, (miss - SEED_REACH, 0)):bisect.bisect_right(words, (miss, 1 << 64))]
        if hits:                 # the nearest object start(s) before the missing address
            top = max(v for v, _ in hits)
            hits = [w for w in hits if w[0] == top]
        return case[0]['fn'], miss, [slot for _, slot in hits]

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = list(ex.map(one, paths))
    seeds = collections.defaultdict(set)
    n_inc = n_found = 0
    for fn, miss, slots in res:
        if miss is None:
            continue
        n_inc += 1
        n_found += bool(slots)
        seeds[fn].update(slots)
    with open(a.out, 'w') as f:
        f.write('# fncheck seeds: <function> <module word to follow>; from %d incomplete calls in %s\n' % (n_inc, a.cases))
        for fn in sorted(seeds):
            for slot in sorted(seeds[fn]):
                f.write('%x %x\n' % (fn, slot))
    print('%d cases, %d incomplete, %d with a module word pointing at the missing object (%d seeds for %d functions); '
          'the rest are reached through other memory (raise fn_record_depth / fn_record_pages)' %
          (len(res), n_inc, n_found, sum(map(len, seeds.values())), sum(1 for v in seeds.values() if v)))
    return 0


def cmd_show(a):
    ur, lr = fncase.read(a.unicorn), fncase.read(a.lifted)
    for line in compare(ur, lr, limit=10 ** 6) or ['no difference']:
        print(line)


# ---- self-test on oracle/e2e programs (no game data) ---------------------------------------------------------------------

STACK_BELOW, STACK_ABOVE = 0x10000, 0x4000     # the recorder's stack window around SP (the runtime uses the same)


def record_elf(elf, calls, model='max'):
    """Record the first `calls` calls of every function of a static test ELF while Unicorn runs its test_main, the way the
    runtime's recorder does: entry registers; memory = the module's segments as a base (at the start of the run), and per
    call the writable pages that differ from the base plus the stack window around SP. Returns (base, [case])."""
    sys.path.insert(0, os.path.join(HERE, '..', 'e2e'))
    import unicorn_side as us
    from nxrecomp.image import Image
    from unicorn import UC_HOOK_CODE
    img = Image.from_static_elf(elf)
    page_end = (img.end + PAGE - 1) // PAGE * PAGE
    full = bytearray(img.mem) + bytes(page_end - img.base - len(img.mem))
    base = fncase.Mem()
    wr = set()
    for off, size, flags in img.segments:
        lo, hi = off // PAGE * PAGE, (off + size + PAGE - 1) // PAGE * PAGE
        for p in range(lo, hi, PAGE):
            fl = (X if flags & 1 else 0) | (W if flags & 2 else 0)
            base.pages[img.base + p] = bytes(full[p:p + PAGE])
            base.flags[img.base + p] = base.flags.get(img.base + p, 0) | fl
            if fl & W:
                wr.add(img.base + p)
    for a in list(base.pages):
        if base.flags[a] & X:
            base.flags[a] &= ~W
            wr.discard(a)
    tls = fncase.Mem()
    tls.add(us.TLS, us.pattern(us.TLS_SIZE, 2), W)
    tls.add(us.TLSRO, us.pattern(us.TLS_SIZE, 3), W)
    base = base.overlay(tls)
    fns = {}
    for name, typ, bind, shndx, value, size in img.symbols():
        if typ == 2 and size and name != 'test_main':
            fns[value] = name
    uc, A = us.make_uc(model)
    uc.mem_map(img.base, page_end - img.base)
    uc.mem_write(img.base, bytes(img.mem))
    uc.mem_map(us.STACK, us.STACK_SIZE)
    uc.mem_map(us.TLS, us.TLS_SIZE)
    uc.mem_map(us.TLSRO, us.TLS_SIZE)
    uc.mem_write(us.TLS, us.pattern(us.TLS_SIZE, 2))
    uc.mem_write(us.TLSRO, us.pattern(us.TLS_SIZE, 3))
    uc.mem_map(us.SENTINEL, PAGE)
    seen = collections.Counter()
    cases = []

    def on_code(uc_, address, size, user):
        if address not in fns or seen[address] >= calls:
            return
        seen[address] += 1
        regs = uc_replay.get_regs(uc_, A)
        mem = fncase.Mem()
        for p in sorted(wr):
            cur = bytes(uc_.mem_read(p, PAGE))
            if cur != base.pages[p]:
                mem.add(p, cur, W)
        lo = max(us.STACK, (regs['sp'] - STACK_BELOW) // PAGE * PAGE)
        hi = min(us.STACK + us.STACK_SIZE, (regs['sp'] + STACK_ABOVE + PAGE - 1) // PAGE * PAGE)
        mem.add(lo, bytes(uc_.mem_read(lo, hi - lo)), W)
        for t in (us.TLS, us.TLSRO):
            mem.add(t, bytes(uc_.mem_read(t, us.TLS_SIZE)), W)
        cases.append(({'kind': 'case', 'fn': address, 'regs': regs,
                       'note': '%s call %d of %s' % (fns[address], seen[address], os.path.basename(elf))}, mem))
    uc.hook_add(UC_HOOK_CODE, on_code, begin=img.base + img.text_start, end=img.base + img.text_start + img.text_size)
    entry = [v for n, t, b, s, v, z in img.symbols() if n == 'test_main'][0]
    uc.reg_write(A.UC_ARM64_REG_SP, us.STACK + us.STACK_SIZE - 0x100)
    uc.reg_write(A.UC_ARM64_REG_X30, us.SENTINEL)
    uc.reg_write(A.UC_ARM64_REG_TPIDR_EL0, us.TLS)
    uc.reg_write(A.UC_ARM64_REG_TPIDRRO_EL0, us.TLSRO)
    try:
        uc.emu_start(entry, us.SENTINEL, count=us.MAX_STEPS)
    except Exception as e:      # noqa: BLE001 (a program that needs the e2e unwinder: keep the calls recorded so far)
        print('  note: %s stopped early under Unicorn (%s); %d calls recorded' % (os.path.basename(elf), e, len(cases)))
    return ({'kind': 'base', 'note': 'segments of %s' % os.path.basename(elf)}, base), cases


def cmd_selftest(a):
    sys.path.insert(0, os.path.join(HERE, '..', 'e2e'))
    import build_prog
    os.makedirs(a.build, exist_ok=True)
    srcs = sorted(glob.glob(os.path.join(HERE, '..', 'e2e', 'progs', '[0-9][0-9]_*.c')))
    if a.progs:
        srcs = [s for s in srcs if any(os.path.basename(s).startswith(w) for w in a.progs.split(','))]
    names, elfs = [], {}
    for s in srcs:
        name = os.path.splitext(os.path.basename(s))[0]
        elf = os.path.join(a.build, name + '.elf')
        cmd = build_prog.compile_cmd(s, elf, '-O2')
        if not os.path.exists(cmd[0]):
            cmd[0] = os.path.basename(cmd[0]).replace('.exe', '')
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            print('skip %s: compile failed: %s' % (name, (r.stderr or r.stdout)[-300:]))
            continue
        names.append(name)
        elfs[name] = elf
    cm = os.path.join(a.build, 'cases.cmake')
    with open(cm, 'w') as f:
        f.write('set(FNC_CASE_NAMES %s)\n' % ' '.join(names))
        for n in names:
            f.write('set(FNC_ELF_%s "%s")\n' % (n, elfs[n].replace('\\', '/')))
    bdir = os.path.join(a.build, 'cmake')
    gen = ['cmake', '-S', HERE, '-B', bdir, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DFNC_CASES=' + cm.replace('\\', '/')]
    if os.name == 'nt':
        gen.append('-DCMAKE_TOOLCHAIN_FILE=' + os.path.join(ROOT, 'cmake', 'clang-cl.cmake').replace('\\', '/'))
    else:
        gen += ['-DCMAKE_C_COMPILER=clang', '-DCMAKE_CXX_COMPILER=clang++', '-DNX_PYTHON=' + sys.executable]
    for cmd in (gen, ['cmake', '--build', bdir, '-j', str(a.jobs)]):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            print((r.stdout + r.stderr)[-3000:])
            return 2
    allres = []
    for n in names:
        base, cases = record_elf(elfs[n], a.calls)
        runner = os.path.join(bdir, 'fnc_' + n + ('.exe' if os.name == 'nt' else ''))
        cdir = os.path.join(a.build, 'cases', n)
        os.makedirs(cdir, exist_ok=True)
        fncase.write(os.path.join(cdir, '..', n + '.base.fnc'), base[0], base[1])
        for i, (h, m) in enumerate(cases):
            p = os.path.join(cdir, '%03d_%x.fnc' % (i, h['fn']))
            fncase.write(p, h, m)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            res = list(ex.map(lambda p: (p,) + check_case(runner, base, p, os.path.join(a.build, 'work'), uc_replay.DEFAULT_STEPS),
                              sorted(glob.glob(os.path.join(cdir, '*.fnc')))))
        c = collections.Counter(v for _, _, v, _ in res)
        print('%-16s %3d cases: %s' % (n, len(res), ', '.join('%s %d' % kv for kv in sorted(c.items()))))
        allres += res
    print()
    tot = report([r for r in allres if r[2] == 'differ'] or [], sys.stdout) if any(r[2] == 'differ' for r in allres) else \
        collections.Counter(v for _, _, v, _ in allres)
    print('selftest: %s' % ', '.join('%s %d' % kv for kv in sorted(collections.Counter(v for _, _, v, _ in allres).items())))
    return 1 if tot['differ'] else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sp = ap.add_subparsers(dest='cmd', required=True)
    c = sp.add_parser('check')
    c.add_argument('--base', required=True)
    c.add_argument('--cases', required=True)
    c.add_argument('--runner', required=True)
    c.add_argument('--work', default='')
    c.add_argument('--modules', default='', help="the recording's modules.fnc: follow calls into the other modules (the runner "
                   'must be built with them, FNC_EXTRA_MODULES)')
    c.add_argument('--filter', default='')
    c.add_argument('--jobs', type=int, default=max(2, (os.cpu_count() or 8) // 2))
    c.add_argument('--steps', type=int, default=uc_replay.DEFAULT_STEPS)
    d = sp.add_parser('seeds')
    d.add_argument('--base', required=True)
    d.add_argument('--cases', required=True)
    d.add_argument('--out', required=True)
    d.add_argument('--modules', default='')
    d.add_argument('--jobs', type=int, default=max(2, (os.cpu_count() or 8) // 2))
    d.add_argument('--steps', type=int, default=uc_replay.DEFAULT_STEPS)
    s = sp.add_parser('show')
    s.add_argument('unicorn')
    s.add_argument('lifted')
    t = sp.add_parser('selftest')
    t.add_argument('--build', default=os.path.join(ROOT, 'build', 'fncheck'))
    t.add_argument('--progs', default='')
    t.add_argument('--calls', type=int, default=3)
    t.add_argument('--jobs', type=int, default=max(2, (os.cpu_count() or 8) // 2))
    a = ap.parse_args()
    sys.exit({'check': cmd_check, 'seeds': cmd_seeds, 'show': cmd_show, 'selftest': cmd_selftest}[a.cmd](a) or 0)


if __name__ == '__main__':
    main()
