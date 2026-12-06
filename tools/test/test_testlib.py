# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests of the test runner's own pieces that need no game: the A/B statistics and the route and reference screenshot checks.

    python -I tools/test/test_testlib.py
"""
import os
import random
import shutil
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from testlib import abstats, checks, routelint  # noqa: E402


class FakeRec:
    present = True
    events = []
    end = {}

    def count(self, _):
        return 0


def ctx(tt, shots='', case_dir='', refs=None, exit_code=0):
    return checks.Context({'exit': exit_code, 'shots': shots}, FakeRec(), case_dir, tt_result=tt, ref_dirs=refs)


def write_thumb(path, w, h, rgb):
    with open(path, 'wb') as f:
        f.write(b'NXTHUMB1' + struct.pack('<II', w, h) + bytes(rgb) * (w * h))


class Stats(unittest.TestCase):
    def test_mann_whitney_exact(self):
        # fully separated 5 + 5: the two most extreme of 252 splits
        self.assertAlmostEqual(abstats.mann_whitney_p([1, 2, 3, 4, 5], [6, 7, 8, 9, 10]), 2 / 252)
        # 3 + 3 can't go below 0.1
        self.assertAlmostEqual(abstats.mann_whitney_p([1, 2, 3], [4, 5, 6]), 0.1)
        self.assertEqual(abstats.mann_whitney_p([1, 2, 3], [1, 2, 3]), 1.0)
        self.assertIsNone(abstats.mann_whitney_p([1], [2, 3]))

    def test_mann_whitney_sampled_is_seeded(self):
        rng = random.Random(5)
        a = [100 + rng.gauss(0, 2) for _ in range(12)]
        b = [101 + rng.gauss(0, 2) for _ in range(12)]
        p1 = abstats.mann_whitney_p(a, b, max_exact=10)
        self.assertEqual(p1, abstats.mann_whitney_p(a, b, max_exact=10))
        self.assertTrue(0 < p1 <= 1)

    def test_runs_needed(self):
        # 2 % spread, 1 % change: 2 * (1.96 + 0.84)^2 * 4 = about 63 runs a side
        self.assertEqual(abstats.runs_needed(2.0), 63)
        self.assertEqual(abstats.runs_needed(0.1), 2)
        self.assertIsNone(abstats.runs_needed(None))

    def test_bootstrap_interval_holds_the_change(self):
        a = [100, 101, 99, 100.5, 99.5]
        b = [105, 106, 104, 105.5, 104.5]
        lo, hi = abstats.bootstrap_ci_pct(a, b)
        self.assertTrue(3 < lo <= 5 <= hi < 7, (lo, hi))

    def test_compare_values_keeps_the_merge_rule_fields(self):
        c = abstats.compare_values([100, 101, 102], [103, 104, 105], True)
        self.assertTrue(c['apart'])
        self.assertEqual(c['direction'], 'better')
        for k in ('p', 'ci_pct', 'cv_pct', 'runs_1pct'):
            self.assertIn(k, c)
        self.assertIn('| p |', abstats.markdown([dict(c, scene='walk', metric='fps', label='mean fps')]))

    def test_stats_summary(self):
        rows = [dict(abstats.compare_values([100, 102, 98, 101, 99], [101, 103, 99, 102, 100], True), scene=s, metric='fps',
                     label='mean fps') for s in ('still', 'walk')]
        text = ' '.join(abstats.stats_summary(rows))
        self.assertIn('runs a side', text)
        self.assertIn('Too few for 1%', text)
        self.assertEqual(abstats.stats_summary([]), ['Too few runs for the statistics (two a side at least).'])
        few = [dict(abstats.compare_values([100, 101, 99], [110, 111, 109], True), scene='walk', metric='fps', label='mean fps')]
        self.assertIn("can't go below 0.10", abstats.stats_summary(few)[0])


class Route(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.d)

    def test_window_close_has_no_result(self):
        ok, why = checks.c_route_complete(ctx({}), True)
        self.assertFalse(ok)
        self.assertIn('ended before the script', why)

    def test_ended_early_is_not_a_pass(self):
        tt = {'verdict': 'error', 'message': 'the process ended before the script finished', 'steps_total': 20, 'steps_done': 7}
        ok, why = checks.c_route_complete(ctx(tt), True)
        self.assertFalse(ok)
        self.assertIn('step 7 of 20', why)

    def test_timeout_with_frames_is_a_stuck_route(self):
        tt = {'verdict': 'timeout', 'message': 'wall-clock timeout', 'steps_total': 20, 'steps_done': 4, 'frames': 50000, 'wall_s': 870}
        ok, why = checks.c_route_complete(ctx(tt, exit_code=124), True)
        self.assertFalse(ok)
        self.assertIn('not a hang', why)
        tt.update(frames=10)
        self.assertIn('may be a hang', checks.c_route_complete(ctx(tt, exit_code=124), True)[1])

    def test_pass_needs_its_screenshots(self):
        tt = {'verdict': 'pass', 'message': '@pass at x.tt:40', 'steps_total': 40, 'steps_done': 39, 'shots': ['01_a.png']}
        ok, why = checks.c_route_complete(ctx(tt, shots=self.d), True)
        self.assertFalse(ok)
        self.assertIn('01_a.png', why)
        open(os.path.join(self.d, '01_a.png'), 'wb').close()
        self.assertTrue(checks.c_route_complete(ctx(tt, shots=self.d), True)[0])
        tt['missing_shots'] = ['02_b']
        self.assertFalse(checks.c_route_complete(ctx(tt, shots=self.d), True)[0])

    def test_window_closed_by_hand_is_not_a_route_end(self):
        # quit_now("window closed") ends the run as a pass with exit 0: only the message tells it apart
        tt = {'verdict': 'pass', 'message': 'window closed', 'steps_total': 30, 'steps_done': 12}
        ok, why = checks.c_route_complete(ctx(tt), True)
        self.assertFalse(ok)
        self.assertIn('without finishing', why)

    def test_trace_end_is_not_a_route_end(self):
        tt = {'verdict': 'pass', 'message': 'the input trace ended', 'steps_total': 0, 'steps_done': 0}
        self.assertFalse(checks.c_route_complete(ctx(tt), True)[0])


class Refs(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()
        self.r1, self.r2, self.run, self.case = (os.path.join(self.d, x) for x in ('r1', 'r2', 'run', 'case'))
        for p in (self.r1, self.r2, self.run, self.case):
            os.makedirs(p)
        write_thumb(os.path.join(self.r1, 'a.png.thumb'), 8, 4, (100, 100, 100))
        write_thumb(os.path.join(self.r2, 'a.png.thumb'), 8, 4, (101, 100, 100))

    def tearDown(self):
        shutil.rmtree(self.d)

    def check(self, refs):
        return checks.c_shots_match_ref(ctx({}, shots=self.run, case_dir=self.case, refs=refs), True)

    def test_no_refs_passes_and_says_so(self):
        write_thumb(os.path.join(self.run, 'a.png.thumb'), 8, 4, (100, 100, 100))
        ok, why = self.check([])
        self.assertTrue(ok)
        self.assertIn('no reference', why)

    def test_one_ref_is_not_enough(self):
        self.assertFalse(self.check([self.r1])[0])

    def test_same_picture_matches(self):
        write_thumb(os.path.join(self.run, 'a.png.thumb'), 8, 4, (100, 101, 100))
        ok, why = self.check([self.r1, self.r2])
        self.assertTrue(ok, why)

    def test_darker_picture_differs(self):
        write_thumb(os.path.join(self.run, 'a.png.thumb'), 8, 4, (60, 60, 60))
        ok, why = self.check([self.r1, self.r2])
        self.assertFalse(ok)
        self.assertIn('differ', why)

    def test_refs_of_other_sizes_give_no_noise_and_fail(self):
        write_thumb(os.path.join(self.r1, 'a.png.thumb'), 16, 8, (100, 100, 100))
        write_thumb(os.path.join(self.run, 'a.png.thumb'), 8, 4, (0, 0, 0))
        ok, why = self.check([self.r1, self.r2])
        self.assertFalse(ok)
        self.assertIn('no noise figure', why)

    def test_no_screenshots_at_all(self):
        ok, why = self.check([])
        self.assertTrue(ok)
        self.assertIn('no screenshots', why)

    def test_saving_refs_skips_the_ref_check_and_never_merges_two_saves(self):
        import testrun
        work = testrun.machine.WORK
        testrun.machine.WORK = self.d
        try:
            case = {'name': 'c1', 'suite': 'smoke', 'route': 'x.tt'}
            exp = testrun.case_expect({'budgets': {}}, case)
            self.assertIn('shots_match_ref', exp)
            write_thumb(os.path.join(self.run, 'a.png.thumb'), 8, 4, (100, 100, 100))
            d1, d2 = testrun.save_refs(case, self.run), testrun.save_refs(case, self.run)
            self.assertNotEqual(d1, d2)
            self.assertEqual(testrun.ref_runs(case), sorted([d1, d2]))
            self.assertTrue(testrun.ref_folder(dict(case, suite='C:\\x\\y.json')).startswith(os.path.join(self.d, 'refs')))
        finally:
            testrun.machine.WORK = work

    def test_missing_shot_fails(self):
        write_thumb(os.path.join(self.run, 'b.png.thumb'), 8, 4, (100, 100, 100))
        ok, why = self.check([self.r1, self.r2])
        self.assertFalse(ok)
        self.assertIn('missing', why)


class RouteTiming(unittest.TestCase):
    def test_repo_routes_are_fine(self):
        here = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'routes')
        for f in sorted(os.listdir(here)):
            if f.endswith('.tt'):
                self.assertEqual(routelint.lint_file(os.path.join(here, f)), [], f)

    def test_walk_timed_from_launch(self):
        # the shape of a route whose first walk was lost on a cold first boot (desktop, Dec 5)
        text = '@at 10500\npress A\n@at 34876\nstick left 0 1\n@at 40000\nstick left 0 0\n'
        issues = routelint.lint_text(text)
        self.assertEqual([n for n, _ in issues], [4])
        self.assertIn('before any wait for the area', issues[0][1])

    def test_at_after_loaded_needs_origin(self):
        text = '@loaded 2000 draws=100\n@at 50000\nstick left 1 0\n'
        self.assertEqual([n for n, _ in routelint.lint_text(text)], [2])
        fixed = '@loaded 2000 draws=100\n@origin\n@at 5000\nstick left 1 0\n'
        self.assertEqual(routelint.lint_text(fixed), [])

    def test_aliases_dpad_bom_and_state_waits(self):
        self.assertEqual(len(routelint.lint_text('stick l 0 1\n')), 1)
        self.assertEqual(len(routelint.lint_text('@at 30000\npress LEFT\n')), 1)
        self.assertEqual(routelint.lint_text('@area town\nstick left 0 1\n'), [])
        self.assertEqual(routelint.lint_text('@until events:load >= 2\n@sleep 500\nstick r 1 0\n'), [])
        # an @at after a wait that times nothing that moves is fine (boot_title.tt)
        self.assertEqual(routelint.lint_text('@until events:first_frame >= 1\n@at 12000\n@shot 01\n'), [])
        self.assertEqual([n for n, _ in routelint.lint_text('@loaded 500\n@frame 900\nhold UP\n')], [2])
        d = tempfile.mkdtemp()
        try:
            p = os.path.join(d, 'bom.tt')
            with open(p, 'wb') as f:
                f.write('\ufeff@loaded 500\nstick left 0 1\n'.encode('utf-8'))
            self.assertEqual(routelint.lint_file(p), [])
        finally:
            shutil.rmtree(d)

    def test_releasing_the_stick_and_comments_are_fine(self):
        self.assertEqual(routelint.lint_text('# stick left 0 1\nstick left 0 0\n@loaded 500\nstick left -1 0 # walk\n'), [])

    def test_check_reads_the_route_of_the_run(self):
        d = tempfile.mkdtemp()
        try:
            p = os.path.join(d, 'r.tt')
            with open(p, 'w') as f:
                f.write('@at 30000\nstick left 0 1\n')
            ok, why = checks.c_route_waits_for_load(ctx({'script': p}), True)
            self.assertFalse(ok)
            self.assertIn('line 2', why)
            self.assertFalse(checks.c_route_waits_for_load(ctx({}), True)[0])
        finally:
            shutil.rmtree(d)


class NoMods(unittest.TestCase):
    def test_every_launch_gets_an_empty_mod_folder(self):
        import testrun
        d = tempfile.mkdtemp()
        try:
            env = {'NXRT_X': '1'}
            testrun.no_mods({'name': 'c'}, env, d)
            self.assertEqual(env['NXRT_FS_MODS'], os.path.join(d, 'no_mods'))
            self.assertEqual(os.listdir(env['NXRT_FS_MODS']), [])
            for case in ({'name': 'c', 'env': {'NXRT_FS_MODS': 'mods'}}, {'name': 'c', 'ini': {'fs.mods': 'mods'}}):
                with self.assertRaises(ValueError):
                    testrun.no_mods(case, {}, d)
            for case in ({'name': 'c', 'env': {' nxrt_fs_mods': 'mods'}}, {'name': 'c', 'ini': {'FS.Mods': 'mods'}},
                         {'name': 'c', 'env': {'NXRT_FS_MODS': ''}}):
                with self.assertRaises(ValueError):
                    testrun.no_mods(case, {}, d)
            with self.assertRaises(ValueError):
                testrun.parse_env('NXRT_GFX_X=1;nxrt_fs_mods=C:\\mods')
            with self.assertRaises(ValueError):
                testrun.parse_env(' NXRT_FS_MODS =C:\\mods')
            # a value that only mentions the name is fine
            self.assertEqual(testrun.parse_env('NXRT_TEST_NOTE=no NXRT_FS_MODS here'), {'NXRT_TEST_NOTE': 'no NXRT_FS_MODS here'})
        finally:
            shutil.rmtree(d)


class Warmup(unittest.TestCase):
    def test_warmup_launches_once_and_keeps_the_save_slot(self):
        import testrun
        seen = []
        real = testrun.one_launch
        testrun.one_launch = lambda cfg, case, case_dir, exe, tag: (seen.append(case), (None, {'exit': 0, 'seconds': 1}))[1]
        try:
            cases = [{'name': 'x', 'suite': 'faults'}, {'name': 'c', 'suite': 'smoke', 'route': 'perf_walk.tt', 'save_slot': '003',
                                                        'expect': {'exit': 4}, 'env': {'NXRT_TEST_CRASH_KIND': 'heap'}}]
            testrun.warmup({}, {'name': 'smoke', 'warmup_route': ''}, cases, tempfile.gettempdir(), 'exe')
            self.assertEqual(len(seen), 1)
            self.assertEqual(seen[0]['save_slot'], '003')
            self.assertEqual(seen[0]['route'], testrun.WARMUP_ROUTE)
            self.assertNotIn('expect', seen[0])
            self.assertNotIn('env', seen[0])
            seen.clear()
            testrun.warmup({}, {'name': 'smoke', 'warmup_route': 'boot_title.tt'}, cases, tempfile.gettempdir(), 'exe')
            self.assertEqual(seen[0]['route'], 'boot_title.tt')
            seen.clear()
            testrun.warmup({}, {'name': 'x'}, cases[:1], tempfile.gettempdir(), 'exe')
            self.assertEqual(seen, [])
        finally:
            testrun.one_launch = real


class CaseFiles(unittest.TestCase):
    def test_relative_output_files_go_into_the_case_folder(self):
        from testlib import launch
        seen = {}

        class Stop(Exception):
            pass

        def popen(cmd, cwd=None, env=None):
            seen.update(env)
            raise Stop()
        real = launch.subprocess.Popen
        launch.subprocess.Popen = popen
        d = tempfile.mkdtemp()
        try:
            with self.assertRaises(Stop):
                launch.run({'run_dir': d}, 'exe', 'ini', d, {'NXRT_DIAG_FRAME_CSV': 'frames.csv', 'NXRT_PROF_SAMPLE_OUT': 'prof_samples.folded'},
                           60, 'tag')
            self.assertEqual(seen['NXRT_PROF_SAMPLE_OUT'], os.path.join(d, 'prof_samples.folded'))
            self.assertEqual(seen['NXRT_DIAG_FRAME_CSV'], os.path.join(d, 'frames.csv'))
            seen.clear()
            with self.assertRaises(Stop):
                launch.run({'run_dir': d}, 'exe', 'ini', d, {'NXRT_PROF_SAMPLE_OUT': os.path.join(d, 'x', 'p.folded')}, 60, 'tag')
            self.assertEqual(seen['NXRT_PROF_SAMPLE_OUT'], os.path.join(d, 'x', 'p.folded'))
        finally:
            launch.subprocess.Popen = real
            shutil.rmtree(d)


if __name__ == '__main__':
    unittest.main()
