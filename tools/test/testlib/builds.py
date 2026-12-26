# SPDX-License-Identifier: GPL-3.0-or-later
"""A cache of built game folders by commit, so an A/B of two builds never rebuilds the release or run folder (Kai, Dec 2).

    work/builds/<name>/   a copy of a release folder's .exe, .dll and .pdb files, plus build.json (commit, source, time)

A case or an A/B side names a build as "build:<name>"; anything else is a path to an exe.
"""
import datetime
import glob
import hashlib
import json
import os
import shutil
import subprocess

from .machine import REPO

BUILDS = os.path.join(REPO, 'work', 'builds')


def git_commit(repo=REPO):
    try:
        return subprocess.run(['git', '-C', repo, 'rev-parse', '--short=10', 'HEAD'], capture_output=True, text=True,
                              timeout=30).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ''


def file_sha256(path):
    """The first 16 hex digits of a file's SHA-256, or '' when it can't be read (a path that is a name, a missing file)."""
    try:
        h = hashlib.sha256()
        with open(path, 'rb') as f:
            for blk in iter(lambda: f.read(1 << 20), b''):
                h.update(blk)
        return h.hexdigest()[:16]
    except OSError:
        return ''


def cache(src_dir, name=''):
    """Copies a release folder's binaries into work/builds/<name> (default: the repository's commit). Returns the folder."""
    name = name or git_commit() or datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    dst = os.path.join(BUILDS, name)
    if os.path.exists(dst):
        raise FileExistsError('%s exists already: pick another name, or delete it first' % dst)
    files = [p for ext in ('*.exe', '*.dll', '*.pdb') for p in glob.glob(os.path.join(src_dir, ext))]
    if not any(p.lower().endswith('obeliskchamber.exe') for p in files):
        raise FileNotFoundError('no ObeliskChamber.exe in %s' % src_dir)
    os.makedirs(dst)
    for p in files:
        shutil.copy2(p, dst)
    with open(os.path.join(dst, 'build.json'), 'w', encoding='utf-8') as f:
        json.dump({'name': name, 'source': os.path.abspath(src_dir), 'commit': git_commit(),
                   'time': datetime.datetime.now().astimezone().isoformat(timespec='seconds'),
                   'files': sorted(os.path.basename(p) for p in files)}, f, indent=1)
    return dst


def listing():
    out = []
    for d in sorted(glob.glob(os.path.join(BUILDS, '*', 'build.json'))):
        with open(d, encoding='utf-8') as f:
            out.append(json.load(f))
    return out


def build_name(exe):
    """What build an exe is: a cached build's name and commit (its build.json), else the repository's commit."""
    info = os.path.join(os.path.dirname(os.path.abspath(exe)), 'build.json')
    if os.path.exists(info):
        try:
            with open(info, encoding='utf-8') as f:
                b = json.load(f)
            return '%s (%s)' % (b.get('name', ''), b.get('commit', '?'))
        except (OSError, ValueError):
            pass
    return git_commit()


def resolve_exe(spec, default):
    """"build:<name>" -> that cached build's exe; a path -> itself; empty -> default"""
    if not spec:
        return default
    if spec.startswith('build:'):
        p = os.path.join(BUILDS, spec[6:], 'ObeliskChamber.exe')
        if not os.path.exists(p):
            raise FileNotFoundError('cached build %s not found (%s): python tools/test/testrun.py build-cache first' % (spec, p))
        return p
    return spec
