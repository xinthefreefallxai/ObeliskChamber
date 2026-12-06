# SPDX-License-Identifier: GPL-3.0-or-later
"""Starts the game for one run and waits for it, with everything a run needs set through the environment.

Same conventions as tools/perf/ab_run.ps1: the game runs in the run folder (its caches and mods), `--ini` names the run's ini copy and
`--log` its own log; NXRT_<SECTION>_<KEY> variables set any ini key for this run only (the environment wins over the ini).
"""
import ctypes
import os
import subprocess
import time

# exit codes of a scripted run (runtime/docs/CONFIG_DEV.md, [test] script)
EXIT_NAMES = {0: 'pass', 1: 'fail', 2: 'script error', 4: 'crash', 5: 'freeze', 6: 'ended early', 124: 'wall timeout', 3: 'cpu not supported'}


class KeepAwake:
    """No display or system sleep while runs go (a display that went off once paused a whole overnight queue for 5 hours)."""
    ES_CONTINUOUS, ES_SYSTEM_REQUIRED, ES_DISPLAY_REQUIRED = 0x80000000, 0x00000001, 0x00000002

    def __enter__(self):
        try:
            ctypes.windll.kernel32.SetThreadExecutionState(self.ES_CONTINUOUS | self.ES_SYSTEM_REQUIRED | self.ES_DISPLAY_REQUIRED)
        except (AttributeError, OSError):
            pass
        return self

    def __exit__(self, *a):
        try:
            ctypes.windll.kernel32.SetThreadExecutionState(self.ES_CONTINUOUS)
        except (AttributeError, OSError):
            pass


def game_running(exe_name='ObeliskChamber.exe'):
    try:
        out = subprocess.run(['tasklist', '/FI', 'IMAGENAME eq %s' % exe_name, '/NH'], capture_output=True, text=True, timeout=20).stdout
        return exe_name.lower() in out.lower()
    except (OSError, subprocess.SubprocessError):
        return False


# Output files the game writes relative to its working folder (the run folder): given relative, they go into the case folder instead,
# so back-to-back runs don't overwrite each other's (frame times, sampling profiler stacks).
CASE_FILES = ('NXRT_DIAG_FRAME_CSV', 'NXRT_PROF_SAMPLE_OUT')


def run(cfg, exe, ini, case_dir, env_extra, timeout_s, run_tag):
    """One launch. Returns a dict: exit code (None when stopped at the timeout), seconds, paths of the log and the run record."""
    log = os.path.join(case_dir, 'ObeliskChamber.log')
    events = os.path.join(case_dir, 'run_events.jsonl')
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith('NXRT_')}   # nothing left over from the shell
    env.update({k: str(v) for k, v in cfg.get('env', {}).items()})
    base = {
        'NXRT_LOG': log,                                   # an ini's [log] path wins over --log; the environment wins over both
        'NXRT_DIAG_RUN_EVENTS': events,
        'NXRT_TEST_OUT': os.path.join(case_dir, 'tt'),
        'NXRT_TEST_SHOT_DIR': os.path.join(case_dir, 'shots'),
        'NXRT_GFX_SCREENSHOT_THUMB': 'true',               # tools/perf/shot_diff.py and the blank check read the thumbnails
        'NXRT_INPUT_JC2_MOUSE': 'off',                     # the PC mouse over the window would move the menus' cursor under the presses
    }
    env.update(base)
    for k, v in env_extra.items():
        v = str(v).replace('{run}', run_tag).replace('{case_dir}', case_dir)
        if v == '':
            env.pop(k, None)                               # the runtime counts an empty variable as not set anyway
        else:
            env[k] = v
    for k in CASE_FILES:        # a relative output file goes into the case folder, not the run folder every run shares
        if k in env and not os.path.isabs(env[k]):
            env[k] = os.path.join(case_dir, env[k])
    with open(os.path.join(case_dir, 'env.txt'), 'w', encoding='utf-8') as f:
        for k in sorted(env):
            if k.startswith('NXRT_'):
                f.write('%s=%s\n' % (k, env[k]))
    t0 = time.time()
    p = subprocess.Popen([exe, '--ini', ini, '--log', log], cwd=cfg['run_dir'], env=env)
    try:
        code = p.wait(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        p.kill()
        try:
            p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            pass
        code = None
    # a code above 255 from Windows (0xC0000005 ...) is an unhandled crash the handler did not catch
    return {'exit': code, 'seconds': time.time() - t0, 'log': log, 'events': events,
            'tt': os.path.join(case_dir, 'tt'), 'shots': os.path.join(case_dir, 'shots')}
