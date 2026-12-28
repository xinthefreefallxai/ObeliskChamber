# SPDX-License-Identifier: GPL-3.0-or-later
"""Mod swap (build_options.json "mod_swap"): what Set up builds when mods come, change and go. main() runs with its slow steps (dump check,
lifter, compiler, linker) replaced by stand-ins that write small files and note that they ran; the lifter's side is tested by
recomp/tests/delta_test.py. Run: python game-build/release/tests/mod_swap_test.py"""
import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import fefw_build as f  # noqa: E402

BID = f.FIRST_BUILD


def exe_file(path, time):
    """A PE32+ header with this link time, as much of one as exe_header reads."""
    head = bytearray(0x200)
    struct.pack_into('<I', head, 0x3c, 0x80)
    head[0x80:0x84] = b'PE\0\0'
    struct.pack_into('<I', head, 0x88, time)
    struct.pack_into('<H', head, 0x98, 0x20b)
    struct.pack_into('<I', head, 0x98 + 16, 0x1234)
    struct.pack_into('<I', head, 0x98 + 56, 0x5000)
    with open(path, 'wb') as out:
        out.write(head)


class SetUp:
    """Set up in a folder of its own. mods: {name: its bytes}; other: a mod that changes sdk; refuse: what the lifter says about the mods;
    fail: what the DLL's compiler says; gone: an antivirus takes the DLL; held: the exe can't be replaced."""

    def __init__(self, game, options):
        self.game, self.mods, self.other, self.refuse, self.fail, self.links = game, {}, False, None, None, 0
        self.ran, self.said, self.exefs, self.gone, self.held = [], None, os.path.join(game, 'dump'), False, False
        os.makedirs(self.exefs)
        self.sites = []
        self.options(options)
        for n in ('verify', 'pick_variant', 'tool_stamp', 'collect_exefs_patches', 'collect_module_patches', 'collect_mod_sites', 'apply_mod_patches',
                  'write_exefs', 'write_sites', 'compile_inputs', 'modules_to_keep', 'lift_keys', 'lift', 'lift_swap', 'compile_all', 'prune_objects',
                  'write_units', 'link', 'build_swap', 'layered_exefs', 'cross_file_jumps_on', 'progress', 'say'):
            assert hasattr(f, n), n
            setattr(f, n, getattr(self, n))
        f.ZIG = __file__

    def options(self, opts):
        with open(os.path.join(self.game, 'build_options.json'), 'w', encoding='utf-8') as out:
            json.dump(opts, out)

    # ---- the stand-ins
    def verify(self, exefs, base=None):
        return {'main_build_id': BID, 'sha256': {'main': 'x'}, 'version': 'test', 'files': {}}

    def pick_variant(self, want):
        return 'fma', ''

    def tool_stamp(self, variant, patches=None, sites=None):
        s = {'lifter': '1', 'tune': json.dumps(f.TUNE, sort_keys=True)}
        if sites:
            s['mod_sites'] = sites
        return dict(s, exefs_patches=patches) if patches else s

    def collect_exefs_patches(self, game, bid, notes=None, rules=None):
        return [(n, n + '.ips', [(0, v.encode())]) for n, v in sorted(self.mods.items())], {}, []

    def collect_module_patches(self, game, exefs, notes=None):
        return {}

    def collect_mod_sites(self, game, bid, code=None, left_out=None):
        return self.sites

    def layered_exefs(self, game):
        return False
    cross_file_jumps_on = layered_exefs

    def write_exefs(self, exefs, out):
        os.makedirs(out, exist_ok=True)
        with open(os.path.join(out, 'main'), 'w', encoding='utf-8') as o:
            o.write('game')

    def apply_mod_patches(self, exefs, plain, build, *rest):
        self.write_exefs(exefs, plain)
        with open(os.path.join(plain, 'main'), 'a', encoding='utf-8') as o:
            o.write(repr(sorted(self.mods.items())) if self.mods else '')
        ranges = os.path.join(build, 'plain_main.txt')
        with open(ranges, 'w', encoding='utf-8') as o:
            o.write('0 4\n')
        return sorted(self.mods), {}, {'main': ranges if self.mods else None, 'sdk': ranges if self.other else None}

    def write_sites(self, main, sites, build):
        path = os.path.join(build, 'main.sites')
        with open(path, 'w', encoding='utf-8') as o:
            for _, kind, pc in sites:
                o.write(f'{kind} 0x{pc:x}\n')
        return path

    def compile_inputs(self, runner, env, variant):
        return ['zig 1', 'flags']

    def modules_to_keep(self, build, cache, keys, shared):
        return {}

    def lift_keys(self, exefs, sites, plain_ranges=None, layout=None, entries=None, facts=False):
        return {m[0]: f.hashlib.sha256((self.text(exefs) + str(facts)).encode()).hexdigest() for m in f.MODULES}

    @staticmethod
    def text(exefs):
        with open(os.path.join(exefs, 'main'), encoding='utf-8') as i:
            return i.read()

    def lift(self, runner, exefs, gen, jobs, sites, *rest, kept=(), facts=None, facts_key=None):
        self.ran.append('lift ' + self.text(exefs))
        if facts:
            with open(facts, 'w', encoding='utf-8') as o:
                o.write(facts_key)
            f.write_json(facts + '.json', {'lift': facts_key, 'sha256': f.sha256(facts)})

    def lift_swap(self, runner, exefs, out, facts, *rest):
        self.ran.append('delta ' + self.text(exefs))
        assert os.path.isfile(facts)
        return self.refuse

    def compile_all(self, runner, gen, cache, jobs, env, variant, kept=None):
        return {}

    def prune_objects(self, *a):
        pass
    write_units = prune_objects

    def link(self, runner, objects, obj, game, env, variant, before_replace=None, before_retry=None):
        self.ran.append('link')
        self.links += 1
        os.makedirs(obj, exist_ok=True)
        new = os.path.join(obj, 'ObeliskChamber.exe')
        exe_file(new, self.links)
        before_replace(new)
        if self.held:
            raise PermissionError('the game is running')
        os.replace(new, os.path.join(game, 'ObeliskChamber.exe'))
        return os.path.join(game, 'ObeliskChamber.exe')

    def build_swap(self, runner, src, obj, exe, jobs, env, variant, before_retry=None):
        self.ran.append('dll')
        if self.fail:
            raise f.Fail(self.fail)
        os.makedirs(obj, exist_ok=True)
        with open(os.path.join(obj, 'mod_swap.dll'), 'w', encoding='utf-8') as o:
            o.write(repr((f.exe_header(exe), sorted(self.mods.items()))))
        if self.gone:
            os.remove(os.path.join(obj, 'mod_swap.dll'))
        return os.path.join(obj, 'mod_swap.dll')

    def progress(self, *a):
        pass

    def say(self, kind, *parts):
        self.said = (kind,) + parts

    # ---- and what the test asks
    def run(self, code=0):
        """Set up -> the steps that ran, and the DLL the game would load (its text)."""
        self.ran, self.said, argv = [], None, sys.argv
        sys.argv = ['fefw_build.py', '--exefs', self.exefs, '--game', self.game]
        try:
            assert f.main() == code, self.said
        finally:
            sys.argv = argv
        return self.ran, None if code else self.loaded()

    def loaded(self):
        try:
            with open(os.path.join(self.game, 'ObeliskChamber.swap'), encoding='utf-8') as i:
                name = i.read().splitlines()[-1]
        except FileNotFoundError:
            assert not os.path.exists(os.path.join(self.game, 'exefs', 'mod_swap.txt'))
            return None
        assert f.read_swap(os.path.join(self.game, 'exefs', 'mod_swap.txt')) == name
        with open(os.path.join(self.game, 'mod_swap', name), encoding='utf-8') as i:
            return i.read()

    def dll(self):
        return repr((f.exe_header(os.path.join(self.game, 'ObeliskChamber.exe')), sorted(self.mods.items())))

    def current(self):
        return f.check(self.game, 'fma')

    def live(self):
        return self.text(os.path.join(self.game, 'exefs'))


def renderer_flows(game):
    # A relink with all modules cached gets its record from units.json without lifting main.
    s = SetUp(game, {})
    s.sites = [('extra', 'inline', 0x100)]
    cache, _ = f.build_paths(game, BID)
    os.makedirs(cache)
    f.write_json(os.path.join(cache, 'units.json'), {'modules': {'main': {'renderer': 'verified'}}})
    kept = {name: [name + '.o'] for name, *_ in f.MODULES}
    with patch.object(f, 'modules_to_keep', return_value=kept), patch.object(f, 'renderer_unit') as unit:
        assert s.run() == (['link'], None)
        unit.assert_not_called()
    path = os.path.join(game, 'build', 'done.json')
    done = f.read_json(path)
    assert done.get('renderer') == 'verified' and s.current()[0]
    s.sites.clear()
    assert s.current()[0]  # unused extra sites are safe after verification
    # A verified renderer does not make a previously blocked patch current.
    f.write_json(path, dict(done, patch_blockers=[0x100]))
    assert not s.current()[0]
    del done['renderer']
    f.write_json(path, done)
    assert not s.current()[0]  # without the outcome we cannot take that shortcut

    # A conflicting site instead needs a fresh lift when the player removes the mod.
    s.sites = [('conflict', 'midhook', 0x200)]
    with patch.object(f, 'renderer_unit', side_effect=['mod hook', 'verified']) as unit:
        for outcome in ('mod hook', 'verified'):
            assert not s.current()[0]
            assert s.run() == (['lift game', 'link'], None)
            assert f.read_json(path)['renderer'] == outcome and s.current()[0]
            s.sites.clear()
        assert unit.call_count == 2


def flows(game):
    s = SetUp(game, {'mod_swap': True})
    assert s.run() == (['lift game', 'link'], None)
    path = os.path.join(game, 'build', 'done.json')
    done = f.read_json(path)
    assert done['renderer'] == 'verified'
    original = done['exe_sha256']
    done['exe_sha256'] = 'different'
    f.write_json(path, done)
    assert s.current() == (False, 'ObeliskChamber.exe does not match the last completed build')
    done['exe_sha256'] = original
    f.write_json(path, done)
    s.mods = {'a': '1'}
    assert not s.current()[0]
    one = "game[('a', '1')]"
    assert s.run() == (['delta ' + one, 'dll'], s.dll())           # a mod: the DLL only
    assert s.live() == one and s.current()[0]
    assert f.read_json(path)['renderer'] == 'verified'
    assert s.run() == ([], s.dll())                                # nothing changed
    first = s.loaded()
    s.mods = {'a': '2'}
    assert s.run()[0] == ["delta game[('a', '2')]", 'dll'] and s.loaded() == s.dll() != first
    s.mods = {'a': '1'}
    assert s.run() == ([], first)                                  # back to an earlier set: its DLL is still there

    # a DLL or .swap that is damaged or gone, and an exe that is another build's: --check sees it and Set up mends it
    dll = os.path.join(game, 'mod_swap', f.read_json(os.path.join(game, 'build', 'done.json'))['swap']['dll'])
    swap, bad = os.path.join(game, 'ObeliskChamber.swap'), (False, 'the code of the installed mods is missing or damaged (mod_swap)')
    with open(dll, 'a', encoding='utf-8') as o:
        o.write('x')
    assert s.current() == bad and s.run() == (['delta ' + one, 'dll'], first) and s.current()[0]
    os.remove(dll)
    assert s.current() == bad and s.run() == (['delta ' + one, 'dll'], first) and s.current()[0]
    for path in (swap, os.path.join(game, 'exefs', 'mod_swap.txt')):
        for text in (None, '', '# only this\n', 'other.dll\n'):
            os.remove(path)
            if text is not None:
                with open(path, 'w', encoding='utf-8') as o:
                    o.write(text)
            assert s.current() == bad and s.run() == ([], first) and s.current()[0], (path, text)

    # stopped after the first of the game's files changed: never current, also when the player goes back to the mods from before
    write_lifted_sites, s.mods = f.write_lifted_sites, {'a': '2'}
    f.write_lifted_sites = lambda *a: 1 / 0
    s.run(1)
    assert f.read_swap(swap) != f.read_swap(os.path.join(game, 'exefs', 'mod_swap.txt'))       # so the runtime doesn't start the game
    f.write_lifted_sites, s.mods = write_lifted_sites, {'a': '1'}
    assert s.current() == bad and s.run() == ([], first) and s.live() == one
    s.mods = {}
    assert s.run() == ([], None) and s.live() == 'game' and s.current()[0]        # no mods: the exe alone

    # what can't be swapped is built into the exe, and the mod's removal builds the exe without it
    s.mods, s.refuse = {'a': '9'}, 'no'
    nine = "game[('a', '9')]"
    assert s.run() == (['delta ' + nine, 'lift ' + nine, 'link'], None) and s.live() == nine and s.current()[0]
    assert os.listdir(os.path.join(game, 'mod_swap')) == []        # the DLLs of the exe before
    s.mods = {'a': '8'}                                            # another one: the unmodded game is not lifted first
    assert s.run()[0] == ["delta game[('a', '8')]", "lift game[('a', '8')]", 'link']
    with open(os.path.join(game, 'ObeliskChamber.swap'), 'w', encoding='utf-8') as o:
        o.write('x.dll')                                           # and a leftover .swap
    assert s.current() == bad
    s.mods, s.refuse = {}, None
    assert s.run() == (['lift game', 'link'], None)
    s.mods, s.other = {'a': '1'}, True                             # another module's code
    assert s.run() == (['lift ' + one, 'link'], None)
    s.other = False
    assert s.run() == (['delta ' + one, 'lift game', 'link', 'dll'], s.dll())

    # a DLL that can't be built (or that an antivirus takes at once): the mods go into the exe, with the one without them already linked or not
    s.mods, s.refuse = {'a': '9'}, 'no'
    s.run()
    for how in ('fail', 'gone'):
        s.mods, s.refuse = {'a': '3'}, None
        setattr(s, how, 'compiler')
        three = "game[('a', '3')]"
        assert s.run() == (['delta ' + three, 'lift game', 'link', 'dll', 'lift ' + three, 'link'], None)
        assert s.live() == three and s.current()[0]
        setattr(s, how, None)
        s.mods = {'a': '4'}
        assert s.run() == (["delta game[('a', '4')]", 'lift game', 'link', 'dll'], s.dll())
        setattr(s, how, 'compiler')
        s.mods = {'a': '5'}
        assert s.run() == (["delta game[('a', '5')]", 'dll', "lift game[('a', '5')]", 'link'], None) and s.current()[0]
        setattr(s, how, None)
    replace_retry, s.mods = f.replace_retry, {'a': '6'}

    def blocked(src, dst):
        if src.endswith('.dll'):
            raise PermissionError('held')
        replace_retry(src, dst)
    f.replace_retry = blocked                                      # the DLL is built but can't be put in place
    assert s.run() == (["delta game[('a', '6')]", 'lift game', 'link', 'dll', "lift game[('a', '6')]", 'link'], None) and s.current()[0]
    f.replace_retry = replace_retry

    # from mods in the exe to a DLL: the old build stays whole while its exe does, and is never started with the new exe
    note, exe, s.mods = os.path.join(game, 'exefs', 'mod_swap.txt'), os.path.join(game, 'ObeliskChamber.exe'), {'a': '3'}
    old, s.held = f.sha256(exe), True
    s.run(1)
    assert f.sha256(exe) == old and s.loaded() is None and s.live() == "game[('a', '6')]" and not s.current()[0]
    write_units, s.held, f.write_units = f.write_units, False, lambda *a: 1 / 0
    s.run(1)
    assert f.sha256(exe) != old and s.live() == "game[('a', '6')]" and f.read_swap(swap) and f.read_swap(note) is None and not s.current()[0]
    f.write_units = write_units
    assert s.run()[1] == s.dll() and s.current()[0]
    # and from one DLL to another's exe
    first, s.held = s.loaded(), True
    os.remove(f.build_paths(game, BID)[0] + '.facts')
    s.mods = {'a': '4'}
    s.run(1)
    assert s.loaded() == first and not s.current()[0]
    s.held, s.mods = False, {'a': '3'}
    assert s.run()[1] == s.dll()

    # taken from mod_swap/ before Set up is over: it says so, and the next one makes it again
    prune_swaps, s.mods = f.prune_swaps, {'a': '6'}

    def taken(game_, name, new_exe):
        os.remove(os.path.join(game, 'mod_swap', name))
        prune_swaps(game_, name, new_exe)
    f.prune_swaps = taken
    s.run(1)
    assert s.said[0] == 'error' and 'antivirus' in s.said[1] and '"mod_swap" to false' in s.said[1], s.said
    f.prune_swaps = prune_swaps
    assert s.current() == bad and s.run() == (["delta game[('a', '6')]", 'dll'], s.dll()) and s.current()[0]

    # the launcher's Rebuild (no done.json): a new DLL too, also for an exe that comes out the same
    os.remove(os.path.join(game, 'build', 'done.json'))
    s.links -= 1
    assert s.run() == (["delta game[('a', '6')]", 'lift game', 'link', 'dll'], s.dll())

    # an exe that is not the one Set up made
    exe_file(os.path.join(game, 'ObeliskChamber.exe'), 99)
    s.mods = {'a': '3'}
    assert s.current() == bad and s.run() == (["delta game[('a', '3')]", 'lift game', 'link', 'dll'], s.dll())
    with open(f.build_paths(game, BID)[0] + '.facts', 'a', encoding='utf-8') as o:
        o.write('x')                                               # damaged facts
    s.mods = {'a': '5'}
    assert s.run()[0] == ['lift game', "delta game[('a', '5')]", 'link', 'dll']

    # the DLLs kept: the newest ones
    for i in range(10, 10 + f.SWAPS_KEPT + 3):
        s.mods = {'a': str(i)}
        s.run()
    assert len(os.listdir(os.path.join(game, 'mod_swap'))) == f.SWAPS_KEPT and s.loaded() == s.dll()

    # the option off: the mods go into the exe, and no DLL is loaded
    s.options({})
    assert not s.current()[0]
    ran, dll = s.run()
    assert ran == ['lift ' + s.live(), 'link'] and dll is None and s.current()[0]
    assert 'swap' not in f.read_json(os.path.join(game, 'build', 'done.json'))


def parts(d):
    exe = os.path.join(d, 'x.exe')
    exe_file(exe, 7)
    assert f.exe_header(exe) == (7, 0x5000, 0x1234)
    with open(exe, 'wb') as o:
        o.write(bytes(0x200))
    try:
        f.exe_header(exe)
        raise AssertionError('not a PE file')
    except f.Fail:
        pass
    # a file of the DLL that fails to compile is compiled once more, alone
    src, exe = os.path.join(d, 'src'), os.path.join(d, 'x.exe')
    os.makedirs(src)
    exe_file(exe, 1)
    for n in 'abc':
        open(os.path.join(src, n + '.cpp'), 'w').close()

    class Compiler:
        def __init__(self, fails):
            self.fails, self.ran = fails, []

        def run(self, cmd, **kw):
            out = os.path.basename(cmd[cmd.index('-o') + 1])
            self.ran.append(out)
            if out == 'mod_swap.dll':
                self.linked = [os.path.basename(x) for x in cmd if x.endswith('.o')]
            return (1, 'crashed') if out == 'b.o' and self.ran.count(out) <= self.fails else (0, '')
    c = Compiler(1)
    f.build_swap(c, src, os.path.join(d, 'obj'), exe, 3, {}, 'fma')
    assert sorted(c.ran[:3]) == ['a.o', 'b.o', 'c.o'] and c.ran[3:] == ['b.o', 'mod_swap.dll'] and c.linked == ['a.o', 'b.o', 'c.o']
    try:
        f.build_swap(Compiler(2), src, os.path.join(d, 'obj'), exe, 3, {}, 'fma')
        raise AssertionError('compiled')
    except f.Fail as e:
        assert 'b.cpp' in str(e)
    assert f.swap_blocked({'main': 'p', 'sdk': None}, {}, {}) is None
    assert 'sdk' in f.swap_blocked({'main': 'p', 'sdk': 'p'}, {}, {})
    assert 'rtld' in f.swap_blocked({}, {'rtld': 'p'}, {})
    assert f.swap_blocked({'main': 'p'}, {}, {'main': 1})


def release_path(root, checker, sdk):
    """Lift synthetic functions, then record the real builder's compile, archive, link and delta commands."""
    from nxrecomp.program import lift_function
    from nxrecomp.delta import table

    build = f.MAIN_BUILD
    gen, main, sites = root / 'lift', root / 'input', root / 'main.sites'
    folder = gen / 'main'
    folder.mkdir(parents=True)
    data = bytearray(struct.pack('<I', 0xd503201f) * 1024)
    layout = [(0x100, 0x128), (0x300, 0x1a4), (0x500, 0x3d8), (0x900, 8), (0xa00, 8), (0xb00, 8)]
    for start, size in layout:
        struct.pack_into('<I', data, start + size - 4, 0xd65f03c0)
    functions = [(a, n, f.hashlib.sha256(data[a:a+n]).hexdigest()) for a, n in layout]
    calls = checker.required(functions)
    sites.write_text(''.join(f'{k} 0x{pc:x}\n' for k, pc in calls))
    main.write_bytes(b'NSO0' + bytes(60) + bytes.fromhex(build))
    image = checker.Image('main', checker.BASE, bytes(data), (0, len(data)))
    env = checker.Env(image, full=False)
    checker.load_sites(sites, env)
    env.ends = {checker.BASE + a: checker.BASE + a + n for a, n in layout}
    env.starts = sorted(env.ends)
    for pc in env.sites['midhook']:
        env.ends[pc] = env.extent(pc)
    env.starts = sorted(env.ends)
    body = '\n'.join(lift_function(env, pc)[0] for pc in env.starts)
    (folder / 'module_main.cpp').write_text('\n'.join(f'{{ 0x{pc:x}ULL, f_{pc:x} }}' for pc in env.starts))
    with patch.dict(checker.BUILDS, {build: functions}), patch.dict(f.TUNE, main_shards=1), \
            patch.object(checker.Image, 'from_nso', return_value=image):
        unit = folder / 'renderer_hooks.cpp'
        (folder / 'c_000.cpp').write_text(body.replace('nx_site_inline', 'omitted', 1))
        assert f.renderer_unit(main, sites, folder) == 'missing hook'
        assert 'missing hook' in unit.read_text() and 'ULL' not in unit.read_text()
        (folder / 'c_000.cpp').write_text(body)
        assert f.renderer_unit(main, sites, folder) == 'verified'
        assert checker.release_record(build, calls, '') in unit.read_text()

    commands, archived = [], []
    swap = root / 'swap'
    address = checker.BASE + 4

    class Runner:
        def run(self, cmd, **kw):
            commands.append(cmd)
            if '--lift-one' in cmd:
                (swap / 'swap_table.cpp').write_text(table(0, [address], [], []))
            elif cmd[1] == 'ar':
                for path in Path(cmd[-1][1:]).read_text(encoding='utf-8').splitlines():
                    if 'renderer_hooks.' in path:
                        archived.append((cmd[3], path))
            elif '-c' in cmd:
                Path(cmd[cmd.index('-o') + 1]).write_bytes(b'object')
            elif '-o' in cmd:
                exe_file(cmd[cmd.index('-o') + 1], 1)
            return 0, 'zig'

    runner = Runner()
    kept = {name: [] for name, *_ in f.MODULES if name != 'main'}
    objects = f.compile_all(runner, str(gen), str(root / 'cache'), 1, {}, 'fma', kept)
    f.link(runner, objects, str(root / 'obj'), str(root), {}, 'fma')
    compile_record, = [cmd for cmd in commands if str(unit) in cmd]
    assert any(arg == '-I' and compile_record[i+1] == f.SDK for i, arg in enumerate(compile_record))
    link, = [cmd for cmd in commands if str(sdk / 'fefw_stub.cpp') in cmd]
    assert link.count('-DFEFW_RENDERER_RECORD=fefw_renderer_' + build) == 1
    assert link.count(str(root / 'obj/fefw_main.a')) == 1
    record, = [obj for obj in objects['main'] if Path(obj).name.startswith('renderer_hooks.')]
    assert archived == [(str(root / 'obj/fefw_main.a'), '"' + Path(record).as_posix() + '"')]

    def delta():
        return f.lift_swap(runner, str(root), str(swap), 'facts', str(sites), {}, None, {})
    assert delta() is None
    address = checker.BASE + checker.BUILDS[build][0][0] + 4
    assert 'verified renderer function' in delta()


def renderer(d, build):
    """A cached main has to keep the same hook object. Swaps may reuse only unaffected functions."""
    f.select_build(build)
    checker = f.renderer_checker()
    from nxrecomp.delta import table
    functions = checker.BUILDS[f.MAIN_BUILD]
    calls = checker.required(functions)
    folder = Path(d) / 'main'
    folder.mkdir(parents=True)
    sdk = Path(__file__).resolve().parents[2] / 'fefw/src'
    fake_sdk = Path(d) / 'sdk'
    for name in ('common', 'decompress'):
        (fake_sdk / 'zstd' / name).mkdir(parents=True)
    (fake_sdk / 'fefw_rt_api.h').write_bytes((sdk / 'fefw_rt_api.h').read_bytes())
    (fake_sdk / 'fefw_rt.lib').touch()
    with patch.object(f, 'SDK', str(fake_sdk)):
        stamp = f.tool_stamp('fma')
        assert stamp['renderer'] == [f.sha256(f.HOOK_CHECK), f.RENDERER_RECORD_VERSION]
        keys = f.lift_keys(d, 'sites')
        with patch.object(f, '__file__', __file__):
            assert f.tool_stamp('fma') == stamp
            assert f.lift_keys(d, 'sites')['main'] != keys['main']
        release_path(Path(d), checker, fake_sdk)

    def swap(addr):
        (folder / 'swap_table.cpp').write_text(table(0, [addr], [], []))
        return checker.swap_changes_renderer(f.MAIN_BUILD, folder)
    assert not swap(checker.BASE + 4)
    for offset, length, _ in functions:
        assert swap(checker.BASE + offset)
        assert swap(checker.BASE + offset + length - 4)
    assert not swap(checker.BASE + 4)
    (folder / 'swap_000.cpp').write_text('static void fi_%x(Ctx *c) {}' % calls[0][1])
    assert checker.swap_changes_renderer(f.MAIN_BUILD, folder)
    for source in folder.glob('*.cpp'):
        source.unlink()

    def obj(name, data):
        path = folder / ('%s.key.%s.o' % (name, f.hashlib.sha256(data).hexdigest()[:12]))
        path.write_bytes(data)
        return str(path)
    keys, shared = {'main': 'lift'}, ['compiler']
    objects = {'main': [obj('c_000', b'code'), obj('renderer_hooks', b'proof')]}
    f.write_units(d, keys, shared, objects, 'verified')
    assert f.kept_objects(d, keys, shared) == objects
    assert not f.kept_objects(d, {'main': 'changed'}, shared)
    manifest = os.path.join(d, 'units.json')
    rec = f.read_json(manifest)
    rec['modules']['main']['renderer'] = 'mod hook'
    f.write_json(manifest, rec)
    assert not f.kept_objects(d, keys, shared)
    rec['modules']['main']['renderer'] = 'verified'
    rec['modules']['main']['objects'][1] = os.path.basename(obj('renderer_hooks', b'old'))
    f.write_json(manifest, rec)
    assert not f.kept_objects(d, keys, shared)
    f.write_units(d, keys, shared, objects, 'verified')
    Path(objects['main'][1]).write_bytes(b'damaged')
    assert not f.kept_objects(d, keys, shared)
    f.select_build(f.FIRST_BUILD)


def stub(d, compiler):
    sdk = Path(__file__).resolve().parents[2] / 'fefw/src'
    checker = f.renderer_checker()
    for build in checker.BUILDS:
        exe = Path(d) / 'stub.exe'
        cmd = [compiler, '-std=c++17', '-I', sdk, '-DFEFW_BUILD_' + build, sdk / 'fefw_stub.cpp',
               Path(__file__).with_name('renderer_stub_test.cpp'), '-o', exe]
        if os.name == 'nt':
            cmd.append('-static')
        unit = Path(d) / 'record.cpp'
        unit.write_text(checker.release_record(build, checker.required(checker.BUILDS[build]), ''))
        obj, lib = unit.with_suffix('.o'), Path(d) / 'fefw_main.a'
        ar = Path(compiler).with_name('llvm-ar.exe') if os.name == 'nt' else 'ar'
        subprocess.run([compiler, '-std=c++17', '-I', sdk, '-c', unit, '-o', obj], check=True)
        subprocess.run([ar, 'rcs', lib, obj], check=True)
        cmd += ['-DFEFW_RENDERER_RECORD=fefw_renderer_' + build, lib]
        subprocess.run(cmd, check=True)
        subprocess.run([exe], check=True)


def main():
    with tempfile.TemporaryDirectory() as d:
        if len(sys.argv) == 2:
            stub(d, sys.argv[1])
        else:
            print('SKIP release stub link test (pass a C++ compiler to run it)')
        for build in f.renderer_checker().BUILDS:
            renderer(os.path.join(d, build), build)
        parts(d)
        global BID
        for BID in f.renderer_checker().BUILDS:
            renderer_flows(os.path.join(d, 'records-' + BID))
            with patch.object(f, 'renderer_unit', return_value='verified') as unit:
                game = os.path.join(d, 'game-' + BID)
                os.makedirs(game)
                flows(game)
                assert unit.called
    print('mod_swap_test: ok')


if __name__ == '__main__':
    main()
