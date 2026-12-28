# SPDX-License-Identifier: GPL-3.0-or-later
"""One command for the game's test suites, A/B runs and the overnight queue (docs/TESTING.md).

    python -I tools/test/testrun.py run smoke                     a suite (tools/test/suites/smoke.json)
    python -I tools/test/testrun.py run features --case 'save_*'   only the cases whose name matches
    python -I tools/test/testrun.py ab --b "NXRT_GFX_ASYNC_COMPUTE=true" --names off,on --runs 5
    python -I tools/test/testrun.py ab --exe-a build:master --exe-b build:pr300 --names master,pr300
    python -I tools/test/testrun.py queue add run nightly          then: queue run (or queue list)
    python -I tools/test/testrun.py build-cache <release folder> [--name pr300]
    python -I tools/test/testrun.py preflight | list

Every run gets its own copy of the ini and the test saves (sandbox.py), its own log, run record and screenshots, inside one output
folder (work/tests/runs/<time>_<suite>). Exit code: 0 all passed (flaky counts as passed), 1 something failed, 2 the run could not start.
"""
import argparse
import datetime
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # -I leaves the script's folder out of the path

from testlib import abstats, builds, checks, history, launch, machine, preflight, queue, report, routelint, runfacts, runrecord, sandbox  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
SUITES = os.path.join(HERE, 'suites')

# what every case checks unless it says otherwise
DEFAULT_EXPECT = {'record': True, 'no_crash': True, 'no_freeze': True, 'max_new_log_errors': 0}


def now():
    return datetime.datetime.now().astimezone()


def stamp():
    return now().strftime('%Y%m%d-%H%M%S')


def load_suite(name, seen=None):
    """A suite's cases, with its defaults applied and its "include" suites' cases first."""
    seen = seen or set()
    if name in seen:
        raise ValueError('suite %s includes itself' % name)
    seen.add(name)
    path = name if name.endswith('.json') and os.path.exists(name) else os.path.join(SUITES, name + '.json')
    with open(path, encoding='utf-8') as f:
        s = json.load(f)
    cases = []
    for inc in s.get('include', []):
        cases += load_suite(inc, seen)['cases']
    d = s.get('defaults', {})
    for c in s.get('cases', []):
        case = json.loads(json.dumps(d))          # a deep copy, then the case's own keys over it
        for k, v in c.items():
            if isinstance(v, dict) and isinstance(case.get(k), dict):
                case[k] = dict(case[k], **v)
            else:
                case[k] = v
        case.setdefault('suite', s.get('name', name))
        cases.append(case)
    return {'name': s.get('name', name), 'description': s.get('description', ''), 'cases': cases,
            'warmup_route': s.get('warmup_route', '')}


def report_paths(exe):
    """The crash and freeze reports the game writes next to its exe ([diag] crash / watchdog defaults)."""
    base = os.path.splitext(exe)[0]
    return base + '_crash.txt', base + '_freeze.txt'


def mtime(p):
    try:
        return os.path.getmtime(p)
    except OSError:
        return 0.0


def take_report(path, before, case_dir):
    """The report's text when this run wrote it (newer than before the run), copied into the case folder."""
    if mtime(path) <= before:
        return ''
    dst = os.path.join(case_dir, os.path.basename(path))
    try:
        shutil.copy2(path, dst)
        with open(dst, encoding='utf-8', errors='replace') as f:
            return f.read()
    except OSError:
        return ''


def read_json(path):
    try:
        with open(path, encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def one_launch(cfg, case, case_dir, exe, run_tag):
    """Sandbox, launch, collect. Returns (checks.Context, result dict)."""
    ini_edits = dict(case.get('ini', {}))
    if case.get('save_slot'):
        ini_edits['fefw.save_slot'] = case['save_slot']
    ini, save_dir = sandbox.make(cfg, case_dir, ini_edits, saves=case.get('saves', True))
    with open(ini, encoding='utf-8', errors='replace') as f:
        saves_used = sandbox.used_save_dir(cfg, save_dir, f.read())   # save-131072 under update 131072 (the game adds it)
    before = sandbox.snapshot(saves_used)
    env = {'NXRT_DEV_PROFILE': case.get('profile', 'test')}
    env['NXRT_FS_SAVE_DIR'] = save_dir
    if case.get('save_slot'):
        env['NXRT_FEFW_SAVE_SLOT'] = case['save_slot']
    timeout_s = case.get('timeout_s', cfg['timeout_s'])
    if case.get('route'):
        env['NXRT_TEST_SCRIPT'] = machine.find_route(cfg, case['route'])
        # a script's own wall-clock limit is 900 s by default: the case's limit instead, a little under the runner's, so the game ends
        # itself (exit 124 with a run record) before the runner has to kill it
        env['NXRT_TEST_WALL_TIMEOUT_S'] = str(max(60, int(timeout_s) - 30))
    if env['NXRT_DEV_PROFILE'] == 'test':
        env['NXRT_DIAG_FRAME_CSV'] = 'frames.csv'   # into the case folder (launch.py), not the run folder all runs share
    if case.get('cold_cache'):
        # a cold shader compile, as on a player's first start, without deleting a cache: a salt new to every run (the time too, so the
        # next night is cold again) and a pipeline cache file of the run's own, so the run folder's cache gets nothing from it
        env['NXRT_NVN_SPIRV_SALT'] = '{run}_' + stamp()
        env['NXRT_NVN_PIPELINE_CACHE'] = os.path.join(case_dir, 'pipeline_cache.bin')
        # the prewarm's pipeline key file too, of the run's own: a first start has none, and the run folder's file gets nothing from the
        # run. (The ASTC to BC7 transcodes stay shared: a cache of its own per run would take gigabytes each.)
        env['NXRT_NVN_PIPELINE_KEYS'] = os.path.join(case_dir, 'pipeline_keys.bin')
        # and for our own renderer: its shaders get a salt too, and what it keeps goes into the case folder
        env['NXRT_GFX_OWN_SPIRV_SALT'] = env['NXRT_NVN_SPIRV_SALT']
        env['NXRT_GFX_OWN_PIPELINE_CACHE'] = os.path.join(case_dir, 'own_pipeline_cache.bin')
    if 'PROF.SAMPLE_OUT' not in [str(k).strip().upper() for k in case.get('ini', {})]:   # the runtime ignores case and spaces in keys
        # the sampling profiler's stacks ([prof] sample_hz / hitch_ms) into the case folder (launch.py); it writes nothing when off
        env['NXRT_PROF_SAMPLE_OUT'] = 'prof_samples.folded'
    env.update(case.get('env', {}))
    no_mods(case, env, case_dir)
    ref_dirs = ref_runs(case) if case.get('suite') else []
    crash_p, freeze_p = report_paths(exe)
    t_crash, t_freeze = mtime(crash_p), mtime(freeze_p)
    res = launch.run(cfg, exe, ini, case_dir, env, timeout_s, run_tag)
    res['route'] = env.get('NXRT_TEST_SCRIPT', '')
    ctx = checks.Context(res, runrecord.RunRecord(res['events']), case_dir,
                         crash_text=take_report(crash_p, t_crash, case_dir), freeze_text=take_report(freeze_p, t_freeze, case_dir),
                         save_diff=sandbox.diff(before, sandbox.snapshot(saves_used)),
                         tt_result=read_json(os.path.join(res['tt'], 'result.json')), ref_dirs=ref_dirs)
    return ctx, res


MOD_KEYS = ('NXRT_FS_MODS', 'FS.MODS')


def mods_named(case):
    """The keys of a case's env and ini that name a mod folder (any case, spaces ignored: Windows variable names ignore case)."""
    keys = [str(k).strip().upper() for k in list(case.get('env', {})) + list(case.get('ini', {}))]
    return sorted(set(k for k in keys if k in MOD_KEYS))


def no_mods(case, env, case_dir):
    """Tests never load mods (Kai, Dec 5): the test saves don't need any, and a mod changes what is measured. The game's mod folder is
    `[fs] mods` (default `mods` in the run folder, where Kai's own mods are), so every launch points it at an empty folder of the case's
    own; the environment wins over the ini, so the base ini can't bring them back. A case that names a mod folder is refused."""
    named = mods_named(case)
    if named:
        raise ValueError('case %s sets %s: tests never load mods' % (case.get('name'), ', '.join(named)))
    d = os.path.join(case_dir, 'no_mods')
    os.makedirs(d, exist_ok=True)
    env['NXRT_FS_MODS'] = d


def ref_folder(case):
    """work/tests/refs/<suite>/<case>: this PC's reference screenshot runs of a case, one folder per saved run. Game pictures: they
    stay on the PC (work/ is git-ignored), never in the repository."""
    suite = re.sub(r'[^A-Za-z0-9_.-]', '_', os.path.basename(str(case.get('suite') or 'none')))   # never a path out of refs/
    return os.path.join(machine.WORK, 'refs', suite, re.sub(r'[^A-Za-z0-9_.-]', '_', case['name']))


def ref_runs(case):
    d = ref_folder(case)
    if not os.path.isdir(d):
        return []
    return [os.path.join(d, x) for x in sorted(os.listdir(d)) if os.path.isdir(os.path.join(d, x))]


def save_refs(case, shot_dir):
    """Copies a passing run's screenshot thumbnails into a new reference run of the case (the newest two are compared against).
    Returns the folder, or '' when the run had no thumbnails."""
    if not os.path.isdir(shot_dir):
        return ''
    thumbs = [f for f in os.listdir(shot_dir) if f.endswith('.png.thumb')]
    if not thumbs:
        return ''
    base = os.path.join(ref_folder(case), stamp())
    dst, k = base, 1
    while os.path.exists(dst):             # two saves in one second
        k += 1
        dst = '%s_%d' % (base, k)
    os.makedirs(dst)
    for f in thumbs:
        shutil.copy2(os.path.join(shot_dir, f), os.path.join(dst, f))
    return dst


def case_expect(cfg, case):
    exp = dict(DEFAULT_EXPECT)
    if case.get('route'):
        exp['exit'] = 0
        exp['tt_verdict'] = 'pass'
    exp.update(case.get('expect', {}))
    if case.get('route') and exp.get('tt_verdict') == 'pass':
        # a route meant to pass must also reach its end with every screenshot, and look like this PC's reference pictures when it
        # has some; "route_complete": null or "shots_match_ref": null in a case turns them off
        exp.setdefault('route_complete', True)
        exp.setdefault('shots_match_ref', True)
        exp.setdefault('route_waits_for_load', True)
    # this PC's own limits (machine.json "budgets": {"perf": {...}, "perf/walk_000": {...}}): frame rates differ by PC
    own = {}
    for key in (case.get('suite', ''), '%s/%s' % (case.get('suite', ''), case['name'])):
        own.update(cfg.get('budgets', {}).get(key, {}))
    if own:
        b = dict(exp.get('budgets') or {})
        for k, v in own.items():
            b[k] = dict(b.get(k, {}), **v) if isinstance(v, dict) and isinstance(b.get(k), dict) else v
        exp['budgets'] = b
    return {k: v for k, v in exp.items() if v is not None}   # "check": null in a case turns a default check off


def skip_reason(cfg, case, vendor):
    want = case.get('vendor')
    if want and want.lower() != vendor:
        return 'needs a %s GPU (this PC: %s)' % (want, vendor or 'unknown')
    if case.get('machines') and cfg['name'] not in case['machines']:
        return 'only on %s' % ', '.join(case['machines'])
    if case.get('disabled'):
        return 'disabled: %s' % case['disabled']
    return ''


def cmd_run(cfg, a):
    suite = load_suite(a.suite)
    cases = [c for c in suite['cases'] if not a.case or any(fnmatch.fnmatch(c['name'], p) for p in a.case)]
    if not cases:
        print('no case matches %s in suite %s' % (a.case, suite['name']))
        return 2
    exe = builds.resolve_exe(a.exe, cfg['exe'])
    out = a.out or os.path.join(machine.out_root(cfg), 'runs', '%s_%s' % (stamp(), suite['name']))
    os.makedirs(out, exist_ok=True)
    hist = history.load()
    vendor = preflight.gpu_vendor(cfg)
    head = {'suite': suite['name'], 'machine': cfg['name'], 'time': now().strftime('%Y-%m-%d %H:%M %Z'), 'exe': exe,
            'build': builds.build_name(exe), 'preflight': []}
    results = []
    with launch.KeepAwake():
        if a.warmup:
            to_run = [c for c in cases if not skip_reason(cfg, c, vendor)]
            ok = True
            if not a.no_preflight:
                ok, notes, _ = preflight.check(cfg, out, history.last_driver(hist, cfg['name'], suite['name']))
                if not ok:
                    print('== warm-up not run: %s' % '; '.join(notes), flush=True)
            if ok:
                warmup(cfg, suite, to_run, out, exe)
        for case in cases:
            print('== %s' % case['name'], flush=True)
            why = skip_reason(cfg, case, vendor)
            if why:
                results.append({'case': case['name'], 'status': 'skip', 'why': why, 'runs': []})
                continue
            if mods_named(case):
                # refused here, not by an error in one_launch, so the suite's other cases and its report are kept
                results.append({'case': case['name'], 'status': 'refused',
                                'why': 'sets %s: tests never load mods' % ', '.join(mods_named(case)), 'runs': []})
                continue
            if not a.no_preflight:
                ok, notes, facts = preflight.check(cfg, out, history.last_driver(hist, cfg['name'], suite['name']))
                head['preflight'] += [n for n in notes if n not in head['preflight']]
                head.setdefault('facts', facts)
                if facts.get('driver'):
                    head['driver'] = facts['driver']
                if not ok:
                    results.append({'case': case['name'], 'status': 'refused', 'why': '; '.join(notes), 'runs': []})
                    continue
            runs, status = [], 'fail'
            tries = 1 + int(case.get('reruns', 0))
            if case.get('route') and 'route_waits_for_load' in case_expect(cfg, case):
                try:
                    lint = routelint.lint_file(machine.find_route(cfg, case['route']))
                except OSError:
                    lint = []
                if lint:
                    tries = 1        # the route file fails the timing check on every try: a rerun only costs time
                    print('   route timing: %s' % '; '.join('line %d %s' % x for x in lint[:2]), flush=True)
            for i in range(tries):
                case_dir = os.path.join(out, case['name'] if i == 0 else '%s_rerun%d' % (case['name'], i))
                ctx, res = one_launch(cfg, case, case_dir, exe, '%s_%s_%d' % (suite['name'], case['name'], i))
                expect = case_expect(cfg, case)
                if a.save_refs:
                    # saving references: this run becomes one, so it isn't judged against the old ones (a second reference
                    # could never be saved otherwise, nor new ones after a change meant to look different)
                    expect.pop('shots_match_ref', None)
                got = checks.run_all(ctx, expect)
                passed = all(ok for _, ok, _ in got)
                runs.append({'checks': got, 'exit': res['exit'], 'seconds': res['seconds'], 'dir': case_dir})
                for name, ok, detail in got:
                    print('   %s %s: %s' % ('ok ' if ok else 'BAD', name, detail), flush=True)
                if passed:
                    status = 'pass' if i == 0 else 'flaky'
                    if a.save_refs and case.get('route'):
                        saved = save_refs(case, res['shots'])
                        print('   reference screenshots %s' % ('saved to ' + saved if saved else 'not saved: no thumbnails'),
                              flush=True)
                    break
            notes = []
            if ctx.rec.present:
                f = history.facts(ctx.rec)
                notes = history.notes(f, history.last(hist, cfg['name'], suite['name'], case['name']))
                head.setdefault('driver', f.get('driver'))
                history.append({'time': now().isoformat(timespec='seconds'), 'machine': cfg['name'], 'suite': suite['name'],
                                'case': case['name'], 'passed': status in ('pass', 'flaky'), 'status': status, 'exe': exe,
                                'commit': head['build'], 'dir': runs[-1]['dir'], 'facts': f})
            results.append({'case': case['name'], 'status': status, 'runs': runs, 'notes': notes})
    path = report.write_suite(out, head, results)
    bad = [r['case'] for r in results if r['status'] in ('fail', 'refused')]
    print('\n%s\n%d case(s), %d not passed%s' % (path, len(results), len(bad), (': ' + ', '.join(bad)) if bad else ''))
    return 1 if bad else 0


WARMUP_ROUTE = 'smoke_continue.tt'


def warmup(cfg, suite, cases, out, exe):
    """One launch before the suite's cases, left out of the results: the first boot after a build (or after Windows dropped the game
    files from its cache) reads cold files, boots seconds later and can load an area in more parts, which shifts a route's timing
    (Kai, Dec 5: the first run of a session lost its first walk). Continues the first route case's save with smoke_continue.tt
    (or the suite's "warmup_route"), so the area's files are read too."""
    first = next((c for c in cases if c.get('route')), None)
    if not first:
        return
    # the save only: a case's own env and ini may be a fault on purpose (a crash, a freeze), which a warm-up must not have
    case = {k: v for k, v in first.items() if k in ('save_slot', 'saves', 'suite')}
    case.update(name='_warmup', route=suite.get('warmup_route') or WARMUP_ROUTE, timeout_s=420)
    print('== warm-up boot (left out of the results)', flush=True)
    try:
        ctx, res = one_launch(cfg, case, os.path.join(out, '_warmup'), exe, '%s__warmup' % suite['name'])
        print('   exit %s, %.0f s' % (res['exit'], res['seconds'] or 0), flush=True)
    except (OSError, ValueError) as e:      # a warm-up that can't run must not stop the suite: its cases say what is wrong
        print('   warm-up did not run: %s' % e, flush=True)


def shot_compare(dirs_a, dirs_b, names, out):
    """tools/perf/shot_diff.py over the sides' screenshot folders: (its text, names of the shots that differ, why nothing was
    compared or '' when pictures were compared). No pictures is "not checked", never a match."""
    if not dirs_a or not dirs_b:
        return '', [], 'no screenshots from %s' % ('either side' if not dirs_a and not dirs_b else
                                                   names[0] if not dirs_a else names[1])
    tool = os.path.join(machine.REPO, 'tools', 'perf', 'shot_diff.py')
    cmd = [sys.executable, '-I', tool, '--a'] + dirs_a[:2] + ['--b'] + dirs_b[:2] + ['--names'] + list(names) + \
          ['--out', os.path.join(out, 'diffs')]
    try:
        text = subprocess.run(cmd, capture_output=True, text=True, timeout=600).stdout
    except (OSError, subprocess.SubprocessError) as e:
        return 'shot_diff.py did not run: %r' % e, [], 'shot_diff.py did not run: %r' % e
    differ = [ln.split()[0] for ln in text.splitlines() if ln.rstrip().endswith('DIFFERS') and ln.split()]
    note = next((ln for ln in text.splitlines() if ln.startswith('PICTURES NOT CHECKED')), '')
    if not note and 'PICTURES CHECKED' not in text:
        note = 'shot_diff.py printed no result'
    return text, differ, note.replace('PICTURES NOT CHECKED: ', '')


def parse_env(s):
    out = {}
    for part in (s or '').split(';'):
        if part.strip():
            k, _, v = part.partition('=')
            if k.strip().upper() == 'NXRT_FS_MODS':
                raise ValueError('NXRT_FS_MODS: tests never load mods (every run gets an empty mod folder)')
            if not v:
                raise ValueError('%s has no value: an empty variable counts as not set (leave it out instead)' % k)
            out[k.strip()] = v
    return out


def cmd_ab(cfg, a):
    names = a.names.split(',') if isinstance(a.names, str) else a.names
    if len(names) != 2:
        raise ValueError('--names needs two names, e.g. off,on')
    env_a, env_b = parse_env(a.a), parse_env(a.b)
    exe_a, exe_b = builds.resolve_exe(a.exe_a, cfg['exe']), builds.resolve_exe(a.exe_b or a.exe_a, cfg['exe'])
    out = a.out or os.path.join(machine.out_root(cfg), 'ab', '%s_%s_vs_%s' % (stamp(), names[1], names[0]))
    os.makedirs(out, exist_ok=True)
    base = {'name': 'ab', 'route': a.route, 'save_slot': a.save_slot, 'profile': 'perf', 'timeout_s': a.timeout_s,
            'cold_cache': a.cold_cache}
    sides = [(names[0], env_a, exe_a), (names[1], env_b, exe_b)]
    recs = {0: [], 1: []}
    shots = {0: [], 1: []}
    facts = {0: [], 1: []}
    proof = [list(a.a_log or []), list(a.b_log or [])]   # log lines that show each side's own setting took effect
    held = []
    runs, stopped, n = [], '', 0
    head = {'names': names, 'a': a.a, 'b': a.b, 'exe_a': exe_a, 'exe_b': exe_b, 'route': a.route, 'save_slot': a.save_slot,
            'machine': cfg['name'], 'time': now().strftime('%Y-%m-%d %H:%M %Z')}
    route_path = machine.find_route(cfg, a.route) if a.route else ''
    # what the batch ran with, so combine_batches reads only like against like (an exe path alone says nothing about the build)
    head['identity'] = {'exe_a_sha': builds.file_sha256(exe_a), 'exe_b_sha': builds.file_sha256(exe_b), 'commit': builds.git_commit(),
                        'profile': base['profile'], 'route_sha': builds.file_sha256(route_path) if route_path else '',
                        'cold_cache': bool(a.cold_cache), 'driver': ''}
    lint = routelint.lint_file(machine.find_route(cfg, a.route)) if a.route else []
    head['route_notes'] = ['line %d %s' % (ln, why) for ln, why in lint]
    for note in head['route_notes']:
        print('route timing: %s' % note, flush=True)
    order = []
    for i in range(a.runs):                     # A B, B A, A B ...: drift over the session falls on both sides
        order += [0, 1] if i % 2 == 0 else [1, 0]
    order = [0, 1] * a.warmup + order   # both sides warm up: a build or switch of its own has cold caches of its own
    with launch.KeepAwake():
        for idx, side in enumerate(order):
            warm = idx < 2 * a.warmup
            if not a.no_preflight:
                ok, notes, _ = preflight.check(cfg, out)
                if not ok:
                    stopped = 'preflight refused the run: ' + '; '.join(notes)
                    break
            n += 1
            label = '%02d_%s%s' % (n, names[side], '_warmup' if warm else '')
            case = dict(base, env=sides[side][1])
            ctx, res = one_launch(cfg, case, os.path.join(out, label), sides[side][2], label)
            # a run counts only when its route ran to the end: exit 0 alone also comes from a window closed by hand
            done, done_why = checks.c_route_complete(ctx, True) if a.route else (True, '')
            used = (not warm) and res['exit'] == 0 and ctx.rec.present and not ctx.crash_text and done
            # a timed run whose window lost the foreground is left out (Kai, Dec 8 2026: tests keep the focus)
            lost = res.get('focus_lost_s', 0) > 0
            if warm:
                why = 'warm-up'
            elif used and lost:
                used = False
                why = 'window lost the focus %d times (%.0f s)' % (res.get('focus_losses', 0), res['focus_lost_s'])
            elif used:
                why = ''
            elif res['exit'] == 0 and not ctx.rec.present and not ctx.crash_text:
                why = ('no run record (a build from before 0.4.0 writes none; else the record path or the disk)%s: nothing to measure'
                       % ('' if done else '; ' + done_why))
            elif res['exit'] == 0 and ctx.rec.present and not ctx.crash_text:
                why = done_why
            else:
                why = 'exit %s%s' % (res['exit'], '' if done else ': ' + done_why)
            if used and proof[side]:
                # the side's own setting must show in its log (an "on" line): a side whose switch never ran is not that side
                ok, detail = checks.c_log_contains(ctx, proof[side])
                if not ok:
                    used, why = False, 'its setting did not show: %s' % detail
            if used and a.min_draws > 0:
                # a route that ends with exit 0 on the title screen (presses lost, a load missed) never measured play
                ok, detail = runfacts.reached_play(ctx.rec, a.min_draws)
                if ok is False:
                    used, why = False, detail
            if used:
                facts[side].append(runfacts.display(ctx.log_text()))
                h = runfacts.vsync_held(ctx.log_text(), ctx.rec)
                if h and h not in held:
                    held.append(h)
            runs.append({'n': n, 'side': names[side], 'exit': res['exit'], 'used': used, 'why': why, 'dir': os.path.join(out, label)})
            print('%s: exit %s%s' % (label, res['exit'], '' if used else ' (left out: %s)' % why), flush=True)
            if used:
                recs[side].append(ctx.rec)
                shots[side].append(res['shots'])
            pairs = min(len(recs[0]), len(recs[1]))
            if not warm and idx % 2 == 1 and pairs >= 1:   # after each pair
                stop, why_stop = abstats.should_stop(abstats.compare(recs[0], recs[1]), pairs, a.min_pairs, a.stop_on_gain)
                if stop:
                    stopped = why_stop
                    break
    rows = abstats.compare(recs[0], recs[1])
    shot_text, differ, unchecked = shot_compare(shots[0], shots[1], names, out)
    word, reasons = abstats.verdict(rows, differ, unchecked)
    head['pictures'] = 'NOT CHECKED: ' + unchecked if unchecked else 'checked'
    # the whole scene's frames are not in the gauge when it ran past its ring (runtime/src/diag/gauge.cpp): fps of the tail only
    cut = sorted({'%s %s' % (names[sd], sc) for sd in (0, 1) for rec in recs[sd] for sc, e in rec.scenes().items() if e.get('truncated')})
    head['truncated_scenes'] = cut
    if cut:
        reasons.append('scene longer than the gauge keeps, fps and hitches cover its last frames only: %s' % ', '.join(cut[:4]))
    head['verdict_numbers'] = word
    if not (stopped and word == 'worse'):   # an early stop on "worse" stands: more runs would only cost time
        word, reasons = abstats.too_few(word, reasons, len(recs[0]), len(recs[1]))
    head['stopped'] = stopped
    # like against like: the sides may differ only in what the A/B is about (their own variables, or the exe)
    about = set(env_a) | set(env_b)
    # a side with no used runs has no settings to compare: its runs' reasons say why (an old build writes no run record)
    unlike = runfacts.settings_mismatch(recs[0], recs[1], about) if recs[0] and recs[1] else []
    # the display may differ on purpose (an A/B of the upscaler, render size or present mode, or another build): named, not judged
    shown = runfacts.display_mismatch(facts[0], facts[1])
    head['unlike'] = unlike
    head['display_differs'] = shown
    head['vsync_held'] = held
    head['proof'] = proof
    head['identity']['driver'] = next((r.driver() for sd in (0, 1) for r in recs[sd] if r.driver()), '')
    if not recs[0] or not recs[1]:
        empty = [names[i] for i in (0, 1) if not recs[i]]
        word = 'no runs'
        reasons = ['%s %s no used runs (%s)' % (' and '.join(empty), 'have' if len(empty) > 1 else 'has',
                                                 'stopped: ' + stopped if stopped and not runs else 'each run\'s reason is in the table')]
    elif unlike:
        word = 'invalid'
        reasons = ['the sides ran with other settings besides the ones compared: %s' % '; '.join(unlike[:6])] + reasons
    if shown:
        reasons.append('the sides showed a different display (fine only when that is what the A/B is about): %s' % '; '.join(shown))
    if held:
        reasons.append('frame rate held by vsync in some runs (play settings): %s' % held[0])
    if not proof[0] and not proof[1] and (env_a or env_b):
        reasons.append('no --a-log/--b-log line was given, so nothing showed that each side\'s setting took effect')
    stats = abstats.stats_summary(rows)
    head['rows'] = rows
    path = report.write_ab(out, head, abstats.markdown(rows, tuple(names)), word, reasons, runs, shot_text, stats)
    print('\n%s\nverdict: %s. %s\n%s' % (path, word, ' '.join(reasons), ' '.join(stats)))
    return 0 if recs[0] and recs[1] else 1


def combine_batches(batches):
    """combine_batches_words(batches), then no merge on pictures that were never compared or on a scene measured on its tail only."""
    unchecked, cut = [], []
    word, lines = _combine(batches, unchecked, cut)
    if (word.startswith('merges') or word == 'needs a second batch') and (unchecked or cut):
        if unchecked:
            return 'pictures not checked', lines + ['- merge rule part 1 needs exact pictures: none were compared in %s (rerun with screenshots on both sides, or compare by hand and say so in the PR)' % ', '.join(unchecked)]
        return 'scene truncated', lines + ['- a scene ran past the gauge ring (65,535 frames): its fps and hitches cover the tail only (%s); split the scene or shorten it' % ', '.join(cut)]
    return word, lines


def _combine(batches, unchecked, cut):
    """The merge rule (CLAUDE.md section 1) over several A/B batches: [(summary dict, folder)] -> (word, lines).

    Part 1: no batch worse or not exact on any machine. Part 2: a clear gain in some batch, or every batch leaning the same way, on
    two machines where possible, plus a measured benefit besides fps (the tool can't see that: the PR has to name it)."""
    lines, words, machines, sides = [], [], set(), set()
    drivers, builds_by_machine = {}, {}
    for summ, folder in batches:
        head = summ.get('head', {})
        word = summ.get('verdict', '?')
        words.append(word)
        machines.add(head.get('machine', '?'))
        ident = head.get('identity') or {}
        # the same two sides: settings, whether the exes differ, profile and cold-cache mode. Each PC builds its own exe, so the
        # exe and route hashes are compared within a machine only (below), never across machines
        ea, eb = ident.get('exe_a_sha') or head.get('exe_a', ''), ident.get('exe_b_sha') or head.get('exe_b', '')
        sides.add((head.get('a', ''), head.get('b', ''), ea != eb, ident.get('profile', ''), ident.get('cold_cache', False)))
        builds_by_machine.setdefault(head.get('machine', '?'), set()).add((ea, eb, ident.get('route_sha', '')))
        if head.get('truncated_scenes'):
            cut.append(head.get('machine', '?') + ' ' + head.get('time', ''))
        drivers.setdefault(head.get('machine', '?'), set()).add(ident.get('driver', ''))
        if str(head.get('pictures', '')).startswith('NOT CHECKED'):
            unchecked.append(head.get('machine', '?') + ' ' + head.get('time', ''))
        used = sum(1 for r in summ.get('runs', []) if r.get('used'))
        lines.append('- %s, %s: **%s** (%d used runs) %s  `%s`' % (head.get('machine', '?'), head.get('time', ''), word, used,
                                                                   ' '.join(summ.get('reasons', [])[:2]), folder))
    if len(sides) > 1:
        lines.append('- the batches did not compare the same sides (other --a/--b or builds): read them separately')
        return 'unlike batches', lines
    for m, bs in sorted(builds_by_machine.items()):
        if len(bs) > 1:
            lines.append('- %s: its batches ran other exes or another route file (hashes differ): read them separately' % m)
            return 'unlike batches', lines
    for m, ds in sorted(drivers.items()):
        if len(ds - {''}) > 1:
            lines.append('- %s: its batches ran on different GPU drivers (%s): numbers may not compare' % (m, ', '.join(sorted(ds - {''}))))
    if 'invalid' in words:
        return 'invalid batch', lines + ['- a batch ran its sides with other settings besides the ones compared: rerun it']
    if any(w in ('worse', 'not exact') for w in words):
        return 'no merge', lines + ['- part 1 fails: a batch is worse beyond noise or its pictures differ']
    if 'no runs' in words:
        return 'invalid batch', lines + ['- a batch has a side with no used runs: read its runs\' reasons (crashes, a missing --a-log/--b-log '
                                         'line, a build without a run record) before reading anything else']
    if 'too few runs' in words:
        return 'too few runs', lines + ['- a batch has fewer than %d used runs a side: rerun it with more runs' % abstats.MIN_RUNS]
    if 'check' in words:
        return 'run again', lines + ['- a batch has one scene worse with the ranges apart: run that batch again before reading it']
    if 'gain' in words:
        return 'merges on a clear gain', lines + ['- part 2: a clear gain (ranges apart) with no batch worse; say so in the PR']
    if len(words) >= 2 and all(w == 'leans' for w in words):
        where = 'on %d machines' % len(machines) if len(machines) > 1 else 'on one machine only (two where possible)'
        return ('merges on a consistent lean, if the PR shows a measured benefit besides fps',
                lines + ['- part 2: every batch leans B %s; the PR must name fewer copies, barriers or dispatches, less video memory, '
                         'fewer registers or a larger gain on weaker hardware' % where])
    if len(words) < 2 and words == ['leans']:
        return 'needs a second batch', lines + ['- one batch leaning is not enough: run another batch or the other machine']
    return 'no merge', lines + ['- neither a clear gain nor the same lean in every batch: the switch should be removed']


def cmd_combine(cfg, a):
    """The merge rule's reading of several A/B batches (testrun.py ab output folders, from one PC or several)."""
    batches = []
    for d in a.folders:
        path = os.path.join(d, 'summary.json') if os.path.isdir(d) else d
        with open(path, encoding='utf-8') as f:
            batches.append((json.load(f), os.path.dirname(os.path.abspath(path))))
    word, lines = combine_batches(batches)
    print('\n'.join(lines))
    print('\nmerge rule over %d batch(es): %s' % (len(batches), word))
    return 0


def cmd_lint(cfg, a):
    """Route timing that only works on a warm boot (routelint.py): exit 1 when there is some."""
    bad = 0
    for name in a.routes:
        path = machine.find_route(cfg, name)
        issues = routelint.lint_file(path)
        print('%s: %s' % (path, 'fine' if not issues else '%d problem(s)' % len(issues)))
        for n, why in issues:
            print('   line %d %s' % (n, why))
        bad += bool(issues)
    return 1 if bad else 0


def cmd_queue(cfg, a):
    if a.qcmd == 'add':
        print(queue.add(a.rest))
        return 0
    if a.qcmd == 'list':
        for p in queue.pending():
            print(os.path.basename(p), read_json(p).get('args'))
        return 0

    def handler(args):
        if a.machine and '--machine' not in args:
            args = ['--machine', a.machine] + list(args)
        try:
            code = main(args)
        except SystemExit as e:   # argparse on a bad job: that job fails, the queue goes on
            code = e.code if isinstance(e.code, int) else 2
        return code == 0, 'exit %s' % code
    for name, ok, note in queue.run(handler):
        print('%s: %s (%s)' % (name, 'ok' if ok else 'FAILED', note))
    if queue.stop_requested():
        print('stopped: %s exists' % os.path.join(queue.QDIR, 'STOP'))
    return 0


def cmd_preflight(cfg, a):
    ok, notes, facts = preflight.check(cfg, machine.out_root(cfg) if os.path.isdir(machine.out_root(cfg)) else machine.REPO)
    print('machine %s (%s)' % (cfg['name'], cfg['_file'] or 'no machine.json: defaults'))
    print('ready' if ok else 'NOT ready')
    for n in notes:
        print('  ' + n)
    print(json.dumps(facts, indent=1))
    for k in ('exe', 'base_ini', 'saves'):
        print('%-9s %s %s' % (k, cfg[k], '' if os.path.exists(cfg[k]) else '(MISSING)'))
    return 0 if ok else 2


def cmd_list(cfg, a):
    for p in sorted(os.listdir(SUITES)):
        if p.endswith('.json'):
            s = load_suite(p[:-5])
            print('%s (%d cases): %s' % (s['name'], len(s['cases']), s['description']))
            if a.verbose:
                for c in s['cases']:
                    print('    %-28s %s' % (c['name'], c.get('about', '')))
    return 0


def cmd_build_cache(cfg, a):
    if a.src:
        print(builds.cache(a.src, a.name))
    for b in builds.listing():
        print('%-20s %s  %s  from %s' % (b['name'], b.get('commit', ''), b.get('time', ''), b.get('source', '')))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--machine', help='machine.json to use (default work/tests/machine.json)')
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('run', help='run a suite')
    r.add_argument('suite')
    r.add_argument('--case', action='append', help='only cases whose name matches this pattern (repeatable)')
    r.add_argument('--exe', default='', help='an exe path or build:<name> (default: machine.json exe)')
    r.add_argument('--out', default='')
    r.add_argument('--no-preflight', action='store_true')
    r.add_argument('--warmup', type=int, default=1, choices=(0, 1),
                   help='1 (default): one launch before the cases, left out of the results, so the first case does not boot cold')
    r.add_argument('--save-refs', action='store_true',
                   help='keep the screenshots of each passing route case as a reference run on this PC (work/tests/refs)')
    b = sub.add_parser('ab', help='A against B on a route, alternating, with early stopping on a clear loss')
    b.add_argument('--a', default='', help='side A environment: NAME=value;NAME=value (empty: the ini as it is)')
    b.add_argument('--b', default='')
    b.add_argument('--names', default='A,B')
    b.add_argument('--exe-a', default='')
    b.add_argument('--exe-b', default='')
    b.add_argument('--route', default='perf_walk.tt')
    b.add_argument('--save-slot', default='000')
    b.add_argument('--runs', type=int, default=5, help='runs a side at most')
    b.add_argument('--warmup', type=int, default=1)
    b.add_argument('--min-pairs', type=int, default=3, help='pairs before an early stop may happen')
    b.add_argument('--stop-on-gain', action='store_true', help='also stop early when the gain is clear')
    b.add_argument('--cold-cache', action='store_true')
    b.add_argument('--timeout-s', type=int, default=900)
    b.add_argument('--out', default='')
    b.add_argument('--no-preflight', action='store_true')
    b.add_argument('--a-log', action='append', default=[],
                   help='a log text every used run of side A must contain: its setting\'s "on" (or "off") line (repeatable)')
    b.add_argument('--b-log', action='append', default=[], help='the same for side B')
    b.add_argument('--min-draws', type=int, default=runfacts.PLAY_DRAWS,
                   help='a used run must reach this many draws in a frame (play; the title screen draws a few dozen); 0: no check')
    q = sub.add_parser('queue', help='the overnight queue')
    q.add_argument('qcmd', choices=['add', 'run', 'list'])
    q.add_argument('rest', nargs=argparse.REMAINDER, help='for add: the testrun.py arguments of the job')
    cb = sub.add_parser('combine', help='the merge rule over several A/B batches (their output folders, any PCs)')
    cb.add_argument('folders', nargs='+')
    sub.add_parser('preflight', help='is this PC ready for a run, and is machine.json right')
    lr = sub.add_parser('lint', help='routes whose timing only works on a warm boot (moves before @loaded, @at timed from launch)')
    lr.add_argument('routes', nargs='+')
    li = sub.add_parser('list', help='the suites (and with -v their cases)')
    li.add_argument('-v', '--verbose', action='store_true')
    bc = sub.add_parser('build-cache', help='copy a release folder into work/builds/<name>, or list the cached builds')
    bc.add_argument('src', nargs='?', default='')
    bc.add_argument('--name', default='')
    a = ap.parse_args(argv)
    cfg = {} if a.cmd == 'combine' else machine.load(a.machine)   # combine only reads result folders: any PC, no machine file
    fn = {'run': cmd_run, 'ab': cmd_ab, 'queue': cmd_queue, 'preflight': cmd_preflight, 'list': cmd_list, 'lint': cmd_lint,
          'build-cache': cmd_build_cache, 'combine': cmd_combine}[a.cmd]
    try:
        return fn(cfg, a)
    except (FileNotFoundError, FileExistsError, ValueError) as e:
        print('cannot run: %s' % e)
        return 2


if __name__ == '__main__':
    sys.exit(main())
