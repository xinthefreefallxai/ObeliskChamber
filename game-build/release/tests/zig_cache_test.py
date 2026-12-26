# SPDX-License-Identifier: GPL-3.0-or-later
"""Zig's kept libraries (build/zig-cache): when a build may use an earlier build's, and the link's second try when one of them is
damaged. Run: python game-build/release/tests/zig_cache_test.py"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import fefw_build as f  # noqa: E402


def write(path, text=''):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8') as out:
        out.write(text)


def check_kept(build):
    lib = os.path.join(build, 'zig-cache', 'o', '1', 'c++.lib')
    done = os.path.join(build, 'done.json')

    def opened(version='1.0\n'):
        """open_zig_cache, and whether the library is still there; the library is put back for the next check."""
        kept = f.open_zig_cache(build, version)
        assert kept == os.path.isfile(lib), kept
        write(lib)
        return kept

    zig = f.ZIG
    f.ZIG = os.path.join(build, 'package', 'zig')
    write(f.ZIG)
    write(lib)                                       # an earlier release's leftover, which does not say who made it
    write(done, '{}')
    assert not opened()
    assert opened()
    assert not opened('1.1\n')                       # another Zig
    assert opened('1.1\n')
    os.utime(f.ZIG, (1, 1))                          # the same one unpacked again (the launcher's update)
    assert not opened('1.1\n')
    write(f.ZIG + '.new')
    os.utime(f.ZIG + '.new', (1, 1))
    os.replace(f.ZIG + '.new', f.ZIG)                # with the zip's times
    assert not opened('1.1\n')
    assert opened('1.1\n')
    f.ZIG = os.path.join(build, 'elsewhere', 'zig')
    write(f.ZIG)
    os.utime(f.ZIG, (1, 1))
    assert not opened('1.1\n')                       # or in another folder
    os.remove(done)                                  # no finished build, or the launcher's Rebuild
    assert not opened('1.1\n')
    write(done, '{}')
    assert opened('1.1\n')
    local = os.path.join(build, 'zig-local', 'o', 'stub.obj')
    write(local)
    f.empty_zig_cache(build)
    assert os.listdir(os.path.join(build, 'zig-cache')) == ['made_by.json'] and not os.path.exists(local)
    write(local)                                     # a stopped build's leftover
    assert f.open_zig_cache(build, '1.1\n') and not os.path.exists(local)

    write(lib)                                       # files an antivirus holds: the build goes on, and may try the link twice
    real = f.shutil.rmtree
    f.shutil.rmtree = lambda *a, **kw: None
    assert f.open_zig_cache(build, '1.2\n')
    f.shutil.rmtree = real
    write_json = f.write_json
    f.write_json = lambda *a: (_ for _ in ()).throw(PermissionError())
    assert f.open_zig_cache(build, '1.3\n')
    f.write_json = write_json
    assert not f.open_zig_cache(build, '1.3\n')
    f.ZIG = zig


class FakeZig:
    """Stands in for Runner: the link of ObeliskChamber.exe fails while `damaged` says so."""

    def __init__(self, damaged):
        self.damaged, self.links = damaged, 0

    def run(self, cmd, env=None, cwd=None):
        if '-c' not in cmd and '-o' in cmd:
            self.links += 1
            if self.damaged():
                return 1, 'undefined symbol'
            write(cmd[cmd.index('-o') + 1], 'exe')
        return 0, ''


def check_retry(d):
    f.say = lambda *a: None
    f.clear_high_entropy_va = lambda exe: None
    f.SDK = os.path.join(d, 'sdk')
    for sub in ('common', 'decompress'):
        os.makedirs(os.path.join(f.SDK, 'zstd', sub))
    lib = os.path.join(d, 'lib')
    exe = os.path.join(d, 'ObeliskChamber.exe')

    def link(zig, before_retry=None):
        return f.link(zig, {m[0]: [] for m in f.MODULES}, os.path.join(d, 'obj'), d, {}, 'fma', None, before_retry)

    zig = FakeZig(lambda: False)
    assert link(zig, lambda: 1 / 0) == exe and zig.links == 1       # a link that works is not repeated
    write(lib)
    zig = FakeZig(lambda: os.path.exists(lib))
    assert link(zig, lambda: os.remove(lib)) == exe and zig.links == 2
    for before_retry, links in ((None, 1), (lambda: None, 2)):      # still failing: Set up says so
        zig = FakeZig(lambda: True)
        try:
            link(zig, before_retry)
        except f.Fail as e:
            assert 'undefined symbol' in str(e) and zig.links == links
        else:
            raise AssertionError('no failure')


def main():
    with tempfile.TemporaryDirectory() as d:
        check_kept(os.path.join(d, 'build'))
        check_retry(d)
    print('zig_cache_test: ok')


if __name__ == '__main__':
    main()
