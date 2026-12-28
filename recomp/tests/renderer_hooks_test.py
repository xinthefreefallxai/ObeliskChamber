# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the renderer lift inventory with synthetic functions, without a game dump."""
import hashlib
import re
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from io import BytesIO, TextIOWrapper
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'game-build/scripts'))
import check_renderer_hooks as hooks
from nxrecomp.program import lift_function


def port_sites(build):
    """Stock sites shared with the port. Mods and developer probes supply their own extra sites."""
    game = ROOT / 'runtime/games/ObeliskChamber'
    tables = (game / 'ObeliskChamber_build.cpp').read_text(encoding='utf-8')
    before, table = tables.split(f'.build_id = "{build}"', 1)
    version = before.rsplit('.version = "', 1)[1].split('"', 1)[0]
    table = table.split('\n};', 1)[0]
    fields = dict(re.findall(r'\.(k\w+)\s*=\s*(0x[\da-fA-F]+|\{[^{}]*\})', table))
    sites = set()

    def add(names, kind='inline', delta=0):
        for name in names.split():
            for offset in re.findall(r'0x[\da-fA-F]+', fields['k' + name]):
                sites.add((kind, hooks.BASE + int(offset, 16) + delta))

    # Play and mods share the present wrapper. Frame and play share the gameplay store.
    source = (game / 'ObeliskChamber_game.cpp').read_text(encoding='utf-8')
    present = re.search(r'kPresentWrapper\s*=\s*(0x[\da-fA-F]+)', source)
    sites.add(('entryhook', hooks.BASE + int(present[1], 16)))
    add('GameplayTargetStore StepChoice CursorStepX CursorStepY MovieSelect MovieCount')
    add('SiteOffs')  # real step
    add('MovkOffs', delta=4)
    add('ClothPhase ClothBlend ClothDamp ClothWind ClothPull Illusion LookAt MapAngle MapHeight MapTimer '
        'Substeps MarqueeSpeed MarqueeDelay MarqueeLerp TurnRelease TurnAngle StoreGameplay StoreMenuA StoreMenuB SpinePose')
    add('QuakeStart QuakeEnd', 'midhook')  # the second site supplies the continuation for fn_lookup
    add('TextStep', 'entryhook')
    add('CameraUpdate ProjSet PictureCalc Scissor MarkersS1 MarkerS2 EdgeMarker SpotCull SpotCull2 RouteXTests '
        'RouteBounds FxOrtho FxScissor1 FxScissor2 FxEnd StatGraph DotsStart DotsEnd LinesStart LinesEnd MovieTarget '
        'MinimapNdc GmapFxTests GmapFxRestore UnitInfoGate CullArea PopupBox SpotInfoBounds SpotInfoFade HudSetup '
        'HudBuilt HudCalc HudLayoutDtor HelpBalloon HelpCursor MouseClamp SliceCalcEnd SliceDraw')
    add('MovieDraw', 'midhook')
    add('HubRadius CrowdBudget ModelLimit AtPad AtMouse AtReturn Combat Shared Demo')

    # The port retains Window::Calculate and two EmblemWeave npc_log sites for compatibility.
    add('WindowCalc')
    npc, show = {'131072': (0x1041d7c, 0xd039e0), '1.2.0': (0x1049afc, 0xd0a720)}[version]
    sites.add(('inline', hooks.BASE + npc))
    sites.add(('entryhook', hooks.BASE + show))
    return sites


class RendererHooks(unittest.TestCase):
    def test_mod_continuations(self):
        # Lift a small loop. The branch from its continuation discovers a shorter
        # entry that ends at the mod's midhook. Another mod shares an inline PC.
        base = hooks.BASE
        data = bytearray(struct.pack('<I', 0xd503201f) * 1024)
        layout = [(0x100, 0x128), (0x300, 0x1a4), (0x500, 0x3d8), (0x900, 8), (0xa00, 8), (0xb00, 8)]
        for start, size in layout:
            struct.pack_into('<I', data, start + size - 4, 0xd65f03c0)
        head, branch = 0x144, 0x1e0
        struct.pack_into('<I', data, branch, 0x54000000 | ((((head - branch) // 4) & 0x7ffff) << 5))
        functions = [(a, n, hashlib.sha256(data[a:a+n]).hexdigest()) for a, n in layout]
        calls = hooks.required(functions)
        own = ''.join(f'{k} 0x{a:x}\n' for k, a in calls)
        with tempfile.TemporaryDirectory() as d:
            sites = Path(d) / 'main.sites'

            def lift(text):
                env = hooks.Env(hooks.Image('main', base, bytes(data), (0, len(data))), full=False)
                sites.write_text(text, encoding='utf-8')
                hooks.load_sites(sites, env)
                env.ends = {base+a: base+a+n for a, n in layout}
                env.starts = sorted(env.ends)
                for a in env.sites['midhook']:
                    env.ends[a] = env.extent(a)
                env.starts = sorted(env.ends)
                bodies = {pc: lift_function(env, pc)[0] for pc in env.starts}
                for pc in env.wanted.keys() - bodies.keys():
                    bodies[pc] = lift_function(env, pc)[0]
                module = '\n'.join(f'{{ 0x{pc:x}ULL, f_{pc:x} }}' for pc in bodies)
                return env, [('main', '\n'.join(bodies.values()))], module

            for kind, off in [('midhook', 0x1d0), ('midhook', 0x1c8), ('inline', 0x49c),
                              ('inline', 0x104), ('entryhook', 0x100)]:
                env, shards, module = lift(own + hooks.MOD_SITES_MARK + f'\n{kind} 0x{base+off:x} # 雪mod/exefs/site:1\n')
                name = 'nx_hook_entry' if kind == 'entryhook' else 'nx_site_' + kind
                self.assertIn(f'{name}(c, 0x{base+off:x}ULL)', shards[0][1])
                if kind == 'midhook':
                    self.assertIn(base + head, env.wanted)
                self.assertEqual((calls, ''), hooks.inventory(env, functions, sites, shards, module))
                broken = [('main', shards[0][1].replace('nx_site_inline', 'omitted', 1))]
                log = TextIOWrapper(BytesIO(), encoding='cp1252', write_through=True)
                with redirect_stdout(log):
                    conflict = off == 0x100 and kind != 'inline'
                    reason = 'mod site conflict' if conflict else 'missing hook'
                    self.assertEqual(([], reason), hooks.inventory(env, functions, sites, broken, module))
                    self.assertEqual(([], 'missing hook'), hooks.inventory(env, functions, sites, shards, ''))
                self.assertEqual(conflict, b'mod/exefs/site:1' in log.buffer.getvalue())
                self.assertIn(hex(base + 0x100).encode(), log.buffer.getvalue())
            for text in ['', own]:
                env, shards, module = lift(text)
                broken = [('main', shards[0][1].replace('nx_site_inline', 'omitted', 1))]
                self.assertEqual(([], 'missing hook'), hooks.inventory(env, functions, sites, broken, module))

    def test_failed_record_and_wrong_build(self):
        build = next(iter(hooks.BUILDS))
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / 'main'
            path.write_bytes(b'NSO0' + bytes(80))
            with self.assertRaisesRegex(ValueError, 'build ID'):
                hooks.verify(path, build, path, path.parent, 1)
            with patch.object(hooks, 'verify', return_value=([], 'function changed')):
                hooks.generate(path, build, path, path.parent, 1, path)
            self.assertIn(f'set_emitted_hooks("{build}", {{}}, "function changed")', path.read_text())

    def test_build_lists(self):
        for build, functions in hooks.BUILDS.items():
            path = ROOT / 'recomp/games/fefw/builds' / build / 'main.sites'
            rows = [line.split('#')[0].split() for line in path.read_text(encoding='utf-8').splitlines()]
            expected = port_sites(build) | set(hooks.required(functions))
            actual = [(row[0], int(row[1], 16)) for row in rows if row]
            with self.subTest(build=build):
                self.assertCountEqual([f'{kind} {pc:#x}' for kind, pc in expected],
                                      [f'{kind} {pc:#x}' for kind, pc in actual])

    def test_full_function_after_patches(self):
        data = struct.pack('<4I', 1, 2, 3, 4)
        fn = [(0, len(data), hashlib.sha256(data).hexdigest())]
        words = {hooks.BASE + i * 4: i + 1 for i in range(4)}
        self.assertTrue(hooks.checked_input(fn, words.get))
        words[hooks.BASE + 12] = 5
        self.assertFalse(hooks.checked_input(fn, words.get))
        self.assertFalse(hooks.checked_input([(0, 12, fn[0][2])], words.get))

    def test_emission(self):
        for functions in hooks.BUILDS.values():
            sites = hooks.required(functions)
            roots = [hooks.BASE + offset for offset, _, _ in functions]
            earlier = roots[1] + 4
            entries = roots + [earlier, sites[4][1], sites[5][1]]
            module = '\n'.join(f'{{ 0x{pc:x}ULL, f_{pc:x} }}' for pc in entries)
            calls = [f'nx_site_{kind}(c, 0x{pc:x}ULL);' for kind, pc in sites]

            def body(pc, lines, prefix='f'):
                return f'void {prefix}_{pc:x}(Ctx *c) {{\n  c->fn = 0x{pc:x}ULL;\n' + '\n'.join(lines) + '\n}'

            main = '\n'.join(body(pc, lines) for pc, lines in zip(entries, [
                calls[:4], calls[4:5], calls[5:6], calls[6:], [], [], calls[4:5], [], []]))
            copy = body(roots[0], calls[:4], 'fi')

            def verify(text=main, static=copy, table=module):
                return hooks.emitted(functions, [('one', text), ('two', static)], table)

            self.assertCountEqual(sites, verify())
            for call in calls:
                with self.assertRaises(ValueError):
                    verify(main.replace(call, '', 1))   # intact table, even when a copy still has the call
            with self.assertRaises(ValueError):
                verify(static=copy.replace(calls[1], ''))
            with self.assertRaises(ValueError):
                verify(main.replace('nx_site_inline', 'nx_site_midhook', 1))
            with self.assertRaises(ValueError):
                verify(main.replace(calls[4], 'native(c);'))
            with self.assertRaises(ValueError):
                verify(main.replace(body(earlier, calls[4:5]), body(earlier, [])))
            with self.assertRaises(ValueError):
                verify(main.replace(body(entries[-1], []), body(entries[-1], calls[5:6])))
            with self.assertRaises(ValueError):
                verify(table=module.splitlines()[0])
            with self.assertRaises(ValueError):
                verify(main.replace(calls[0], calls[0] + ' guest_unimpl();'))


if __name__ == '__main__':
    unittest.main()
