# SPDX-License-Identifier: GPL-3.0-or-later
"""Mod swap (build_options.json "mod_swap"): what Set up builds when mods come, change and go. main() runs with its slow steps (dump check,
lifter, compiler, linker) replaced by stand-ins that write small files and note that they ran; the lifter's side is tested by
recomp/tests/delta_test.py. Run: python game-build/release/tests/mod_swap_test.py"""
import json
import os
import struct
import sys
import tempfile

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
        return dict(s, exefs_patches=patches) if patches else s

    def collect_exefs_patches(self, game, bid, notes=None, rules=None):
        return [(n, n + '.ips', [(0, v.encode())]) for n, v in sorted(self.mods.items())], {}, []

    def collect_module_patches(self, game, exefs, notes=None):
        return {}

    def collect_mod_sites(self, game, bid, code=None, left_out=None):
        return []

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
            o.write('# none\n')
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


def flows(game):
    s = SetUp(game, {'mod_swap': True})
    assert s.run() == (['lift game', 'link'], None)
    s.mods = {'a': '1'}
    assert not s.current()[0]
    one = "game[('a', '1')]"
    assert s.run() == (['delta ' + one, 'dll'], s.dll())           # a mod: the DLL only
    assert s.live() == one and s.current()[0]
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
    os.remove(os.path.join(game, 'build', 'objcache.facts'))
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
    with open(os.path.join(game, 'build', 'objcache.facts'), 'a', encoding='utf-8') as o:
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


def main():
    with tempfile.TemporaryDirectory() as d:
        parts(d)
        game = os.path.join(d, 'game')
        os.makedirs(game)
        flows(game)
    print('mod_swap_test: ok')


if __name__ == '__main__':
    main()
