# SPDX-License-Identifier: GPL-3.0-or-later
"""Read a submission timeline. Output one JSON record per blocking wait.

Only exact serial joins are used. Queue idle overlap is temporal evidence,
not attribution to the thread that woke the renderer. Missing rows near a
recording boundary remain unknown. No GPU clock calibration is required.
"""
import csv
import json
import sys
from bisect import bisect_right


def read(path):
    frequency = None
    waits, idle, submissions = [], [], {}
    with open(path, encoding="utf-8", newline="") as f:
        for line, row in enumerate(csv.reader(f, strict=True), 1):
            if not row or row[0].startswith("#"):
                continue
            kind = row[0]
            if kind == "meta":
                if frequency is not None or row[1] != "qpf":
                    raise ValueError("missing or repeated QPC metadata")
                frequency = int(row[2])
                continue
            if kind not in ("wait", "idle", "sub"):
                continue
            fields = tuple(map(int, row[1:]))
            if len(fields) != {"wait": 12, "idle": 4, "sub": 10}[kind] or min(fields) < 0:
                raise ValueError(f"bad {kind} row {line}")
            if kind == "wait":
                if not 0 < fields[4] <= fields[5] <= fields[6]:
                    raise ValueError(f"wait clock order at {line}")
                waits.append(fields)
            elif kind == "idle":
                if not 0 < fields[0] <= fields[1]:
                    raise ValueError(f"idle clock order at {line}")
                idle.append(fields)
            else:
                if fields[1] in submissions:
                    raise ValueError(f"duplicate serial at {line}")
                submissions[fields[1]] = fields
    if not frequency or frequency < 0 or not waits:
        raise ValueError("need a submission timeline with blocking waits and a positive QPC frequency")
    tick = 1000 / frequency
    idle.sort()
    ends = [r[1] for r in idle]
    if any(a[1] > b[0] for a, b in zip(idle, idle[1:])):
        raise ValueError("overlapping idle intervals")
    for serial, age, rec, flushed, start, driver, end, tid, render, ok, lr, timeout in sorted(waits, key=lambda r: r[4]):
        sub = submissions.get(serial)
        i = bisect_right(ends, start)
        overlap = 0
        while i < len(idle) and idle[i][0] < end:
            a, b = idle[i][:2]
            overlap += min(end, b) - max(start, a)
            i += 1
        yield dict(serial=serial, age_capped_at_three=age, thread=tid, render=bool(render),
                   guest_lr=hex(lr) if lr else None, timeout_ns=timeout or None, success=bool(ok),
                   start_qpc=start, end_qpc=end, recorded_at_entry=rec, flushed_at_entry=flushed,
                   driver_wait_ms=(driver-start)*tick, after_driver_ms=(end-driver)*tick,
                   observed_idle_overlap_ms=overlap*tick,
                   next_idle_start_ms_after_return=(idle[i][0]-end)*tick if i < len(idle) else None,
                   submission_present=sub[0] if sub else None,
                   submit_ms_after_wait_start=(sub[5]-start)*tick if sub and sub[5] else None)


if __name__ == "__main__":
    for record in read(sys.argv[1]):
        print(json.dumps(record))
