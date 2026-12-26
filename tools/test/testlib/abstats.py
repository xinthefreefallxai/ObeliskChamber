# SPDX-License-Identifier: GPL-3.0-or-later
"""A against B from run records: per-scene medians and ranges, the merge rule's verdict (CLAUDE.md section 1), and early stopping.

Each side is a list of runrecord.RunRecord, one per run that passed. A metric is "apart" when the two sides' ranges (min..max) do not
overlap, which is the bar the merge rule uses; overlapping ranges are noise however far the medians are.

Next to that, each row carries statistics for reading (they don't change the verdict, which stays the merge rule's): a two-sided
Mann-Whitney test (p: how often a split of the same runs into two sides differs as much by chance), a 95% bootstrap interval of the
median difference in percent, the runs' spread (coefficient of variation) and how many runs a side it would take to see a 1% change.
"""
import itertools
import math
import random
import statistics

# metric: (label, higher is better)
SCENE_METRICS = [
    ('fps', 'mean fps', True),
    ('low1', '1% low fps', True),
    ('worst_ms', 'worst frame ms', False),
    ('replay_ms', 'render thread replay ms', False),
    ('over50', 'frames over 50 ms', False),
]


def _side_values(records, get):
    out = []
    for r in records:
        v = get(r)
        if isinstance(v, (int, float)):
            out.append(float(v))
    return out


def _u(a, b):
    """Mann-Whitney U of a against b: pairs where a's value is higher, ties counted as a half"""
    return sum(1.0 if x > y else 0.5 if x == y else 0.0 for x in a for y in b)


def mann_whitney_p(a, b, max_exact=20000, samples=20000):
    """Two-sided p of the Mann-Whitney test: the share of the splits of all runs into sides of these sizes whose U is at least as far
    from its middle as the real one. Every split when there are at most max_exact (up to 8 + 8 runs: 12,870), otherwise a seeded random sample.
    None with fewer than two runs a side. With 3 + 3 runs the smallest p possible is 0.10, with 5 + 5 0.008: few runs can't show much."""
    if len(a) < 2 or len(b) < 2:
        return None
    pool = list(a) + list(b)
    na, n = len(a), len(a) + len(b)
    mid = na * len(b) / 2.0
    real = abs(_u(a, b) - mid) - 1e-9

    def far(idx):
        s = set(idx)
        return abs(_u([pool[i] for i in idx], [pool[i] for i in range(n) if i not in s]) - mid) >= real

    if math.comb(n, na) <= max_exact:
        splits = list(itertools.combinations(range(n), na))
        return sum(1 for idx in splits if far(idx)) / len(splits)
    rng = random.Random(1234)
    hits = sum(1 for _ in range(samples) if far(rng.sample(range(n), na)))
    return (hits + 1) / (samples + 1)


def bootstrap_ci_pct(a, b, reps=2000, seed=1234):
    """95% interval of (median B - median A) / median A in percent, from resampling each side's runs (seeded: the same runs give the
    same interval). None with fewer than two runs a side or a zero median."""
    if len(a) < 2 or len(b) < 2 or not statistics.median(a):
        return None
    rng = random.Random(seed)
    out = []
    for _ in range(reps):
        ma = statistics.median(rng.choices(a, k=len(a)))
        mb = statistics.median(rng.choices(b, k=len(b)))
        if ma:
            out.append((mb - ma) / ma * 100.0)
    if not out:
        return None
    out.sort()
    return out[int(0.025 * (len(out) - 1))], out[int(0.975 * (len(out) - 1))]


def cv_pct(a, b):
    """The runs' spread: the pooled standard deviation of both sides in percent of A's mean (None with fewer than two runs a side)"""
    if len(a) < 2 or len(b) < 2 or not statistics.mean(a):
        return None
    var = ((len(a) - 1) * statistics.variance(a) + (len(b) - 1) * statistics.variance(b)) / (len(a) + len(b) - 2)
    return math.sqrt(var) / abs(statistics.mean(a)) * 100.0


def runs_needed(cv, effect_pct=1.0, alpha=0.05, power=0.8):
    """Runs a side to see a change of effect_pct with this spread (two-sided test at alpha, with this power; the normal
    approximation, 2 (z_a + z_b)^2 cv^2 / effect^2). None without a spread; at least 2."""
    if cv is None:
        return None
    nd = statistics.NormalDist()
    z = nd.inv_cdf(1 - alpha / 2) + nd.inv_cdf(power)
    return max(2, math.ceil(2 * z * z * cv * cv / (effect_pct * effect_pct)))


def compare_values(a, b, higher_is_better):
    """{'a': (median, lo, hi, n), 'b': ..., 'delta_pct', 'apart', 'direction': 'better'|'worse'|'same', 'p', 'ci_pct', 'cv_pct',
    'runs_1pct'} for B against A"""
    if not a or not b:
        return None
    ma, mb = statistics.median(a), statistics.median(b)
    delta = (mb - ma) / ma * 100.0 if ma else 0.0
    apart = max(a) < min(b) or max(b) < min(a)
    if mb == ma:
        direction = 'same'
    else:
        direction = 'better' if (mb > ma) == higher_is_better else 'worse'
    cv = cv_pct(a, b)
    return {'a': (ma, min(a), max(a), len(a)), 'b': (mb, min(b), max(b), len(b)), 'delta_pct': delta, 'apart': apart,
            'direction': direction, 'p': mann_whitney_p(a, b), 'ci_pct': bootstrap_ci_pct(a, b), 'cv_pct': cv,
            'runs_1pct': runs_needed(cv)}


def compare(recs_a, recs_b):
    """[{'scene', 'metric', 'label', ...compare_values}] for every scene both sides measured, then whole-run rows (loads, hitches)."""
    rows = []
    scenes = []
    for r in recs_a + recs_b:
        for name in r.scenes():
            if name not in scenes:
                scenes.append(name)
    for sc in scenes:
        for key, label, hib in SCENE_METRICS:
            c = compare_values(_side_values(recs_a, lambda r: r.scenes().get(sc, {}).get(key)),
                               _side_values(recs_b, lambda r: r.scenes().get(sc, {}).get(key)), hib)
            if c:
                c.update({'scene': sc, 'metric': key, 'label': label})
                rows.append(c)
    whole = [
        ('loads_s', 'all loads s', False, lambda r: sum(e.get('s', 0) for e in r.loads()) if r.loads() else None),
        ('first_frame_s', 'first frame s', False, lambda r: r.first_frame_s()),
        ('hitches', 'hitch lines', False, lambda r: r.count('hitch') if r.present else None),
        ('peak_ws_mb', 'peak working set MB', False, lambda r: (r.end or {}).get('peak_ws_mb')),
    ]
    for key, label, hib, get in whole:
        c = compare_values(_side_values(recs_a, get), _side_values(recs_b, get), hib)
        if c:
            c.update({'scene': '(run)', 'metric': key, 'label': label})
            rows.append(c)
    return rows


MIN_RUNS = 3      # used runs a side before a batch gets a verdict: with 2, one slow run or one odd picture decides it
PRIMARY = ('fps', 'low1')          # the merge rule's numbers per scene; the rest of the table is shown, not judged
RUN_PRIMARY = ('loads_s', 'hitches')


def _worse(rows):
    """(scenes with a primary metric worse beyond noise, whole-run primary rows worse beyond noise, number of scenes)"""
    scenes = {r['scene'] for r in rows if r['scene'] != '(run)'}
    bad_scenes = sorted({r['scene'] for r in rows if r['metric'] in PRIMARY and r['apart'] and r['direction'] == 'worse'})
    bad_run = [r for r in rows if r['metric'] in RUN_PRIMARY and r['apart'] and r['direction'] == 'worse']
    return bad_scenes, bad_run, len(scenes)


def verdict(rows, shots_differ=None, pictures_unchecked=''):
    """The merge rule's reading of one batch: (word, reasons).

    Judged on the merge rule's numbers only: each scene's mean fps and 1% low, the whole run's load time and hitches (worst frame,
    replay ms and the rest are in the table for reading). With several metrics in each of several scenes, one of them lands "apart"
    by chance now and then, so one scene alone is not called worse:
    "worse": two or more scenes (or the only scene, or loads or hitches) worse with the ranges apart; "check": one scene of several
    worse with the ranges apart (run it again); "gain": nothing worse and a scene's mean fps or 1% low better with the ranges apart;
    "leans": every scene's mean fps median is at least A's (a second batch or machine must lean the same way before it counts, and
    the change needs a measured benefit besides fps); "noise": none of these. Pictures that differ make it "not exact" whatever the
    numbers say, unless the change is meant to look different (the PR has to say so). Pictures that were never compared (no
    screenshots on a side, none in common) are named in the reasons: that is "not checked", never "exact"; the word stays the
    numbers' word and combine_batches refuses to merge on it."""
    reasons = []
    if pictures_unchecked:
        reasons.append('PICTURES NOT CHECKED (%s): the batch is not shown exact' % pictures_unchecked)
    if shots_differ:
        reasons.append('pictures differ beyond run-to-run noise: %s' % ', '.join(shots_differ[:5]))
    bad_scenes, bad_run, n_scenes = _worse(rows)
    worse_rows = [r for r in rows if r['apart'] and r['direction'] == 'worse' and
                  (r['metric'] in PRIMARY or r['metric'] in RUN_PRIMARY)]
    gains = [r for r in rows if r['apart'] and r['direction'] == 'better' and r['metric'] in PRIMARY]
    fps = [r for r in rows if r['metric'] == 'fps']
    if bad_run or len(bad_scenes) >= min(2, max(1, n_scenes)):
        reasons += ['%s %s worse: %+.1f%% (ranges apart)' % (r['scene'], r['label'], r['delta_pct']) for r in worse_rows]
        word = 'worse'
    elif bad_scenes:
        reasons += ['%s %s worse: %+.1f%% (ranges apart) in one scene of %d: run again before reading it' %
                    (r['scene'], r['label'], r['delta_pct'], n_scenes) for r in worse_rows]
        word = 'check'
    elif gains:
        reasons += ['%s %s %+.1f%% (ranges apart)' % (r['scene'], r['label'], r['delta_pct']) for r in gains]
        word = 'gain'
    elif fps and all(r['direction'] in ('better', 'same') for r in fps) and any(r['direction'] == 'better' for r in fps):
        reasons.append('every scene leans B (mean fps), ranges overlap: needs a second batch or machine leaning the same way, '
                       'and a measured benefit besides fps')
        word = 'leans'
    else:
        word = 'noise'
        reasons.append('no mean fps, 1% low, load time or hitch count apart')
    if shots_differ:
        word = 'not exact' if word != 'worse' else word
    if len(reasons) > 8:
        reasons = reasons[:8] + ['and %d more (the table below)' % (len(reasons) - 8)]
    return word, reasons


def too_few(word, reasons, n_a, n_b, min_runs=MIN_RUNS):
    """(word, reasons) of a batch with fewer than min_runs used runs on a side: "too few runs", with what it would have read."""
    if min(n_a, n_b) >= min_runs:
        return word, reasons
    return 'too few runs', ['%d and %d used runs a side; a verdict needs %d a side (it would read "%s", which one run can decide)' %
                            (n_a, n_b, min_runs, word)] + reasons


def should_stop(rows, pairs, min_pairs=3, stop_on_gain=False):
    """(stop, why) after `pairs` A/B pairs: stop early when B is clearly worse (the verdict's "worse": two scenes, the only scene, or
    loads or hitches, with ranges apart), since it cannot merge and more runs only cost time; with stop_on_gain also on a clear gain.
    Never before min_pairs (2 runs a side are too few for ranges to mean much)."""
    if pairs < min_pairs:
        return False, ''
    word, reasons = verdict(rows)
    if word == 'worse':
        return True, 'clearly worse after %d pairs: %s' % (pairs, reasons[0])
    if stop_on_gain and word == 'gain':
        return True, 'clear gain after %d pairs: %s' % (pairs, reasons[0])
    return False, ''


def _stats_cells(r):
    p, ci, cv, n = r.get('p'), r.get('ci_pct'), r.get('cv_pct'), r.get('runs_1pct')
    return ('-' if p is None else '%.3f' % p, '-' if ci is None else '%+.1f to %+.1f%%' % ci,
            '-' if cv is None else '%.1f%%' % cv, '-' if n is None else str(n))


def stats_summary(rows):
    """Lines on what the statistics say about the batch, for the report: they inform, the verdict stays the merge rule's."""
    out = []
    fps = [r for r in rows if r['metric'] in PRIMARY and r.get('p') is not None]
    if not fps:
        return ['Too few runs for the statistics (two a side at least).']
    n = min(min(r['a'][3], r['b'][3]) for r in fps)
    low = [r for r in fps if r['p'] < 0.05]
    na, nb = min(r['a'][3] for r in fps), min(r['b'][3] for r in fps)
    p_min = 2.0 / math.comb(na + nb, na)    # two-sided, sides fully apart
    line = 'Mann-Whitney p < 0.05 in %d of %d mean fps / 1%% low rows%s.' % (
        len(low), len(fps), (': ' + ', '.join('%s %s (p %.3f, %+.1f%%)' % (r['scene'], r['label'], r['p'], r['delta_pct'])
                                              for r in low)) if low else '')
    if p_min >= 0.05:
        line += ' With %d + %d runs p can\'t go below %.2f, so no row can get there: more runs are needed for a test.' % (na, nb, p_min)
    else:
        line += ' With %d metrics tested, up to about %.1f would land there by chance alone.' % (len(fps), 0.05 * len(fps))
    out.append(line)
    need = [r['runs_1pct'] for r in fps if r['metric'] == 'fps' and r.get('runs_1pct')]
    if need:
        worst = max(need)
        span = '%d' % worst if min(need) == worst else '%d to %d (by scene)' % (min(need), worst)
        out.append('To see a 1%% change in mean fps with this batch\'s spread takes %s runs a side; it has %d.%s' % (
            span, n, ' Too few for 1%: a "noise" verdict here does not rule out a 1% change.' if worst > n else ''))
    return out


def markdown(rows, names=('A', 'B')):
    out = ['| scene | metric | %s median (range) | %s median (range) | B vs A | | p | 95%% interval | spread | runs for 1%% |' % names,
           '|---|---|---|---|---|---|---|---|---|---|']
    for r in rows:
        a, b = r['a'], r['b']
        mark = ('**apart, %s**' % r['direction']) if r['apart'] else 'overlap'
        out.append('| %s | %s | %.2f (%.2f-%.2f, n=%d) | %.2f (%.2f-%.2f, n=%d) | %+.1f%% | %s | %s | %s | %s | %s |' % (
            (r['scene'], r['label'], a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], r['delta_pct'], mark) + _stats_cells(r)))
    return '\n'.join(out)
