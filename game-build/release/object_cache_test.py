# SPDX-License-Identifier: GPL-3.0-or-later
# Ported from fefw-recomp #208 (metrist38).
"""compile_all's object cache: which units a later build compiles again. Run: python game-build/release/object_cache_test.py"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fefw_build as f  # noqa: E402


class FakeZig:
    """Stands in for Runner: `zig version` answers self.version, a compile writes an object that depends on its source."""

    def __init__(self):
        self.version, self.compiled = '1.0', []

    def run(self, cmd, env=None, cwd=None, on_line=None):
        if cmd[1] == 'version':
            return 0, self.version
        src, out = cmd[cmd.index('-c') + 1], cmd[cmd.index('-o') + 1]
        with open(src, 'rb') as i, open(out, 'wb') as o:
            o.write(b'object of ' + i.read())
        self.compiled.append(os.path.relpath(src, os.path.dirname(os.path.dirname(src))).replace('\\', '/'))
        return 0, ''


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8') as out:
        out.write(text)


def main():
    f.say = lambda *a: None                                              # the launcher's progress lines
    names = [m[0] for m in f.MODULES]
    every = sorted('%s/%s.cpp' % (n, u) for n in names for u in ('c_000', 'module_%s' % n))
    with tempfile.TemporaryDirectory() as d:
        gen, cache = os.path.join(d, 'lift'), os.path.join(d, 'objcache')
        f.RECOMP = os.path.join(d, 'recomp')
        header = os.path.join(f.RECOMP, 'include', 'nxrecomp', 'cxx.h')
        write(header, 'shared')
        for n in names:
            write(os.path.join(gen, n, '.lifted'), 'ok\n')
            write(os.path.join(gen, n, 'funcs.h'), 'funcs of ' + n)
            for u in ('c_000', 'module_%s' % n):
                write(os.path.join(gen, n, u + '.cpp'), '%s %s' % (n, u))
        f.SDK = os.path.join(d, 'sdk')
        write(os.path.join(f.SDK, 'fefw_rt_api.h'), 'record layout')
        write(os.path.join(gen, 'main', 'renderer_hooks.cpp'), 'record')
        every.append('main/renderer_hooks.cpp')
        every.sort()
        zig = FakeZig()

        def build(variant='fma'):
            """compile_all and the pruning after a link -> (the units compiled, the objects)."""
            zig.compiled = []
            objects = f.compile_all(zig, gen, cache, 2, {}, variant)
            f.prune_objects(cache, objects)
            paths = sorted(p for ps in objects.values() for p in ps)
            assert len(paths) == len(every) and all(os.path.isfile(p) for p in paths)
            assert paths == sorted(os.path.join(cache, n, x) for n in names for x in os.listdir(os.path.join(cache, n)))
            return sorted(zig.compiled), objects

        compiled, first = build()
        assert compiled == every
        compiled, again = build()
        assert compiled == [] and {n: sorted(p) for n, p in again.items()} == {n: sorted(p) for n, p in first.items()}

        write(os.path.join(gen, 'main', 'c_000.cpp'), 'changed')
        assert build()[0] == ['main/c_000.cpp']
        write(os.path.join(gen, 'sdk', 'funcs.h'), 'changed')            # a module's header: that module
        assert build()[0] == ['sdk/c_000.cpp', 'sdk/module_sdk.cpp']
        write(header, 'changed')                                         # a shared header: everything
        assert build()[0] == every
        zig.version = '1.1'
        assert build()[0] == every
        assert build('compat')[0] == every                               # other flags

        objects = build()[1]
        with open(next(p for p in objects['rtld'] if 'module_rtld' in p), 'wb'):
            pass                                                         # an object a power loss left empty
        write(os.path.join(cache, 'main', 'c_000.0.o.tmp'), 'half')      # a stopped build's leftover
        assert build()[0] == ['rtld/module_rtld.cpp']

        # units.json: a later build neither lifts nor compiles the modules with the same lifter inputs and compile inputs
        exefs = os.path.join(d, 'exefs')
        for _, nso, _, _, _ in f.MODULES:
            write(os.path.join(exefs, nso), 'NSO0' + 'h' * 0x3c + 'build id'.ljust(0x20) + 'code of ' + nso)
        sites = os.path.join(d, 'main.sites')
        write(sites, 'inline 7100000000\n')
        write(os.path.join(f.RECOMP, 'nxrecomp', 'program.py'), 'lifter')
        objects = build()[1]
        shared = f.compile_inputs(zig, {}, 'fma')
        keys = f.lift_keys(exefs, sites)
        assert sorted(keys) == sorted(names) and len(set(keys.values())) == len(names)
        assert f.kept_objects(cache, keys, shared) == {}                 # no record yet
        f.write_units(cache, keys, shared, objects, 'verified')

        def same(a, b):
            return {n: sorted(p) for n, p in a.items()} == {n: sorted(p) for n, p in b.items()}

        def kept(*args):
            """The modules a build with these lifter inputs would leave as they are."""
            return sorted(f.kept_objects(cache, f.lift_keys(exefs, sites, *args), shared))

        def without(*gone):
            return sorted(set(names) - set(gone))

        assert same(f.kept_objects(cache, keys, shared), objects) and f.lift_keys(exefs, sites) == keys
        write(sites, 'inline 7100000004\n')                              # a mod's site: main
        assert kept() == without('main')

        # that build: lift and compile_all leave the others alone, and link still gets every object
        some = f.kept_objects(cache, f.lift_keys(exefs, sites), shared)
        lifted = []

        class FakeLifter:
            def run(self, cmd, cwd=None, idle=None, priority=None, on_line=None):
                assert priority == f.NORMAL                      # below normal, a busy PC starves the lift
                args = json.loads(cmd[-1])
                name = args[args.index('--name') + 1]
                lifted.append(name)
                for u in ('c_000', 'module_%s' % name, 'renderer_hooks'):
                    write(os.path.join(args[2], u + '.cpp'), '%s %s with a mod' % (name, u))
                write(os.path.join(args[2], 'funcs.h'), 'funcs of ' + name)
                return 0, ''

        gen2 = os.path.join(d, 'lift2')                                  # the generated sources are deleted after each build
        f.lift(FakeLifter(), exefs, gen2, 2, sites, kept=some)
        assert lifted == ['main'] and os.listdir(gen2) == ['main']
        zig.compiled = []
        modded = f.compile_all(zig, gen2, cache, 2, {}, 'fma', some)
        assert sorted(zig.compiled) == ['main/c_000.cpp', 'main/module_main.cpp', 'main/renderer_hooks.cpp']
        assert same({n: modded[n] for n in without('main')}, {n: objects[n] for n in without('main')})
        assert len(modded['main']) == 3 and not set(modded['main']) & set(objects['main'])
        f.prune_objects(cache, modded)
        assert all(os.path.isfile(p) for ps in modded.values() for p in ps)
        f.write_units(cache, f.lift_keys(exefs, sites), shared, modded, 'verified')
        assert kept() == sorted(names)                                   # the next build only links
        write(sites, 'inline 7100000000\n')                              # the mod removed: main again
        assert kept() == without('main')
        objects = build()[1]
        f.write_units(cache, keys, shared, objects, 'verified')
        assert kept() == sorted(names)

        plain = open(os.path.join(exefs, 'sdk'), encoding='utf-8').read()
        write(os.path.join(exefs, 'sdk'), plain + ' patched')            # a patched NSO: that module
        assert kept() == without('sdk')
        write(os.path.join(exefs, 'sdk'), plain)
        ranges = os.path.join(d, 'plain.txt')
        write(ranges, '0 4\n')                                           # mod code lifted from patched ranges: that module
        assert kept({'main': ranges}) == without('main') and kept({'subsdk1': ranges}) == without('subsdk1')
        assert kept({}, None, {'subsdk0': ranges}) == without('subsdk0')
        code = open(os.path.join(exefs, 'main'), encoding='utf-8').read()
        write(os.path.join(exefs, 'main'), code.replace('build id', 'build 02'))     # another build of main: every module
        assert kept() == []
        write(os.path.join(exefs, 'main'), code)
        write(os.path.join(f.RECOMP, 'nxrecomp', 'program.py'), 'lifter 2')          # another lifter: every module
        assert kept() == []
        write(os.path.join(f.RECOMP, 'nxrecomp', 'program.py'), 'lifter')
        os.environ['NXRECOMP_OPT'] = 'flags'
        assert kept() == []
        del os.environ['NXRECOMP_OPT']
        assert kept() == sorted(names)
        zig.version = '1.2'                                              # another compiler or other flags: every module
        assert f.kept_objects(cache, keys, f.compile_inputs(zig, {}, 'fma')) == {}
        zig.version = '1.1'
        assert f.kept_objects(cache, keys, f.compile_inputs(zig, {}, 'compat')) == {}

        # a build that is to lift everything keeps nothing, and neither does the next one if it is paused or fails
        units = os.path.join(cache, 'units.json')
        done = os.path.join(d, 'done.json')
        write(done, '{}')
        assert same(f.modules_to_keep(d, cache, keys, shared), objects)
        os.environ['FEFW_BUILD_ALWAYS_LIFT'] = '0'
        assert same(f.modules_to_keep(d, cache, keys, shared), objects)
        os.environ['FEFW_BUILD_ALWAYS_LIFT'] = '1'
        assert f.modules_to_keep(d, cache, keys, shared) == {} and not os.path.exists(units)
        del os.environ['FEFW_BUILD_ALWAYS_LIFT']
        assert f.modules_to_keep(d, cache, keys, shared) == {}
        f.write_units(cache, keys, shared, objects, 'verified')                      # a finished build records them again
        os.remove(done)                                                  # the launcher's Rebuild
        assert f.modules_to_keep(d, cache, keys, shared) == {} and not os.path.exists(units)
        write(done, '{}')                                                # paused: the launcher puts it back
        assert f.modules_to_keep(d, cache, keys, shared) == {}
        f.write_units(cache, keys, shared, objects, 'verified')

        os.remove(objects['subsdk1'][0])                                 # an object gone, another damaged: those modules
        with open(objects['rtld'][0], 'ab') as o:
            o.write(b'x')
        assert kept() == without('subsdk1', 'rtld')
        f.write_json(os.path.join(cache, 'units.json'), {'format': 1, 'lift': 'x', 'shared': shared, 'objects': {}})
        assert kept() == []                                              # an earlier release's record
    print('ok')


if __name__ == '__main__':
    main()
