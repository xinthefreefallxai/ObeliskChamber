# SPDX-License-Identifier: GPL-3.0-or-later
"""Windows setup under Wine. These command and cache tests require no dump or Zig."""
import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location('fefw_build', Path(__file__).resolve().parents[1] / 'fefw_build.py')
fb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fb)


class Proton(unittest.TestCase):
    def setUp(self):
        patcher = patch.multiple(fb, WINE=True, LINUX_TARGET=False, ZIG_TARGET='x86_64-windows-gnu')
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_compiler(self):
        for variant, features in [('compat', ['-msse4.2', '-mpopcnt']), ('fma', ['-mfma'])]:
            flags = fb.cxxflags(variant)
            cmd = fb.compiler('c++', flags)
            self.assertEqual(cmd[:2], [fb.ZIG, 'clang'])
            self.assertIn('-ffp-contract=off', cmd)
            self.assertIn('-mcx16', cmd)
            self.assertIn('-O2', cmd)
            self.assertEqual('-mfma' in cmd, variant == 'fma')
            self.assertTrue(all(f in cmd for f in features))
            self.assertFalse(any(f.startswith('-mcpu=') for f in cmd))
            with patch.object(fb, 'WINE', False):
                self.assertEqual(fb.compiler('c++', flags), [fb.ZIG, 'c++'] + flags)
        c = fb.compiler('cc', ['-mcpu=x86_64_v3+cx16+popcnt'])
        self.assertIn('-march=x86-64-v3', c)
        self.assertFalse(any('libcxx' in f or '_LIBCPP' in f for f in c))

    def test_link(self):
        with tempfile.TemporaryDirectory() as d, patch.object(fb, 'PROTON', Path(d)):
            lib = fb.PROTON / 'c++.lib'
            lib.touch()
            for dll in (True, False):
                out = 'a folder/mod_swap.dll' if dll else 'a folder/game.exe'
                cmd = fb.proton_link(out, ['a folder/game.o'], dll=dll)
                self.assertEqual(cmd[:2], [fb.ZIG, 'lld-link'])
                self.assertIn('-OUT:' + out, cmd)
                self.assertIn('a folder/game.o', cmd)
                self.assertIn(str(lib), cmd)
                self.assertIn(str(fb.PROTON / ('dllcrt2.obj' if dll else 'crt2.obj')), cmd)
                self.assertEqual('-DLL' in cmd, dll)
                self.assertEqual('-STACK:134217728' in cmd, not dll)
                self.assertEqual(str(fb.PROTON / 'fefw.res') in cmd, not dll)

    def test_cache_separates_compilers_and_refreshes_link_for_changed_libraries(self):
        runner = Mock()
        runner.run.return_value = (0, 'same Zig')
        with patch.object(fb, 'sha256', return_value='sdk'), patch.object(fb, 'checks_renderer', return_value=False), \
                patch.object(fb, 'tree_hash', side_effect=lambda root, files: 'one' if files == ['proton'] else 'same'):
            shared = fb.compile_inputs(runner, {}, 'fma')
            stamp = fb.tool_stamp('fma')
            with patch.object(fb, 'WINE', False):
                self.assertNotEqual(shared, fb.compile_inputs(runner, {}, 'fma'))
                self.assertNotIn('proton', fb.tool_stamp('fma'))
            with patch.object(fb, 'tree_hash', return_value='same'):
                self.assertEqual(shared, fb.compile_inputs(runner, {}, 'fma'))
                self.assertNotEqual(stamp, fb.tool_stamp('fma'))


if __name__ == '__main__':
    unittest.main()
