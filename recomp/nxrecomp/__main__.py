# SPDX-License-Identifier: GPL-3.0-or-later
"""python -m nxrecomp <command> ...   (see README.md)

  lift   <input> <outdir> [--game NAME] [--kind nso|nx_elf|static_elf] [--base 0x..] [--name N] [--jobs J] [--shards S]
         [--patches FILE]            lift every function of one module
         [--facts FILE]              ... and save what the lift learned, for delta
  delta  <input> <outdir> --facts FILE ...
                                     only what patches (--plain) and hook sites (--sites) change since the lift that saved FILE:
                                     the sources of a DLL (delta.py). Exit 3 and `refused: <why>` when that is not possible
  cover  <input> [--game NAME] ...   per-instruction-word translation coverage of .text
  funcs  -> python -m nxrecomp.funcs
"""
import argparse
import sys


def load_plain(path):
    """--plain: memory offsets (from the module base, hex) of bytes mods patched, one `lo hi` range per line (# comments)."""
    out = []
    with open(path, encoding='utf-8') as f:
        for line in f:
            t = line.split('#', 1)[0].split()
            if len(t) >= 2:
                out.append((int(t[0], 16), int(t[1], 16)))
    return sorted(out)


def load_layout(path):
    """--layout: Eden's module layout, one `name base emulator_offset size` line per module (hex; # comments). See program.Env.layout."""
    out = []
    with open(path, encoding='utf-8') as f:
        for line in f:
            t = line.split('#', 1)[0].split()
            if len(t) >= 4:
                out.append((t[0], int(t[1], 16), int(t[2], 16), int(t[3], 16)))
    return out


def load_entries(path):
    """--entries: function entries found in mod code, one `entry [end]` line per entry (absolute guest addresses, hex; # comments)."""
    out = []
    with open(path, encoding='utf-8') as f:
        for line in f:
            t = line.split('#', 1)[0].split()
            if t:
                out.append((int(t[0], 16), int(t[1], 16) if len(t) > 1 else 0))
    return out


def spec_from(a):
    kind = a.kind
    if not kind:
        magic = open(a.input, 'rb').read(4)
        kind = 'nso' if magic == b'NSO0' else 'static_elf'
    return {'kind': kind, 'path': a.input, 'base': int(a.base, 16), 'name': a.name, 'game': a.game, 'patches': a.patches, 'sites': a.sites, 'index': a.index,
            'plain': load_plain(a.plain) if getattr(a, 'plain', None) else [],
            'layout': load_layout(a.layout) if getattr(a, 'layout', None) else [],
            'entries': load_entries(a.entries) if getattr(a, 'entries', None) else []}


def main(argv=None):
    ap = argparse.ArgumentParser(prog='nxrecomp')
    sub = ap.add_subparsers(dest='cmd', required=True)
    for name in ('lift', 'delta', 'cover'):
        p = sub.add_parser(name)
        p.add_argument('input')
        if name == 'lift':
            p.add_argument('outdir')
            p.add_argument('--jobs', type=int, default=8)
            p.add_argument('--shards', type=int, default=0)
        if name == 'delta':
            p.add_argument('outdir')
        if name != 'cover':
            p.add_argument('--facts', required=name == 'delta')
        p.add_argument('--game', default='generic')
        p.add_argument('--kind', choices=['nso', 'nx_elf', 'static_elf'])
        p.add_argument('--base', default='0x7100000000')
        p.add_argument('--name', default='main')
        p.add_argument('--patches')
        p.add_argument('--index', type=int, help='module index (NxModule.index, import ids); default: position in the game config')
        p.add_argument('--sites', help='site list: patches, inline callouts, hooks (see program.load_sites)')
        p.add_argument('--plain', help='ranges of mod-patched bytes: the functions holding them are lifted without the flags and '
                                       'tregs optimizations (program.Env.plain)')
        p.add_argument('--layout', help="Eden's module layout: PC-relative targets that leave this module from mod-patched code are "
                                        'mapped through it (program.Env.layout)')
        p.add_argument('--entries', help='function entries found in mod code (program.add_entries)')
    a = ap.parse_args(argv)
    spec = spec_from(a)
    from . import program
    if a.cmd == 'lift':
        program.lift_module(spec, a.outdir, a.jobs, a.shards, facts=a.facts)
        return 0
    if a.cmd == 'delta':
        from . import delta
        try:
            delta.lift_delta(spec, a.facts, a.outdir)
        except delta.Refused as e:
            print('refused: %s' % e, flush=True)
            return 3
        return 0
    from .config import load_game
    img = program.open_image(spec)
    ok, bad, _ = program.cover(img, load_game(a.game, spec))
    return 0 if not bad else 1


if __name__ == '__main__':
    sys.exit(main())
