# SPDX-License-Identifier: GPL-3.0-or-later
"""What a run really ran with and where it got to, read from its log and run record, so a comparison can't silently mix unlike runs.

Each item here comes from a run that "passed" without testing what it was meant to (Dec 2026):
- `reached_play`: a run that never left the title screen (presses lost, a load missed) still ends its route with exit 0. Play draws
  hundreds to thousands of things a frame; the title screen and loading screens a few dozen. The run record's telemetry carries the
  draws of the last frame once a second (`tel` "draws").
- `vsync_held`: an "uncapped" run held at the display's refresh by vsync (the play settings' vsync wins over the ini). The runtime
  warns ("at most N fps are shown"), and the frame times sit at the refresh interval.
- `display`: the swapchain size and present mode, and the upscaler's render and output size, as the runtime logged them: both sides of
  an A/B must match, beside the setting the A/B is about.
"""
import re
import statistics

SWAPCHAIN = re.compile(r'swapchain (\d+)x(\d+), \d+ images, .*?present mode (\S+?)(?:,|\s|$)')
UPSCALE = re.compile(r'\] (?:[\w.]+: )?(\w[\w .]*?): render (\d+)x(\d+) -> (\d+)x(\d+), depth')   # dlss, FSR 3.1.x, XeSS 2.0.1, ...
VSYNC_CAP = re.compile(r'vsync is on and the display refreshes at (\d+) Hz: at most (\d+) fps are shown')

PLAY_DRAWS = 200            # fewer than this in every telemetry sample: never in play (the title screen draws a few dozen)


def draws(rec):
    """The draws of the last frame at each telemetry sample, in order ([] for a record from before the field existed)."""
    return [e['draws'] for e in rec.of('tel') if isinstance(e.get('draws'), (int, float))]


def reached_play(rec, min_draws=PLAY_DRAWS):
    """(ok, detail). ok is None when the record has no draws figure (an older build): unknown, not a failure."""
    d = draws(rec)
    if not d:
        return None, 'no draws in the telemetry (a build from before Dec 9 2026, or telemetry off)'
    if not any(d):
        # no frame counted its draws at all: the path that counts them is off ([display] unpaced_loading = false), not the title
        return None, 'the draws figure stayed 0 in every telemetry sample (not counted with [display] unpaced_loading = false)'
    top = max(d)
    busy = sum(1 for x in d if x >= min_draws)
    if top < min_draws:
        return False, 'never reached play: at most %d draws a frame in %d telemetry samples (play draws %d or more)' % (top, len(d), min_draws)
    return True, '%d of %d telemetry samples in play (%d draws or more), at most %d' % (busy, len(d), min_draws, top)


def median_frame_ms(rec):
    vals = [e['median_ms'] for e in rec.of('fps') if isinstance(e.get('median_ms'), (int, float))]
    return statistics.median(vals) if vals else None


def vsync_held(log_text, rec):
    """'' or why the run looks held at the display's refresh: the runtime's warning, or median frames at the refresh interval."""
    m = VSYNC_CAP.search(log_text or '')
    if not m:
        return ''
    hz = float(m.group(1))
    med = median_frame_ms(rec)
    if med and abs(med - 1000.0 / hz) <= 0.03 * 1000.0 / hz:
        return 'held at the %d Hz refresh by vsync: median frame %.2f ms (the runtime warned "at most %s fps are shown")' % (hz, med, m.group(2))
    return 'vsync is on at %d Hz (the runtime warned "at most %s fps are shown"); median frame %s' % (
        hz, m.group(2), '%.2f ms' % med if med else 'unknown')


def display(log_text):
    """{'swapchain': 'WxH', 'present': mode, 'upscaler': name, 'render': 'WxH', 'output': 'WxH'}: the first of each in the log."""
    out = {}
    m = SWAPCHAIN.search(log_text or '')
    if m:
        out['swapchain'] = '%sx%s' % (m.group(1), m.group(2))
        out['present'] = m.group(3)
    m = UPSCALE.search(log_text or '')
    if m:
        out['upscaler'] = m.group(1).strip()
        out['render'] = '%sx%s' % (m.group(2), m.group(3))
        out['output'] = '%sx%s' % (m.group(4), m.group(5))
    return out


def display_mismatch(facts_a, facts_b, about=()):
    """['key: A vs B'] for display facts that differ between two sides (keys named in `about` are the A/B's own subject)."""
    out = []
    for k in ('swapchain', 'present', 'upscaler', 'render', 'output'):
        if k in about:
            continue
        va = sorted({f.get(k) for f in facts_a if f.get(k)})
        vb = sorted({f.get(k) for f in facts_b if f.get(k)})
        if va and vb and va != vb:
            out.append('%s: %s vs %s' % (k, '/'.join(va), '/'.join(vb)))
    return out


def given_settings(rec):
    """{'section.key' or 'env.NXRT_NAME': value} of every setting the run was given, from the manifest: ini lines by section and key,
    environment variables by name (the runtime can't tell section from key in a name). Profile values are left out: both sides have
    the same profile, and the runtime lists a profile value only where the environment doesn't set the key, which the variables cover.
    None for a record from before the manifest listed settings."""
    man = rec.manifest or {}
    if 'settings' not in man:
        return None
    return {'%s.%s' % (s.get('s'), s.get('k')): s.get('v') for s in man['settings']
            if isinstance(s, dict) and s.get('src') != 'profile'}


# set by the runner per run (paths, salts), never a difference between the sides
PER_RUN = {'fs.save_dir', 'play.controls', 'env.nxrt_log', 'env.nxrt_diag_run_events', 'env.nxrt_test_script', 'env.nxrt_test_out', 'env.nxrt_test_shot_dir',
           'env.nxrt_fs_save_dir', 'env.nxrt_fs_mods', 'env.nxrt_nvn_spirv_salt', 'env.nxrt_nvn_pipeline_cache', 'env.nxrt_nvn_pipeline_keys', 'env.nxrt_nvn_bc7_cache',
           'env.nxrt_gfx_own_spirv_salt', 'env.nxrt_gfx_own_pipeline_cache',
           'env.nxrt_prof_sample_out', 'env.nxrt_diag_frame_csv', 'env.nxrt_test_wall_timeout_s'}


def settings_mismatch(recs_a, recs_b, about=()):
    """Given settings that differ between the two sides, other than the variables the A/B sets itself (`about`: NXRT_ names) and
    the runner's per-run paths: ['key: A vs B']. A sandbox ini that differs (another -exe-b folder's ini, a hand edit) shows here."""
    skip = {'env.' + k.lower() for k in about} | PER_RUN

    if any(given_settings(r) is None for r in list(recs_a) + list(recs_b)):
        return []   # an older build on a side: its settings aren't listed, so they can't be compared
    def side(recs):
        vals = {}
        for r in recs:
            for k, v in given_settings(r).items():
                vals.setdefault(k.lower(), set()).add(str(v))
        return vals
    a, b = side(recs_a), side(recs_b)
    out = []
    for k in sorted(set(a) | set(b)):
        if k in skip:
            continue
        va, vb = a.get(k, {'(not set)'}), b.get(k, {'(not set)'})
        if va != vb:
            out.append('%s: %s vs %s' % (k, '/'.join(sorted(va)), '/'.join(sorted(vb))))
    return out
