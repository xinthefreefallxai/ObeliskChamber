# SPDX-License-Identifier: GPL-3.0-or-later
"""Lift only what a mod changes, from what the lift of the unmodded module learned.

lift_module(facts=...) saves its facts: every function's end, branch targets and calls, the register classes the optimisations use, and
which file each function went to. lift_delta then takes the module as the mods patch it, with their hook sites, and writes the C++ of
the functions that must be replaced in the finished program, for a small DLL (mod swap: game-build/release/fefw_build.py builds it,
runtime/src/core/mod_swap.cpp puts it in place when the game starts).

What is replaced:
  - every function a patched byte or a hook site is in, and what discovery then finds that the unmodded module does not have;
  - every function whose C++ depends on something that changed about another one (a register class, an inlined copy of it: fi_);
  - every function of the same C++ file that calls one of those, directly or through others: the host compiler may have inlined the old
    code there, or used what it learned from it. Files are compiled on their own (no LTO), so it goes no further.
The function list, the landing pads and the jump tables are worked out from the patched module in full, as a lift does; only the
functions themselves are taken from the facts, and only when nothing in them changed.

A mod this can't handle raises Refused: Set up then builds the whole program with the mod in it, as without mod swap.

Lifting only the changed functions into a DLL when mods change is xc2-recomp's idea (PR 215, MIT; no code taken)."""
import bisect
import collections
import marshal
import os
import re
import time
import zlib

from . import program

FACTS_FORMAT = 1
SWAP_FORMAT = 1                      # runtime/include/nxrt/mod_swap.h kModSwapFormat
UNIT_INSNS = 12000                   # instructions per C++ file of the DLL (the files are compiled side by side)


class Refused(Exception):
    """This mod can't be swapped in: the reason, for the player."""


class Facts:
    """Collects what lift_module learns (its `facts` argument)."""

    def __init__(self, env):
        if env.plain or env.layout or env.code_extra or getattr(env, 'mod_sites', None):
            raise ValueError('facts are saved from a lift without mods only')
        self.env = env
        # A mod's code may go in the padding after the text (Set up lets the text grow over it): the program's module table includes it.
        env.table_hi = min((env.base + s for s, _, _ in env.img.segments if env.base + s >= env.code_hi), default=env.code_hi)
        self.scan = {}
        self.front = {'jt': dict(env.jt), 'tailbr': sorted(env.tailbr), 'pads': list(env.pads), 'catchers': sorted(env.catchers),
                      'cfa_cs': sorted(env.cfa_cs), 'patches': dict(env.patches), 'sites': {k: sorted(v) for k, v in env.sites.items()}}

    def scanned(self, scans, alien, ends):
        """One batch of _worker_scan: a later scan of a function (its end moved) replaces the earlier one."""
        for a, (calls, runs_on) in scans.items():
            self.scan[a] = (ends[a], bool(alien.get(a, (False,))[0]), calls, runs_on)

    def write(self, path, spec, units, resume, log):
        env = self.env
        d = dict(self.front, format=FACTS_FORMAT, name=env.img.name, base=env.base, ends=dict(spec['ends']), scan=self.scan,
                 nonabi=list(spec.get('nonabi', ())), cs_alien=list(spec.get('cs_alien', ())), units={k: list(v) for k, v in units.items()},
                 resume=dict(resume), eh=env.eh_digest, opt=sorted(env.opt))
        data = zlib.compress(marshal.dumps(d), 1)
        tmp = path + '.tmp'
        with open(tmp, 'wb') as f:
            f.write(data)
        os.replace(tmp, path)
        log('%s: facts for mod swaps saved (%.1f MB)' % (env.img.name, len(data) / 1e6))


def load_facts(path):
    try:
        with open(path, 'rb') as f:
            d = marshal.loads(zlib.decompress(f.read()))
    except (OSError, ValueError, EOFError, TypeError, zlib.error) as e:
        raise Refused('what Set up saved about the game code can\'t be read (%s)' % e)
    if d.get('format') != FACTS_FORMAT:
        raise Refused('what Set up saved about the game code is another version\'s')
    return d


def eh_range(img):
    """A stretch of the image that surely holds the unwind data (generous: what overlaps it is compared in full)."""
    from . import eh
    fdes, _ = eh.all_fdes(img)
    at = [f.insns[0] for f in fdes] + [f.lsda for f in fdes if f.lsda] + ([img.eh_hdr] if img.eh_hdr else [])
    return (min(at) - 0x1000, max(at) + 0x100000) if at else (0, 0)


def check_tables(env, old):
    """Refuses patches to what the finished program holds outside the functions: its unwind tables and its symbols and imports."""
    img = env.img
    for what, a, b in (('landing pads', env.pads, old['pads']), ('catching functions', sorted(env.catchers), old['catchers']),
                       ('frame registers', sorted(env.cfa_cs), old['cfa_cs'])):
        if a != b:
            raise Refused('a mod changes the exception tables (%s)' % what)
    outside = [(lo - env.base, hi - env.base) for lo, hi in env.plain if hi > env.text_hi or lo < env.text_lo]
    if not outside:
        return
    dt = img.dt
    tables = [(img.sym_off, img.sym_off + 24 * img.nsym), (img.str_off, img.str_off + dt.get(10, 0)), (dt.get(23, 0), dt.get(23, 0) + dt.get(2, 0))]
    if any(lo < e and hi > s for lo, hi in outside for s, e in (tables if img.nsym and img.symtab_is_dynamic else ())):
        raise Refused('a mod changes the symbol or import tables')
    s, e = eh_range(img)
    if any(lo < e and hi > s for lo, hi in outside):
        m = []
        program.emit_eh_tables(env, m)
        if program.hashlib.sha256('\n'.join(m).encode()).hexdigest() != old['eh']:
            raise Refused('a mod changes the exception tables')


def changed_addresses(env, old):
    """The code addresses something changed at: patched words, hook sites, jump tables that resolve differently."""
    out = set()
    for lo, hi in env.plain:
        out.update(range(max(lo & ~3, env.text_lo), min(hi, env.text_hi), 4))
    out.update(a for a, _ in set(env.patches.items()) ^ set(old['patches'].items()))
    for k, v in env.sites.items():
        out |= v ^ set(old['sites'].get(k, ()))
    out.update(a for a in set(env.jt) | set(old['jt']) if env.jt.get(a) != old['jt'].get(a))
    out |= env.tailbr ^ set(old['tailbr'])
    return sorted(out)


class Delta:
    """The functions of the patched module that differ from the unmodded one's, found from its facts."""

    def __init__(self, spec, old, log=print):
        t0 = time.time()
        env, spec, entries, _, seeds, _ = program.analyse_module(spec, log)
        if env.base != old['base'] or env.img.name != old['name'] or sorted(env.opt) != old['opt']:
            raise Refused('what Set up saved is about another module')
        if env.code_extra:
            raise Refused('a mod runs code in the game\'s data')
        check_tables(env, old)
        self.log, self.old = log, old
        self.at = changed_addresses(env, old)
        program._worker_init(dict(spec, site_boxes=[], keep_scan=True))
        self.env = w = program._worker_env
        listed = env.ends
        self.ends = ends = dict(listed)
        # An entry of the unmodded module that nothing reaches any more stays one: the program has it, and the code before it falls
        # through into it, which runs the same.
        known = set(listed) | set(old['ends']) | set(seeds)
        found = (known - set(listed)) | set(seeds) | set(entries)
        self.scan, self.lifted = {}, set()
        while True:
            order = sorted(known)
            for a in found:
                i = bisect.bisect_right(order, a)
                ends[a] = min(order[i] if i < len(order) else env.code_hi, env.region_end(a))
            todo = [a for a in order if not self.current(a)]
            if not todo:
                break
            _, _, wanted, alien, _, scans = program._worker_scan([(a, ends[a]) for a in todo])
            for a, (calls, runs_on) in scans.items():
                self.scan[a] = (ends[a], bool(alien.get(a, (False,))[0]), calls, runs_on)
            self.lifted.update(todo)
            new = {t for t in wanted if t not in known and env.is_code(t)}
            known |= new
            found |= new
        self.funcs = order
        w.ends, w.starts = ends, order
        nonabi = set(program.nonabi_entries(env, found))
        alien = set()
        if 'nvlocal' in env.opt:
            alien_of = {a: self.of(a)[1:3] for a in order}
            alien = set(program.alien_entries(alien_of, nonabi, [a for a in order if a not in found], ends))
        self.classes = (nonabi ^ set(old['nonabi'])) | (alien ^ set(old['cs_alien']))
        w.nonabi, w.cs_alien = frozenset(nonabi), frozenset(alien)
        log('%s: %d addresses changed, %d functions lifted again to find what they reach, %d new  (%.1fs)'
            % (env.img.name, len(self.at), len(self.lifted), len(known - set(old['ends'])), time.time() - t0))

    def of(self, a):
        """(end, touches_cs_unsaved, calls, whether it runs on into the code at its end) of a function: this lift's, else the facts'."""
        return self.scan.get(a) or self.old['scan'][a]

    def current(self, a):
        """Whether what is known about function a holds for the patched module."""
        e = self.ends[a]
        if a in self.scan:
            return self.scan[a][0] == e
        s = self.old['scan'].get(a)
        i = bisect.bisect_left(self.at, a)
        return s is not None and s[0] == e and not (i < len(self.at) and self.at[i] < e)

    def replaced(self):
        """The functions to put in the DLL, sorted (see the top of this file)."""
        env, old = self.env, self.old
        has = set(old['ends'])
        out = set(self.lifted) | self.classes
        # a native routine that does the work of a function the mods change: only a full lift can take it out (refused below)
        out.update(a for a in env.cfg.inline_replace if a in self.ends and env.mod_touches(a))
        for a in self.funcs:
            if a in out:
                continue
            end, _, calls, runs_on = self.of(a)
            # a changed class of something it calls, or a new function where it ends, which it now runs on into
            if (self.classes and not self.classes.isdisjoint(calls)) or (runs_on and (end in self.classes or end not in has and end in self.ends)):
                out.add(a)
        # inlined copies the lifter makes (GameConfig.inline_edges: fi_<callee> in the caller's file)
        copies = {a: [c for c in cs if c in old['ends']] for a, cs in env.inline_edges.items()}
        out.update(a for a, cs in copies.items() if a in self.ends and not out.isdisjoint(cs))
        # the same file's callers, and theirs
        unit_of = {a: k for k, fs in old['units'].items() for a in fs}
        units = {unit_of[a] for a in out if a in unit_of}
        def old_calls(a):
            end, _, calls, runs_on = old['scan'][a]
            return calls + (end,) if runs_on else calls
        callers = collections.defaultdict(set)
        for k in units:
            for g in old['units'][k]:
                calls = set(old_calls(g))
                for c in copies.get(g, ()):                     # fi_<c>'s own calls are in g's file too
                    calls.update(old_calls(c))
                for t in calls:
                    if unit_of.get(t) == k:
                        callers[t].add(g)
        queue = list(out)
        while queue:
            for g in callers.get(queue.pop(), ()):
                if g not in out:
                    out.add(g)
                    queue.append(g)
        out = sorted(a for a in out if a in self.ends)
        native = [a for a in out if a in env.cfg.inline_replace or a in env.overrides]
        if native:
            raise Refused('a mod changes code that has a native version, or that such code uses (%s)' % ', '.join('0x%x' % a for a in native[:8]))
        return out

    def landings(self, rows):
        """[(landing pad, function)] of the DLL: `rows` ((pad, function) as lift_function returns them) with the function the program
        resumes each pad in, when the DLL replaces it."""
        have = collections.defaultdict(set)
        for pad, a in rows:
            have[pad].add(a)
        out = []
        for pad, fs in sorted(have.items()):
            a = self.old['resume'].get(pad)
            if a is None or self.ends.get(a, 0) <= pad or min(fs) < a:
                raise Refused('a mod changes where an exception lands (0x%x)' % pad)
            if a in fs:
                out.append((pad, a))
        return out


# ---------------------------------------------------------------------------------------------------- the DLL's files
_DEF = re.compile(r'^(?:__attribute__\(\([^\n]*?\)\) |NX_OPTNONE )*void ([fu])_([0-9a-f]+)\(', re.M)

# runtime/include/nxrt/mod_swap.h has the same declarations (recomp/tests/delta_test.py compares them)
TABLE_TYPES = '''struct NxSwapImport { uint64_t addr; void (**slot)(Ctx *); };
struct NxSwap {
    uint32_t size, format, abi;
    uint32_t exe_time, exe_size, exe_entry;
    uint32_t module_index;
    const FnEntry *fns; uint32_t nfns;
    const NxSwapImport *imports; uint32_t nimports;
    const NxResume *resume; uint32_t nresume;
};'''


def header(defined, called):
    """funcs.h of the DLL: its own functions, and the program's through pointers the runtime fills (table)."""
    arg = 'Ctx *__restrict NX_NOESC c'
    h = ['/* generated by nxrecomp -- do not edit */', '#ifndef NXRECOMP_FUNCS_H', '#define NXRECOMP_FUNCS_H', '#include <nxrecomp/ctx.h>',
         'extern "C" {', '#define NX_OPTNONE __attribute__((optnone, noinline))', 'typedef void (*NxSwapCall)(%s);' % arg]
    h += ['void %s_%x(%s%s);' % (k, a, arg, ', uint64_t rp' if k == 'u' else '') for k, a in defined]
    for a in called:
        h.append('extern NxSwapCall p_%x; static inline __attribute__((always_inline)) void f_%x(%s) { p_%x(c); }' % (a, a, arg, a))
    return '\n'.join(h + ['}', '#endif', ''])


def table(index, fns, called, landings):
    m = ['/* generated by nxrecomp -- do not edit */', '#include <nxrecomp/ctx.h>', '#include "funcs.h"', '', 'extern "C" {', TABLE_TYPES]
    m += ['NxSwapCall p_%x;' % a for a in called]
    m += ['static const FnEntry fns[] = {'] + ['  { 0x%xULL, f_%x },' % (a, a) for a in fns] + ['};']
    m += ['static const NxSwapImport imports[] = {'] + ['  { 0x%xULL, (void (**)(Ctx *))&p_%x },' % (a, a) for a in called] + ['  { 0, 0 },', '};']
    m += ['static const NxResume resume[] = {'] + ['  { 0x%xULL, u_%x },' % x for x in landings] + ['  { 0, 0 },', '};']
    # NX_SWAP_EXE_*: the program this DLL was built for, from its PE header (fefw_build.py)
    m.append('extern __declspec(dllexport) const NxSwap nx_mod_swap;')
    m.append('const NxSwap nx_mod_swap = { sizeof(NxSwap), %d, NXRECOMP_ABI_VERSION, NX_SWAP_EXE_TIME, NX_SWAP_EXE_SIZE, NX_SWAP_EXE_ENTRY, %d, '
             'fns, %d, imports, %d, resume, %d };' % (SWAP_FORMAT, index, len(fns), len(called), len(landings)))
    return '\n'.join(m + ['}', ''])


def lift_delta(spec, facts, outdir, log=print):
    """Write the C++ of the DLL that turns the program lifted with `facts` (a path) into the one `spec` describes.
    -> {'functions': [replaced or new], 'files': [...]}; no files when the mods change no code. Raises Refused."""
    t0 = time.time()
    d = Delta(spec, load_facts(facts), log)
    fns = d.replaced()
    os.makedirs(outdir, exist_ok=True)
    for n in os.listdir(outdir):
        if n.endswith('.cpp') or n == 'funcs.h':
            os.remove(os.path.join(outdir, n))
    if not fns:
        log('the mods change no code')
        return {'functions': [], 'files': []}
    parts, size = [[]], 0
    for a in fns:
        n = (d.ends[a] - a) // 4
        if parts[-1] and size + n > UNIT_INSNS:
            parts.append([])
            size = 0
        parts[-1].append(a)
        size += n
    texts, resume = [], []
    for p in parts:
        text, rows, _, _ = program._worker_text(p)
        texts.append(text)
        resume += rows
    whole = '\n'.join(texts)
    defined = sorted({(k, int(h, 16)) for k, h in _DEF.findall(whole)}, key=lambda x: (x[1], x[0]))
    names = {(k, int(h, 16)) for k, h in program._FN_REF.findall(whole)}
    missing = names - set(defined)
    called = sorted(a for k, a in missing if k == 'f')
    odd = [a for a in called if a not in d.old['ends']] + [a for k, a in missing if k == 'u']
    if odd or {a for k, a in defined if k == 'f'} != set(fns):
        raise Refused('internal: functions neither in the program nor in the DLL (%s)' % ', '.join('%x' % a for a in odd[:8]))
    landings = d.landings(resume)
    files = {'swap_%03d.cpp' % i: program.GEN_HEADER + t + '\n' for i, t in enumerate(texts)}
    files['swap_table.cpp'] = table(d.env.module_index, fns, called, landings)
    files['funcs.h'] = header(defined, called)
    for n, t in files.items():
        with open(os.path.join(outdir, n), 'w', encoding='utf-8', newline='\n') as f:
            f.write(t)
    have = d.old['ends']
    log('%s: %d functions to replace and %d new ones in %d files, %d calls into the program  (%.1fs)'
        % (d.env.img.name, sum(a in have for a in fns), sum(a not in have for a in fns), len(texts), len(called), time.time() - t0))
    return {'functions': fns, 'files': sorted(n for n in files if n.endswith('.cpp'))}
