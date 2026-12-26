# SPDX-License-Identifier: GPL-3.0-or-later
"""One run's own copy of everything the game may change: the ini, the play settings (controls.ini) and the save folder.

The game writes into the ini it was given (`[fefw] save_slot` after every load, the F1 menu's settings) and into its save folder (saves,
New Game, notes). A run here gets copies of both inside its output folder, so the PC's real ini and saves are never touched and no run
leaves a setting behind for the next one (the old rule "never leave slot 004 set" cannot be broken: each run starts from the base ini).
"""
import hashlib
import os
import re
import shutil


def ini_set(text, section, key, value):
    """Sets `key = value` in [section] of ini text: replaces the line, or adds it at the end of the section, or adds the section."""
    lines = text.splitlines()
    sec_re = re.compile(r'^\s*\[([^\]]+)\]')
    key_re = re.compile(r'^\s*' + re.escape(key) + r'\s*=', re.I)
    cur = None
    last_in_sec = None
    for i, line in enumerate(lines):
        m = sec_re.match(line)
        if m:
            cur = m.group(1).strip().lower()
            continue
        if cur == section.lower():
            if key_re.match(line):
                lines[i] = '%s = %s' % (key, value)
                return '\n'.join(lines) + '\n'
            if line.strip():
                last_in_sec = i
    if last_in_sec is not None:
        lines.insert(last_in_sec + 1, '%s = %s' % (key, value))
    else:
        if lines and lines[-1].strip():
            lines.append('')
        lines += ['[%s]' % section, '%s = %s' % (key, value)]
    return '\n'.join(lines) + '\n'


def _ini_get(text, section, key):
    cur = None
    for line in text.splitlines():
        m = re.match(r'^\s*\[([^\]]+)\]', line)
        if m:
            cur = m.group(1).strip().lower()
        elif cur == section.lower():
            m = re.match(r'^\s*' + re.escape(key) + r'\s*=(.*)$', line, re.I)
            if m:   # as diag/config.cpp reads it: a quoted value verbatim, else up to a ';' or '#' after whitespace
                v = m.group(1).strip()
                if v.startswith('"'):
                    return v[1:].split('"', 1)[0]
                return re.split(r'\s[;#]', ' ' + v, 1)[0].strip()
    return None


def controls_copy(cfg, ini_text, case_dir):
    """A copy of the run folder's play settings (controls.ini, [play] controls) in case_dir with the mouse menu pointer off: in a test
    run the pointer is live without focus and follows the real mouse, so a mouse moved over the window (someone using the PC) moves the
    menu's selection and a scripted A picks the wrong entry (laptop, Dec 9: a save load not started in 6 of 24 runs). The game also writes
    this file (F1 menu), so the PC's own copy is never touched. Returns the copy's path."""
    run_dir = cfg.get('run_dir') or os.path.dirname(cfg['base_ini'])
    rel = _ini_get(ini_text, 'play', 'controls') or 'controls.ini'
    src = rel if os.path.isabs(rel) else os.path.join(run_dir, rel)
    dst = os.path.join(case_dir, 'controls.ini')
    text = ''
    if os.path.exists(src):
        with open(src, encoding='utf-8', errors='replace') as f:
            text = f.read()
    else:
        print('note: no play settings at %s: the run starts from the factory settings (and the menu pointer off)' % src, flush=True)
    with open(dst, 'w', encoding='utf-8') as f:
        f.write(ini_set(text, 'mouse', 'menu_cursor', '0'))
    return dst


def make(cfg, case_dir, ini_edits=None, saves=True):
    """Copies the base ini (with `ini_edits`: {"section.key": value}) and the test saves into case_dir. Returns (ini path, save dir)."""
    os.makedirs(case_dir, exist_ok=True)
    with open(cfg['base_ini'], encoding='utf-8', errors='replace') as f:
        text = f.read()
    for k, v in (ini_edits or {}).items():
        sec, key = k.split('.', 1)
        text = ini_set(text, sec, key, v)
    # always a save folder of the run's own: the test saves, or empty with saves=False (a first start), never the PC's real one. The
    # game is given `save`; update 131072 uses save-131072 beside it, the newest update `save` itself, with the marker file save.layout
    # beside them (fefw_main.cpp version_saves): the test saves go into the folder of the version under test (used_save_dir)
    save_dir = os.path.join(case_dir, 'save')
    for d in (save_dir, save_dir + '-1.2.0', save_dir + OLD_SUFFIX):
        if os.path.exists(d):
            shutil.rmtree(d)
    os.makedirs(case_dir, exist_ok=True)
    with open(save_dir + LAYOUT_MARKER, 'w', encoding='utf-8') as f:   # the new layout already: the game moves nothing
        f.write('save = update 1.2.0, save-131072 = update 131072\n')
    used = used_save_dir(cfg, save_dir, text)
    if saves:
        src = cfg['saves']
        if not os.path.isdir(src):
            raise FileNotFoundError('test saves not found: %s (machine.json "saves")' % src)
        shutil.copytree(src, used, ignore=shutil.ignore_patterns('README.txt'))
    else:
        os.makedirs(used)
    # the game's ini names the save folder too: the environment wins over it, and the ini copy says the same
    text = ini_set(text, 'fs', 'save_dir', save_dir.replace('\\', '/'))
    if 'play.controls' not in (ini_edits or {}):
        text = ini_set(text, 'play', 'controls', controls_copy(cfg, text, case_dir).replace('\\', '/'))
    if 'play.capture_mouse' not in (ini_edits or {}):   # the same for the camera: a real mouse moved during a walk would turn it
        text = ini_set(text, 'play', 'capture_mouse', 'false')
    ini = os.path.join(case_dir, 'ObeliskChamber.ini')
    with open(ini, 'w', encoding='utf-8') as f:
        f.write(text)
    return ini, save_dir


LAYOUT_MARKER = '.layout'                             # beside the folder (fefw_main.cpp kLayoutMarker)
OLD_SUFFIX = '-131072'
BUILD_131072 = 'DB93B0125F4850601D61C3EDDE012F8EB2ECFE77'


def main_build(cfg, ini_text):
    """main's build ID (upper-case hex) in the ini's [fs] exefs (relative to the run folder; default exefs), '' when it cannot be read."""
    run_dir = cfg.get('run_dir') or os.path.dirname(cfg['base_ini'])
    ex = (_ini_get(ini_text, 'fs', 'exefs') or 'exefs').strip() or 'exefs'
    main = os.path.join(ex if os.path.isabs(ex) else os.path.join(run_dir, ex), 'main')
    try:
        with open(main, 'rb') as f:
            h = f.read(0x54)
    except OSError:
        return ''
    return h[0x40:0x54].hex().upper() if len(h) == 0x54 and h[:4] == b'NSO0' else ''


def used_save_dir(cfg, save_dir, ini_text=None):
    """The save folder the game uses when given `save_dir`: save_dir-131072 for update 131072, save_dir itself for the newest update
    (and an unknown build), as fefw_main.cpp version_saves."""
    if ini_text is None:
        with open(cfg['base_ini'], encoding='utf-8', errors='replace') as f:
            ini_text = f.read()
    return save_dir + OLD_SUFFIX if main_build(cfg, ini_text) == BUILD_131072 else save_dir


def snapshot(folder):
    """relative path -> (size, sha1) of every file under folder: what a feature test compares before and after."""
    out = {}
    if not folder or not os.path.isdir(folder):
        return out
    for root, _, files in os.walk(folder):
        for n in files:
            p = os.path.join(root, n)
            rel = os.path.relpath(p, folder).replace('\\', '/')
            h = hashlib.sha1()
            with open(p, 'rb') as f:
                for chunk in iter(lambda: f.read(1 << 20), b''):
                    h.update(chunk)
            out[rel] = (os.path.getsize(p), h.hexdigest())
    return out


def diff(before, after):
    """{'added': [...], 'removed': [...], 'changed': [...]} between two snapshots"""
    return {
        'added': sorted(k for k in after if k not in before),
        'removed': sorted(k for k in before if k not in after),
        'changed': sorted(k for k in after if k in before and after[k] != before[k]),
    }
