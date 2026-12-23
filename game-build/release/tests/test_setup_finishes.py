# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of what keeps Set up from failing for reasons that look like something else (fefw_build.py): a PC that slept during the
lift, compilers that have not taken their memory yet, files that only compiled on the second try, and more hardware threads than
Windows' Python can wait on. Made-up units and a stand-in compiler: no game files or Zig needed.

    python -I game-build/release/tests/test_setup_finishes.py
"""
import contextlib
import importlib.util
import io
import os
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
sys.path.append(os.path.join(ROOT, 'tools', 'nso'))
spec = importlib.util.spec_from_file_location('fefw_build', os.path.join(HERE, '..', 'fefw_build.py'))
fb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fb)


class Slept(unittest.TestCase):
    def test_a_sleep_is_not_a_stall(self):
        real = time.monotonic
        calls = [0]

        def jumping():                  # every look at the clock finds that another 1000 s have passed
            calls[0] += 1
            return real() + 1000 * calls[0]

        with tempfile.TemporaryDirectory() as d:
            r = fb.Runner(os.path.join(d, 'cancel'))
            fb.time.monotonic = jumping
            try:
                rc, _ = r.run([sys.executable, '-c', 'import time; time.sleep(12)'], idle=900)
            finally:
                fb.time.monotonic = real
        self.assertEqual(rc, 0)


class Memory(unittest.TestCase):
    def test_owed(self):
        g = 1 << 30
        self.assertEqual(fb.owed_memory(2 * g, [], 100.0), 0)
        self.assertEqual(fb.owed_memory(2 * g, [100.0], 100.0), 2 * g)                          # just started
        self.assertEqual(fb.owed_memory(2 * g, [100.0 - fb.GROW_SECS / 2], 100.0), g)           # half grown
        self.assertEqual(fb.owed_memory(2 * g, [100.0 - 10 * fb.GROW_SECS], 100.0), 0)          # in the free memory's figure


class Retried(unittest.TestCase):
    def test_note(self):
        self.assertEqual(fb.retried_note([], 9), ([], None))
        lines, warning = fb.retried_note([('main/c_001.cpp', 'Compiling failed (exit 541541187):\nstd::bad_alloc')], 9)
        self.assertIsNone(warning)     # memory: expected on a small PC
        for benign in ('Compiling failed (exit -9):\n', 'the paging file is too small', 'No space left on device', 'Access is denied.'):
            self.assertIsNone(fb.retried_note([('a.cpp', benign)], 9)[1], benign)
        self.assertIn('main/c_001.cpp', lines[0])
        lines, warning = fb.retried_note([('main/c_001.cpp', 'exit 3221225477: access violation'),
                                          ('sdk/c_002.cpp', 'LLVM ERROR: out of memory')], 9)
        self.assertTrue(warning.startswith('1 of 9 files of the game code only compiled on the second try (main/c_001.cpp)'))
        self.assertIn('unstable', warning)

    def compile(self, fail_first):
        """compile_all over one unit per module with a stand-in compiler; fail_first(unit path) -> the exit code of its first try."""
        tried, lock = set(), threading.Lock()

        class Stub:
            def run(self, cmd, env=None, cwd=None, on_line=None, idle=None):
                if cmd[1] == 'version':
                    return 0, '0.0'
                src = cmd[cmd.index('-c') + 1]
                with lock:
                    first = src not in tried
                    tried.add(src)
                if first and fail_first(src):
                    return fail_first(src), 'boom'
                with open(cmd[cmd.index('-o') + 1], 'w') as f:
                    f.write('object of ' + src)
                return 0, ''

        with tempfile.TemporaryDirectory() as d:
            gen, cache = os.path.join(d, 'gen'), os.path.join(d, 'cache')
            for name, _, _, _, _ in fb.MODULES:
                os.makedirs(os.path.join(gen, name))
                with open(os.path.join(gen, name, 'c_000.cpp'), 'w') as f:
                    f.write('// ' + name)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                objects = fb.compile_all(Stub(), gen, cache, 4, {}, next(iter(fb.CPU_VARIANTS)))
        self.assertEqual(sum(len(v) for v in objects.values()), len(fb.MODULES))
        return out.getvalue()

    def test_a_file_that_builds_the_second_time(self):
        out = self.compile(lambda src: 5 if os.sep + 'sdk' + os.sep in src else 0)
        self.assertIn('@warn 1 of %d files' % len(fb.MODULES), out)
        self.assertIn('boom', out)

    def test_a_clean_build_says_nothing(self):
        out = self.compile(lambda src: 0)
        self.assertNotIn('@warn', out)
        self.assertNotIn('second try', out)


class Pool(unittest.TestCase):
    def test_capped(self):
        sys.path.append(os.path.join(ROOT, 'recomp'))
        try:
            from nxrecomp import program
        except ImportError as e:        # capstone
            self.skipTest(str(e))
        self.assertEqual(program.POOL_MAX, 60)


if __name__ == '__main__':
    unittest.main()
