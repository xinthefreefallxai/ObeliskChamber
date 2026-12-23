# SPDX-License-Identifier: GPL-3.0-or-later
"""The mod swap's partial lift (nxrecomp/delta.py) against full lifts of the same patched module: every function whose C++ differs from the
unmodded lift must be in the delta, with the full lift's text; so must every same-file caller of one. Made-up code only (random functions
of hand-assembled instructions), with random patches and hook sites. Also: what the delta refuses, and that the tables it writes have the
runtime's layout (runtime/include/nxrt/mod_swap.h). Run: python recomp/tests/delta_test.py [seeds]"""
import bisect
import os
import random
import re
import struct
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'recomp'))
os.environ['NXRECOMP_OPT'] = 'flags,vstore,tregs,loopbar,nvlocal'          # as fefw's config.py
from nxrecomp import config, delta, program  # noqa: E402
from nxrecomp.image import Image  # noqa: E402

BASE = 0x7100000000
SIZE = 0x10000
RET, NOP = 0xd65f03c0, 0xd503201f
FUNCS, SHARDS = 60, 6


def quiet(*a):
    pass


def branch(pc, to, op=0x14000000):
    return op | (((to - pc) >> 2) & 0x3FFFFFF)


def bl(pc, to):
    return branch(pc, to, 0x94000000)


def made_up_code(rnd):
    """-> (image bytes, [(entry, end)] of the functions, those the symbols name). Leaves and callers, some saving x19 and some using it unsaved;
    branches within the function, into the middle of others (cold parts) and to their starts (tail calls); some run on into the next."""
    mem, funcs, later, pc = bytearray(SIZE), [], [], 0x100
    for _ in range(FUNCS):
        start, w, framed = pc, [], rnd.random() < .5

        def jump(kind):
            later.append((start + 4 * len(w), kind))          # noqa: B023
            w.append(0)                                       # noqa: B023
        if framed:                                            # stp x29, x30, [sp, #-32]!; str x19, [sp, #16]; mov x29, sp; mov x19, x0
            w += [0xa9be7bfd, 0xf9000bf3, 0x910003fd, 0xaa0003f3]
        for _ in range(rnd.randrange(3, 16)):
            x = rnd.random()
            if x < .2:
                jump('bl' if x < .12 else 'cold')
            elif x < .26:
                jump('inside')
            elif x < (.34 if framed else .28):                # x19
                w.append(rnd.choice([0x8b130000, 0x91000673]))
            else:                                             # add, sub, cmp, csel; add and add with x9
                w.append(rnd.choice([0x8b010000, 0xcb010000, 0xf1000c1f, 0x9a810000, 0x8b090129, 0x91000529]))
        if framed:
            w += [0xf9400bf3, 0xa8c27bfd]
        x = rnd.random()
        if x < .6:
            w.append(RET)
        elif x < .8:
            jump('tail' if x < .75 else 'cold')
        for k, word in enumerate(w):
            struct.pack_into('<I', mem, start + 4 * k, word)
        pc = start + 4 * len(w)
        funcs.append((start, pc))

    def branch_if(at, to):
        return (0x54000000 if rnd.random() < .5 else 0xb4000000) | (((to - at) >> 2) & 0x7FFFF) << 5      # b.eq / cbz x0
    for at, kind in later:
        a, b = next(x for x in funcs if x[0] <= at < x[1]) if kind == 'inside' else rnd.choice(funcs)
        to = a if kind in ('bl', 'tail') else rnd.randrange(a, b, 4)
        word = bl(at, to) if kind == 'bl' else branch(at, to) if kind == 'tail' or (kind == 'cold' and rnd.random() < .4) else branch_if(at, to)
        struct.pack_into('<I', mem, at, word)
    return mem[:pc], funcs, [x for x in funcs if rnd.random() < .85]


def image(mem, listed):
    img = Image('main', BASE, bytes(mem), (0, len(mem)))
    img.segments = [(0, len(mem), 5), (SIZE, 0x1000, 4)]
    img.symtab_is_dynamic, img.abs_is_addr = False, True
    img.symbols = lambda: [('fn_%d' % i, 2, 1, 1, BASE + a, b - a) for i, (a, b) in enumerate(listed)]
    return img


def spec_of(sites=None, plain=()):
    return {'kind': 'test', 'path': None, 'base': BASE, 'name': 'main', 'game': 'generic', 'patches': None, 'sites': sites, 'index': None,
            'plain': list(plain), 'layout': [], 'entries': []}


DEF = re.compile(r'^(?:__attribute__\(\(.*?\)\) |NX_OPTNONE )*(?:static inline )?void (fi|f|u)_([0-9a-f]+)\(')


def lifted(d):
    """{(kind, entry): C++ text} and {entry: file} of the functions in a lift's files."""
    texts, files = {}, {}
    for n in sorted(os.listdir(d)):
        if not re.fullmatch(r'(c|swap)_\d+\.cpp', n):
            continue
        key = None
        with open(os.path.join(d, n), encoding='utf-8') as f:
            for line in f:
                m = DEF.match(line) if key is None and not line.endswith(';\n') else None       # not a declaration
                if m:
                    key, text = (m.group(1), int(m.group(2), 16)), []
                if key is None:
                    continue
                text.append(line)
                if line == '}\n' or (m and line.rstrip().endswith('}')):
                    texts[key] = ''.join(text)
                    if key[0] == 'f':
                        files[key[1]] = n
                    key = None
    return texts, files


def called(text):
    return {int(a, 16) for a in re.findall(r'\bfi?_([0-9a-f]+)\(', text.split('{', 1)[1])}


def one_mod(rnd, mem, funcs, listed, tmp, base_texts, base_files, facts):
    """A random mod, lifted in full and as a delta -> how many functions the delta replaces or adds; None when it
    can't be swapped in."""
    mem, plain, words = bytearray(mem), [], []
    for _ in range(rnd.choice([0, 1, 4])):
        a, b = rnd.choice(funcs)
        p = rnd.randrange(a, b, 4)
        t, u = rnd.choice(funcs)
        w = rnd.choice([NOP, RET, bl(BASE + p, BASE + t), branch(BASE + p, BASE + t), branch(BASE + p, BASE + rnd.randrange(t, u, 4)), 0x8b130000])
        struct.pack_into('<I', mem, p, w)
        plain.append((p, p + 4))
        words.append('%x: %08x' % (p, w))
    if rnd.random() < .3:                                    # a code cave in the padding after the text, which grows over it
        cave, (a, b) = len(mem) + 0x40, rnd.choice(funcs)
        code = [0x91000400, bl(BASE + cave + 4, BASE + rnd.choice(funcs)[0]), RET]
        mem += bytes(0x40) + struct.pack('<3I', *code)
        p = rnd.randrange(a, b, 4)
        struct.pack_into('<I', mem, p, bl(BASE + p, BASE + cave))
        plain += [(p, p + 4), (cave, cave + 12)]
        words.append('%x: a call of code at %x' % (p, cave))
    lines = [program.MOD_SITES_MARK]
    for _ in range(rnd.choice([0, 1, 3]) if plain else rnd.choice([1, 3])):
        a, b = rnd.choice(funcs)
        kind = rnd.choice(['midhook', 'inline', 'entryhook'])
        lines.append('%s 0x%x' % (kind, BASE + (a if kind == 'entryhook' else rnd.randrange(a, b, 4))))
    sites = os.path.join(tmp, 'mod.sites')
    with open(sites, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines) + '\n')
    what = '; '.join(words + lines[1:])
    program.open_image = lambda spec: image(mem, listed)
    full, part = os.path.join(tmp, 'full'), os.path.join(tmp, 'part')
    for d in (full, part):
        for n in os.listdir(d) if os.path.isdir(d) else ():
            os.remove(os.path.join(d, n))
    program.lift_module(spec_of(sites, sorted(plain)), full, 1, SHARDS, log=quiet)
    try:
        r = delta.lift_delta(spec_of(sites, sorted(plain)), facts, part, log=quiet)
    except delta.Refused as e:                               # Set up builds the whole program then
        assert 'where an exception lands' in str(e), what
        return None
    assert all(a - BASE < SIZE for a in r['functions']), what
    want, have = lifted(full)[0], lifted(part)[0]
    assert {a for k, a in have if k == 'f'} == set(r['functions']), what
    # An entry nothing branches to any more: the full lift has it in the function before it; the delta keeps it, and the function before it
    # runs on into it.
    entries = {a for k, a in want if k == 'f'}
    gone = sorted({a for k, a in base_texts if k == 'f'} - entries)
    order = sorted(entries)

    def cut(a):
        i = bisect.bisect_right(order, a)
        return any(a < g and (i == len(order) or g < order[i]) for g in gone)
    for key, text in have.items():
        assert key not in want or want[key] == text or cut(key[1]), '%s: %s_%x differs from the full lift' % ((what,) + key)
    for key, text in want.items():
        if text != base_texts.get(key) and key not in have:
            assert cut(key[1]), '%s: %s_%x is missing' % ((what,) + key)
    for a, n in base_files.items():                          # what the host compiler may have inlined old code into
        if a not in r['functions']:
            stale = {c for c in called(base_texts['f', a]) if c in r['functions'] and base_files.get(c) == n}
            assert not stale, '%s: f_%x may hold a copy of f_%x' % (what, a, min(stale))
    return len(r['functions'])


def refuses(why, *args):
    with tempfile.TemporaryDirectory() as out:
        try:
            delta.lift_delta(*args, out, log=quiet)
        except delta.Refused as e:
            assert why in str(e), e
            return
    raise AssertionError('not refused: ' + why)


def one_game(seed):
    rnd = random.Random(seed)
    mem, funcs, listed = made_up_code(rnd)
    words = rnd.sample(range(funcs[0][0], funcs[-1][1], 4), 12) if seed % 2 else ()      # landing pads, and functions that catch
    pads = sorted(BASE + a for a in words)
    catch = {BASE + a for a, b in listed if rnd.random() < .5 and any(a <= x < b for x in words)}
    make_env, load_eh = program.Env.__init__, program.Env.load_eh
    edges = {}
    for _ in range(12):                                       # inlined copies across files (GameConfig.inline_edges)
        a, c = rnd.sample(range(FUNCS), 2)
        edges.setdefault(BASE + funcs[a][0], []).append(BASE + funcs[c][0])

    def init(self, *a, **k):
        make_env(self, *a, **k)
        self.inline_edges = {a: list(c) for a, c in edges.items()}

    def eh(self):
        self.pads, self.catchers, self.eh_starts, self.eh_data = list(pads), set(catch), set(), {}
    open_image = program.open_image
    program.Env.__init__, program.Env.load_eh = init, eh
    try:
        with tempfile.TemporaryDirectory() as tmp:
            program.open_image = lambda spec: image(mem, listed)
            facts, base, again = (os.path.join(tmp, n) for n in ('facts', 'base', 'again'))
            program.lift_module(spec_of(), base, 1, SHARDS, log=quiet)
            program.lift_module(spec_of(), again, 1, SHARDS, log=quiet, facts=facts)
            # saving the facts changes nothing in the lift but the module table's end: the runtime takes a mod's code up to there (cave)
            for n in os.listdir(base):
                with open(os.path.join(base, n), 'rb') as f, open(os.path.join(again, n), 'rb') as g:
                    a, b = f.read(), g.read()
                assert a == b or (n == 'module_main.cpp' and a.replace(b'ULL, 0x%xULL, fns' % (BASE + len(mem)), b'ULL, 0x%xULL, fns' % (BASE + SIZE)) == b), n
                assert a != b or n != 'module_main.cpp'
            assert sorted(os.listdir(base)) == sorted(os.listdir(again))
            texts, files = lifted(base)
            assert delta.lift_delta(spec_of(), facts, os.path.join(tmp, 'none'), log=quiet) == {'functions': [], 'files': []}
            sizes = [one_mod(rnd, mem, funcs, listed, tmp, texts, files, facts) for _ in range(12)]
            sizes = [n for n in sizes if n is not None]
            assert len(sizes) > 6 and any(sizes) and max(sizes) < len(files)
            # what can't be swapped
            program.open_image = lambda spec: image(mem, listed)
            p = listed[10][0]
            hot = BASE + p
            load = config.load_game

            def native(name, lift=None):
                cfg = load(name, lift)
                cfg.inline_replace = {hot: ('x(c);', ())}
                return cfg

            absorbs = {}

            def with_native(cfg, a):
                cfg.inline_replace, cfg.native_absorbs = {a: ('x(c);', ())}, absorbs
                return cfg
            config.load_game = native
            try:
                refuses('has a native version', spec_of(plain=[(p, p + 4)]), facts)
                sites = os.path.join(tmp, 'native.sites')
                with open(sites, 'w', encoding='utf-8') as f:
                    f.write('%s\nentryhook 0x%x\n' % (program.MOD_SITES_MARK, hot))
                refuses('has a native version', spec_of(sites), facts)
                # a function another file's native routine does the work of
                unit = next(k for k, fs in delta.load_facts(facts)['units'].items() if hot in fs)
                far = next(BASE + a for a, _ in listed if BASE + a not in delta.load_facts(facts)['units'][unit])
                absorbs[far] = (hot,)
                config.load_game = lambda name, lift=None: with_native(load(name, lift), far)
                refuses('has a native version', spec_of(plain=[(p, p + 4)]), facts)
            finally:
                config.load_game = load
            with open(facts, 'r+b') as f:
                f.write(b'\0\0\0\0')
            refuses('can\'t be read', spec_of(plain=[(p, p + 4)]), facts)
            refuses('can\'t be read', spec_of(), facts + '.none')
    finally:
        program.open_image, program.Env.__init__, program.Env.load_eh = open_image, make_env, load_eh
    return sizes


def tables():
    """delta.py's declarations and the runtime's are the same."""
    with open(os.path.join(ROOT, 'runtime', 'include', 'nxrt', 'mod_swap.h'), encoding='utf-8') as f:
        rt = f.read()
    assert int(re.search(r'kModSwapFormat = (\d+)', rt).group(1)) == delta.SWAP_FORMAT

    def fields(text, name):
        body = re.search(r'struct %s \{(.*?)\};' % name, text, re.S).group(1)
        body = re.sub(r'//[^\n]*', '', body).replace('::', '')
        out = []
        for stmt in body.split(';'):
            stmt = re.sub(r'\s+', ' ', stmt).strip().replace('* ', '*').replace(' *', '*')
            if stmt:
                head, _, names = stmt.partition(' ') if '(' in stmt else stmt.rpartition('*') if '*' in stmt else stmt.partition(' ')
                out += [(head, n.strip()) for n in names.split(',')]
        return out
    for name in ('NxSwapImport', 'NxSwap'):
        assert fields(rt, name) == fields(delta.TABLE_TYPES, name), (fields(rt, name), fields(delta.TABLE_TYPES, name))


def main():
    tables()
    for seed in range(int(sys.argv[1]) if len(sys.argv) > 1 else 4):
        sizes = one_game(seed)
        print('game %d: 12 mods, %d to %d functions replaced of %d' % (seed, min(sizes), max(sizes), FUNCS), flush=True)
    print('delta_test: ok')


if __name__ == '__main__':
    main()
