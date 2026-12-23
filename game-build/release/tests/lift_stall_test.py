# SPDX-License-Identifier: GPL-3.0-or-later
"""Runner.run(idle=...): a silent process and what it started are killed and reported STALLED; one that keeps printing runs to
the end; and the Windows priority class a tool is started with. Run: python game-build/release/tests/lift_stall_test.py"""
import os
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import fefw_build as f  # noqa: E402

SILENT = ('import subprocess, sys, time\n'
          'p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])\n'
          'open(sys.argv[1], "w").write(str(p.pid))\n'
          'print("started")\n'            # no flush: what --lift-one did before it set line buffering
          'time.sleep(60)\n')


def alive(pid):
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    try:                                   # a killed child not yet reaped by its (killed) parent is a zombie
        with open('/proc/%d/stat' % pid) as s:
            return s.read().split(')')[-1].split()[0] != 'Z'
    except OSError:
        return True


def check_priority():
    seen = []
    windows, real = f.WINDOWS, f.subprocess.Popen
    f.WINDOWS, f.subprocess.Popen = True, lambda cmd, **kw: seen.append(kw['creationflags'])
    try:
        f.popen(['compiler'])
        f.popen(['lifter'], f.NORMAL)
    finally:
        f.WINDOWS, f.subprocess.Popen = windows, real
    assert seen == [f.CREATE_NO_WINDOW | 0x4000, f.CREATE_NO_WINDOW | 0x20], seen


def main():
    check_priority()
    with tempfile.TemporaryDirectory() as d:
        r = f.Runner(os.path.join(d, 'cancel'))
        pidfile = os.path.join(d, 'pid')
        t = time.monotonic()
        rc, _ = r.run([sys.executable, '-c', SILENT, pidfile], idle=3)
        assert rc == f.STALLED and time.monotonic() - t < 20, rc
        if f.WINDOWS or os.path.isdir('/proc'):
            time.sleep(0.5)
            assert not alive(int(open(pidfile).read())), 'the stalled process\'s child is still running'
        rc, tail = r.run([sys.executable, '-c', 'import time\nfor i in range(4): print(i, flush=True); time.sleep(2)'], idle=5)
        assert rc == 0 and tail.split() == ['0', '1', '2', '3'], (rc, tail)
    print('lift_stall_test: ok')


if __name__ == '__main__':
    main()
