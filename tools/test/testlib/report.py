# SPDX-License-Identifier: GPL-3.0-or-later
"""The report of one suite run or A/B: report.md to read, summary.json for tools, both in the run's output folder."""
import json
import os

STATUS_MARK = {'pass': 'PASS', 'fail': 'FAIL', 'flaky': 'FLAKY', 'skip': 'skip', 'refused': 'NOT RUN'}


def write_suite(out_dir, head, cases):
    """head: {'suite', 'machine', 'time', 'exe', 'build', 'driver', 'preflight': [...], 'facts': {...}}
    cases: [{'case', 'status', 'runs': [{'checks': [(name, ok, detail)], 'exit', 'seconds', 'dir'}], 'notes': [...], 'why'}]"""
    counts = {}
    for c in cases:
        counts[c['status']] = counts.get(c['status'], 0) + 1
    lines = ['# Test run: %s on %s' % (head.get('suite'), head.get('machine')), '',
             '%s. Build %s, exe `%s`, GPU driver %s.' % (head.get('time'), head.get('build') or '?', head.get('exe'),
                                                          head.get('driver') or '?'),
             '', '**' + ', '.join('%d %s' % (n, STATUS_MARK.get(s, s)) for s, n in sorted(counts.items())) + '**', '']
    if head.get('preflight'):
        lines += ['Before the run: ' + '; '.join(head['preflight']), '']
    lines += ['| case | result | time | first problem |', '|---|---|---|---|']
    for c in cases:
        last = c['runs'][-1] if c['runs'] else {}
        bad = [d for n, ok, d in last.get('checks', []) if not ok]
        first = ('%s' % bad[0]) if bad else (c.get('why') or '')
        lines.append('| %s | %s | %s | %s |' % (c['case'], STATUS_MARK.get(c['status'], c['status']),
                                                '%.0f s' % last['seconds'] if last.get('seconds') else '', first.replace('|', '/')[:240]))
    for c in cases:
        lines += ['', '## %s: %s' % (c['case'], STATUS_MARK.get(c['status'], c['status']))]
        if c.get('why'):
            lines.append(c['why'])
        for i, r in enumerate(c['runs']):
            lines.append('')
            lines.append('Run %d (exit %s, %.0f s, folder `%s`):' % (i + 1, r.get('exit'), r.get('seconds') or 0, r.get('dir', '')))
            for name, ok, detail in r.get('checks', []):
                lines.append('- %s **%s**: %s' % ('ok' if ok else 'FAILED', name, detail))
        if c.get('notes'):
            lines.append('')
            lines += ['- ' + n for n in c['notes']]
    with open(os.path.join(out_dir, 'report.md'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines) + '\n')
    with open(os.path.join(out_dir, 'summary.json'), 'w', encoding='utf-8') as f:
        json.dump({'head': head, 'counts': counts, 'cases': cases}, f, indent=1, default=str)
    return os.path.join(out_dir, 'report.md')


def write_ab(out_dir, head, rows_md, word, reasons, runs, shots, stats=None):
    """head: {'names', 'a', 'b', 'exe_a', 'exe_b', 'route', 'machine', 'time', 'stopped'}"""
    na, nb = head['names']
    lines = ['# A/B: %s against %s on %s' % (nb, na, head.get('machine')), '', head.get('time', ''), '',
             '- **%s**: `%s` (exe `%s`)' % (na, head.get('a') or '(the ini as it is)', head.get('exe_a')),
             '- **%s**: `%s` (exe `%s`)' % (nb, head.get('b') or '(the ini as it is)', head.get('exe_b')),
             '- route `%s`, save slot %s' % (head.get('route'), head.get('save_slot')),
             '- pictures: **%s**' % head.get('pictures', '?')]
    ident = head.get('identity') or {}
    if ident:
        lines.append('- identity: exe %s / %s, commit %s, profile %s, route %s, GPU driver %s' % (
            ident.get('exe_a_sha') or '?', ident.get('exe_b_sha') or '?', ident.get('commit') or '?', ident.get('profile') or '?',
            ident.get('route_sha') or '?', ident.get('driver') or '?'))
    lines.append('')
    if head.get('stopped'):
        lines += ['Stopped early: ' + head['stopped'], '']
    if head.get('route_notes'):
        lines += ['**Route timing:** this route can lose a walk on a slow boot (`testrun.py lint`): ' + '; '.join(head['route_notes']),
                  '']
    lines += ['**Verdict for this batch: %s.** %s' % (word, ' '.join(reasons)), '',
              'One batch is not enough to merge on a lean (CLAUDE.md section 6): run a second batch or the other machine.', '']
    if stats:
        lines += ['Statistics (for reading; the verdict above is the merge rule\'s): ' + ' '.join(stats), '']
    lines += [rows_md, '', '## Runs', '', '| run | side | exit | used | folder |', '|---|---|---|---|---|']
    for r in runs:
        lines.append('| %d | %s | %s | %s | `%s` |' % (r['n'], r['side'], r['exit'], 'yes' if r['used'] else 'no: ' + r.get('why', ''),
                                                      r['dir']))
    if shots:
        lines += ['', '## Pictures', '', '```', shots.strip(), '```']
    with open(os.path.join(out_dir, 'report.md'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines) + '\n')
    with open(os.path.join(out_dir, 'summary.json'), 'w', encoding='utf-8') as f:
        json.dump({'head': head, 'verdict': word, 'reasons': reasons, 'stats': stats or [], 'runs': runs}, f, indent=1, default=str)
    return os.path.join(out_dir, 'report.md')
