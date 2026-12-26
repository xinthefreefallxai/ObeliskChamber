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
from testlib import abstats, checks, launch, routelint, runfacts  # noqa: E402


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


class FocusKeeperTest(unittest.TestCase):
    def test_not_windows_or_off_counts_nothing(self):
        d = tempfile.mkdtemp()
        try:
            for on, want in ((True, 'not checked'), (False, 'off')):
                with launch.FocusKeeper(1234, d, enabled=on) as k:
                    pass
                if on and k.user32 is not None:
                    continue                       # on Windows the real keeper ran
                self.assertEqual((k.losses, k.lost_s), (0, 0.0))
                with open(os.path.join(d, 'focus.txt'), encoding='utf-8') as f:
                    self.assertIn(want, f.read())
        finally:
            shutil.rmtree(d)

    def test_loop_counts_two_samples_away_after_first_focus(self):
        # foreground by sample: none yet (raised, not a loss), game, NULL (skipped), other once (not a loss), game, other x3 (one loss, 3 s)
        seq = ['other', 'game', None, 'other', 'game', 'other', 'other', 'other', 'game']
        d = tempfile.mkdtemp()
        try:
            k = launch.FocusKeeper(1234, d, enabled=False)
            state = {'i': 0}

            class U:
                def IsWindow(self, h): return True
                def IsHungAppWindow(self, h): return False
                def GetForegroundWindow(self):
                    v = seq[state['i']]
                    return {'game': 10, 'other': 20, None: None}[v]
            k.user32 = U()
            k._game_window = lambda: 10
            k._pid_of = lambda h: 1234 if h == 10 else 99
            raised = []
            k._raise = lambda h: raised.append(state['i'])

            class Stop:
                def wait(self, t):
                    if state.get('started'):
                        state['i'] += 1
                    state['started'] = True
                    return state['i'] >= len(seq)
                def set(self): pass
            k._stop = Stop()
            k._loop()
            self.assertEqual(k.losses, 1)
            self.assertEqual(k.lost_s, 3.0)
            self.assertEqual(raised, [0, 3, 5, 6, 7])
        finally:
            shutil.rmtree(d)


class Rec:
    """A run record from a list of events (manifest first when given)."""
    def __init__(self, events, manifest=None):
        self.events = events
        self.manifest = manifest
        self.end = {}
        self.present = True

    def of(self, kind):
        return [e for e in self.events if e.get('k') == kind]


class RunFacts(unittest.TestCase):
    LOG = ('[1.0 I t1 -] vulkan: swapchain 3840x2160, 3 images, format 44, color space 0 (sdr), present mode FIFO\n'
           '[2.0 I t1 -] extras.temporal: dlss: render 3840x2160 -> 3840x2160, depth reversed, near 0.100 far 1000.0, ...\n')

    def test_reached_play(self):
        self.assertIs(runfacts.reached_play(Rec([{'k': 'tel'}]))[0], None)            # an older build: unknown
        title = Rec([{'k': 'tel', 'draws': 36}] * 20)
        self.assertIs(runfacts.reached_play(title)[0], False)
        self.assertIs(runfacts.reached_play(Rec([{'k': 'tel', 'draws': 36}, {'k': 'tel', 'draws': 1800}]))[0], True)
        c = checks.Context({'exit': 0}, title, '')
        self.assertFalse(checks.c_reached_play(c, True)[0])
        self.assertTrue(checks.c_reached_play(c, None)[0])
        self.assertTrue(checks.c_reached_play(c, 30)[0])

    def test_display_and_mismatch(self):
        d = runfacts.display(self.LOG)
        self.assertEqual(d, {'swapchain': '3840x2160', 'present': 'FIFO', 'upscaler': 'dlss', 'render': '3840x2160',
                             'output': '3840x2160'})
        other = dict(d, render='3264x1836')
        self.assertEqual(runfacts.display_mismatch([d, d], [d]), [])
        self.assertEqual(runfacts.display_mismatch([d], [other]), ['render: 3840x2160 vs 3264x1836'])

    def test_vsync_held(self):
        log = 'play: the game runs at 240 fps but vsync is on and the display refreshes at 120 Hz: at most 120 fps are shown (turn'
        held = Rec([{'k': 'fps', 'median_ms': 8.33}, {'k': 'fps', 'median_ms': 8.34}])
        free = Rec([{'k': 'fps', 'median_ms': 5.1}])
        self.assertIn('held at the 120 Hz', runfacts.vsync_held(log, held))
        self.assertIn('vsync is on', runfacts.vsync_held(log, free))
        self.assertEqual(runfacts.vsync_held('nothing', held), '')

    def test_settings_mismatch(self):
        def man(*kv):
            return {'k': 'manifest', 'settings': [{'s': s, 'k': k, 'v': v, 'src': 'x'} for s, k, v in kv]}
        a = Rec([], man(('env', 'NXRT_GFX_X', '0'), ('env', 'NXRT_LOG', 'a.log'), ('gfx', 'render_scale', '1.0')))
        b = Rec([], man(('env', 'NXRT_GFX_X', '1'), ('env', 'NXRT_LOG', 'b.log'), ('gfx', 'render_scale', '1.0')))
        self.assertEqual(runfacts.settings_mismatch([a], [b], about={'NXRT_GFX_X'}), [])   # the A/B's own key and per-run paths
        c = Rec([], man(('env', 'NXRT_GFX_X', '1'), ('gfx', 'render_scale', '0.85')))
        self.assertEqual(runfacts.settings_mismatch([a], [c], about={'NXRT_GFX_X'}), ['gfx.render_scale: 1.0 vs 0.85'])
        # the sandbox's own save folder per run, and profile values, are never a difference; an old build isn't compared
        d = Rec([], man(('env', 'NXRT_GFX_X', '0'), ('fs', 'save_dir', 'x/1/save'), ('gfx', 'render_scale', '1.0')))
        e = Rec([], {'k': 'manifest', 'settings': [{'s': 'env', 'k': 'NXRT_GFX_X', 'v': '1', 'src': 'env'},
                                                   {'s': 'fs', 'k': 'save_dir', 'v': 'x/2/save', 'src': 'ini'},
                                                   {'s': 'gfx', 'k': 'render_scale', 'v': '1.0', 'src': 'ini'},
                                                   {'s': 'diag', 'k': 'event_ring', 'v': '256', 'src': 'profile'}]})
        self.assertEqual(runfacts.settings_mismatch([d], [e], about={'NXRT_GFX_X'}), [])
        self.assertEqual(runfacts.settings_mismatch([d], [Rec([], {'k': 'manifest'})], about=()), [])

    def test_zero_draws_is_unknown(self):
        self.assertIs(runfacts.reached_play(Rec([{'k': 'tel', 'draws': 0}] * 5))[0], None)


class Combine(unittest.TestCase):
    def b(self, word, machine='laptop', a='', bb='NXRT_X=1'):
        return ({'head': {'machine': machine, 'a': a, 'b': bb, 'exe_a': 'e', 'exe_b': 'e'}, 'verdict': word, 'runs': []}, 'f')

    def test_merge_rule(self):
        import testrun
        self.assertEqual(testrun.combine_batches([self.b('gain'), self.b('noise')])[0], 'merges on a clear gain')
        self.assertEqual(testrun.combine_batches([self.b('gain'), self.b('worse', 'desktop')])[0], 'no merge')
        self.assertTrue(testrun.combine_batches([self.b('leans'), self.b('leans', 'desktop')])[0].startswith('merges on a consistent'))
        self.assertEqual(testrun.combine_batches([self.b('leans')])[0], 'needs a second batch')
        self.assertEqual(testrun.combine_batches([self.b('leans'), self.b('noise')])[0], 'no merge')
        self.assertEqual(testrun.combine_batches([self.b('invalid'), self.b('gain')])[0], 'invalid batch')
        self.assertEqual(testrun.combine_batches([self.b('gain'), self.b('gain', bb='NXRT_Y=1')])[0], 'unlike batches')
        self.assertEqual(testrun.combine_batches([self.b('not exact'), self.b('gain')])[0], 'no merge')
        self.assertEqual(testrun.combine_batches([self.b('too few runs'), self.b('gain')])[0], 'too few runs')
        self.assertEqual(testrun.combine_batches([self.b('no runs'), self.b('gain')])[0], 'invalid batch')

    def test_unchecked_pictures_and_identity(self):
        import testrun
        a = self.b('gain')
        a[0]['head']['pictures'] = 'NOT CHECKED: no screenshots from either side'
        self.assertEqual(testrun.combine_batches([a, self.b('gain', 'desktop')])[0], 'pictures not checked')
        c, d = self.b('gain'), self.b('gain')
        c[0]['head']['identity'] = {'exe_a_sha': '1', 'exe_b_sha': '2'}
        d[0]['head']['identity'] = {'exe_a_sha': '1', 'exe_b_sha': '3'}
        self.assertEqual(testrun.combine_batches([c, d])[0], 'unlike batches')   # same PC, another exe
        e, f = self.b('gain', 'desktop'), self.b('gain', 'laptop')
        e[0]['head']['identity'] = {'exe_a_sha': '1', 'exe_b_sha': '2'}
        f[0]['head']['identity'] = {'exe_a_sha': '5', 'exe_b_sha': '6'}   # each PC builds its own exe
        self.assertEqual(testrun.combine_batches([e, f])[0], 'merges on a clear gain')
        g = self.b('noise')
        g[0]['head']['pictures'] = 'NOT CHECKED: x'
        self.assertEqual(testrun.combine_batches([g, self.b('noise', 'desktop')])[0], 'no merge')
        h = self.b('gain')
        h[0]['head']['truncated_scenes'] = ['on walk']
        self.assertEqual(testrun.combine_batches([h, self.b('gain', 'desktop')])[0], 'scene truncated')

    def test_verdict_names_unchecked_pictures(self):
        word, reasons = abstats.verdict([], None, 'neither side has screenshots')
        self.assertTrue(any('PICTURES NOT CHECKED' in r for r in reasons))

    def test_sandbox_controls_copy(self):
        import tempfile
        from testlib import sandbox
        d = tempfile.mkdtemp()
        run = os.path.join(d, 'run')
        os.makedirs(run)
        with open(os.path.join(run, 'ObeliskChamber.ini'), 'w') as f:
            f.write('[fs]\nmods = x\n')
        with open(os.path.join(run, 'controls.ini'), 'w') as f:
            f.write('[mouse]\nmenu_cursor = 1\n[display]\nvsync = 0\n')
        os.makedirs(os.path.join(d, 'saves'))
        cfg = {'base_ini': os.path.join(run, 'ObeliskChamber.ini'), 'saves': os.path.join(d, 'saves'), 'run_dir': run}
        ini, _ = sandbox.make(cfg, os.path.join(d, 'case'))
        with open(ini) as f:
            itext = f.read()
        self.assertIn('controls = ' + os.path.join(d, 'case', 'controls.ini').replace('\\', '/'), itext)
        self.assertIn('capture_mouse = false', itext)
        self.assertEqual(sandbox._ini_get('[play]\ncontrols = "D:/x y/c.ini" ; n\n', 'play', 'controls'), 'D:/x y/c.ini')
        self.assertEqual(sandbox._ini_get('[play]\ncontrols = c.ini   ; note\n', 'play', 'controls'), 'c.ini')
        with open(os.path.join(d, 'case', 'controls.ini')) as f:
            text = f.read()
        self.assertIn('menu_cursor = 0', text)
        self.assertIn('vsync = 0', text)
        with open(os.path.join(run, 'controls.ini')) as f:
            self.assertIn('menu_cursor = 1', f.read())
        shutil.rmtree(d)

    def test_sandbox_saves_follow_the_version(self):
        import tempfile
        from testlib import sandbox
        d = tempfile.mkdtemp()
        run = os.path.join(d, 'run')
        os.makedirs(os.path.join(run, 'exefs'))
        with open(os.path.join(run, 'ObeliskChamber.ini'), 'w') as f:
            f.write('[fs]\nexefs = exefs\n')
        os.makedirs(os.path.join(d, 'saves', 'account'))
        with open(os.path.join(d, 'saves', 'account', 'a.meta'), 'w') as f:
            f.write('x')
        cfg = {'base_ini': os.path.join(run, 'ObeliskChamber.ini'), 'saves': os.path.join(d, 'saves'), 'run_dir': run}
        h = bytearray(0x60)
        h[:4] = b'NSO0'
        h[0x40:0x54] = bytes.fromhex(sandbox.BUILD_131072)
        with open(os.path.join(run, 'exefs', 'main'), 'wb') as f:
            f.write(h)
        _, save = sandbox.make(cfg, os.path.join(d, 'case'))    # 131072: the test saves in save-131072, the game is given save
        self.assertTrue(os.path.isfile(os.path.join(save + '-131072', 'account', 'a.meta')))
        self.assertFalse(os.path.exists(save))
        self.assertTrue(os.path.isfile(save + sandbox.LAYOUT_MARKER))  # marked: the game moves nothing
        h[0x40] = 0                                             # the newest update (or unknown): save itself
        with open(os.path.join(run, 'exefs', 'main'), 'wb') as f:
            f.write(h)
        _, save = sandbox.make(cfg, os.path.join(d, 'case'))
        self.assertTrue(os.path.isfile(os.path.join(save, 'account', 'a.meta')))
        self.assertFalse(os.path.exists(save + '-131072'))
        self.assertEqual(list(sandbox.snapshot(save)), ['account/a.meta'])
        shutil.rmtree(d)

    def test_too_few_runs(self):
        from testlib import abstats
        word, reasons = abstats.too_few('not exact', ['pictures differ'], 2, 2)
        self.assertEqual(word, 'too few runs')
        self.assertIn('"not exact"', reasons[0])
        self.assertEqual(abstats.too_few('noise', [], 3, 5), ('noise', []))
        self.assertEqual(abstats.too_few('gain', [], 5, 2)[0], 'too few runs')


class AbProof(unittest.TestCase):
    def test_runs_without_proof_or_play_are_left_out(self):
        import json
        import testrun
        d = tempfile.mkdtemp()
        real = testrun.one_launch
        n = [0]

        def fake(cfg, case, case_dir, exe, tag):
            os.makedirs(case_dir, exist_ok=True)
            n[0] += 1
            on = case['env'].get('NXRT_X') == '1'
            stuck = n[0] == 5                                   # run 5 (A) never left the title screen
            log = os.path.join(case_dir, 'run.log')
            with open(log, 'w') as f:
                f.write('x: switch %s\n' % ('on' if on and n[0] != 3 else 'off'))   # run 3 (B): the switch did not take effect
            ev = os.path.join(case_dir, 'run_events.jsonl')
            with open(ev, 'w') as f:
                for e in ({'k': 'manifest', 'settings': []}, {'k': 'tel', 'draws': 40 if stuck else 1500},
                          {'k': 'fps', 'median_ms': 6.0}, {'k': 'end', 'gauges': {}}):
                    f.write(json.dumps(e) + '\n')
            from testlib import runrecord
            rec = runrecord.RunRecord(ev)
            c = checks.Context({'exit': 0, 'log': log, 'shots': ''}, rec, case_dir)
            return c, {'exit': 0, 'shots': ''}
        testrun.one_launch = fake
        try:
            rc = testrun.main(['--machine', self.machine(d), 'ab', '--a', 'NXRT_X=0', '--b', 'NXRT_X=1', '--route', '',
                               '--runs', '3', '--warmup', '0', '--no-preflight', '--out', os.path.join(d, 'out'),
                               '--a-log', 'switch off', '--b-log', 'switch on'])
            summ = json.load(open(os.path.join(d, 'out', 'summary.json')))
            why = {r['n']: r['why'] for r in summ['runs'] if not r['used']}
            self.assertIn('did not show', why.get(3, ''))
            self.assertIn('never reached play', why.get(5, ''))
            self.assertEqual(sum(1 for r in summ['runs'] if r['used']), 4)
            self.assertIn('rows', summ['head'])
            self.assertEqual(rc, 0)
        finally:
            testrun.one_launch = real
            shutil.rmtree(d)

    def machine(self, d):
        import json
        p = os.path.join(d, 'machine.json')
        with open(p, 'w') as f:
            json.dump({'name': 't', 'exe': os.path.join(d, 'x.exe'), 'run_dir': d}, f)
        open(os.path.join(d, 'x.exe'), 'w').close()
        return p


if __name__ == '__main__':
    unittest.main()
