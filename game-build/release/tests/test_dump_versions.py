# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of Set up's handling of more than one supported version (fefw_build.py): the dump check of a complete dump and of a patch dump
(the update's main and main.npdm, the other modules borrowed from a base dump and checked against the base build's hashes), the ExeFS
gathered from the two, and a finished build of one version kept aside while the other is built. Made-up files and hashes: no game
files needed.

    python -I game-build/release/tests/test_dump_versions.py
"""
import hashlib
import importlib.util
import json
import os
import shutil
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
sys.path.append(os.path.join(ROOT, 'tools', 'nso'))   # nso_unpack: next to fefw_build.py in the release
spec = importlib.util.spec_from_file_location('fefw_build', os.path.join(HERE, '..', 'fefw_build.py'))
fb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fb)

OLD = 'aa' * 20        # made-up build IDs: a base build and an update whose patch dump borrows the base's modules
NEW = 'bb' * 20
MODULES = ['sdk', 'subsdk0', 'subsdk1', 'subsdk2', 'rtld']


def nso(bid, fill):
    """An NSO header with main's build ID at 0x40, then some bytes of its own."""
    h = bytearray(0x100)
    h[0:4] = b'NSO0'
    h[0x40:0x54] = bytes.fromhex(bid)
    return bytes(h) + bytes([fill]) * 64


def read(path, mode='rb'):
    with open(path, mode) as f:
        return f.read()


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Versions(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='fefw_versions_')
        self.files = {'main': nso(OLD, 1), 'main.npdm': b'npdm-old'}
        self.files.update({m: (m * 8).encode() for m in MODULES})
        self.update = {'main': nso(NEW, 2), 'main.npdm': b'npdm-new'}
        self.hashes = {'builds': [
            {'version': 'update 1', 'main_build_id': OLD, 'sha256': {n: sha(d) for n, d in self.files.items()}},
            {'version': 'update 2', 'main_build_id': NEW, 'sha256': {n: sha(d) for n, d in self.update.items()}, 'base': OLD},
        ]}
        self._here = fb.HERE
        fb.HERE = self.tmp            # hash_builds() reads HERE/dump_hashes.json
        with open(os.path.join(self.tmp, 'dump_hashes.json'), 'w') as f:
            json.dump(self.hashes, f)
        self._progress = fb.progress
        fb.progress = lambda *a, **k: None
        self.base = self.dump('base', self.files)
        self.patch = self.dump('patch', self.update)

    def tearDown(self):
        fb.HERE = self._here
        fb.progress = self._progress
        fb.select_build((fb.hash_builds() or [{'main_build_id': fb.FIRST_BUILD}])[0]['main_build_id'])
        shutil.rmtree(self.tmp, ignore_errors=True)

    def dump(self, name, files):
        d = os.path.join(self.tmp, name, 'exefs')
        os.makedirs(d)
        for n, data in files.items():
            with open(os.path.join(d, n), 'wb') as f:
                f.write(data)
        return d

    def test_old_format_reads_as_one_build(self):
        with open(os.path.join(self.tmp, 'dump_hashes.json'), 'w') as f:
            json.dump(self.hashes['builds'][0], f)
        self.assertEqual([b['main_build_id'] for b in fb.hash_builds()], [OLD])

    def test_complete_dump(self):
        want = fb.verify(self.base)
        self.assertEqual(want['main_build_id'], OLD)
        self.assertEqual(set(want['files']), set(self.files))
        self.assertEqual(fb.gather_exefs(want, self.base, os.path.join(self.tmp, 'out')), self.base)   # nothing to gather

    def test_patch_dump_needs_a_base(self):
        with self.assertRaises(fb.Fail) as e:
            fb.verify(self.patch)
        self.assertIn('base game files', str(e.exception))

    def test_patch_dump_with_its_base(self):
        want = fb.verify(self.patch, self.base)
        self.assertEqual(want['main_build_id'], NEW)
        # every module is in the stamp: the update's own and the borrowed ones, at the base build's hashes
        self.assertEqual(set(want['sha256']), set(self.files))
        self.assertEqual(want['sha256']['sdk'], sha(self.files['sdk']))
        self.assertEqual(want['sha256']['main'], sha(self.update['main']))
        out = fb.gather_exefs(want, self.patch, os.path.join(self.tmp, 'gathered'))
        self.assertEqual(sorted(os.listdir(out)), sorted(self.files))
        self.assertEqual(read(os.path.join(out, 'main')), self.update['main'])
        self.assertEqual(read(os.path.join(out, 'rtld')), self.files['rtld'])
        self.assertEqual(read(os.path.join(self.base, 'main')), self.files['main'])   # the dumps are only read

    def test_borrowed_module_is_checked(self):
        with open(os.path.join(self.base, 'subsdk1'), 'wb') as f:
            f.write(b'something else')
        with self.assertRaises(fb.Fail) as e:
            fb.verify(self.patch, self.base)
        self.assertIn('subsdk1', str(e.exception))
        self.assertIn('update 1', str(e.exception))          # named as the base version's file

    def test_a_module_in_the_patch_dump_wins_and_is_checked_too(self):
        with open(os.path.join(self.patch, 'sdk'), 'wb') as f:
            f.write(self.files['sdk'])
        want = fb.verify(self.patch, self.base)
        self.assertEqual(os.path.dirname(want['files']['sdk']), self.patch)
        with open(os.path.join(self.patch, 'sdk'), 'wb') as f:
            f.write(b'not the base build')
        with self.assertRaises(fb.Fail):
            fb.verify(self.patch, self.base)

    def test_unknown_build(self):
        d = self.dump('other', {'main': nso('cc' * 20, 3)})
        with self.assertRaises(fb.Fail) as e:
            fb.verify(d)
        self.assertIn('different version', str(e.exception))

    def test_build_paths(self):
        game = os.path.join(self.tmp, 'game')
        cache, shelf = fb.build_paths(game, fb.FIRST_BUILD)
        self.assertEqual(cache, os.path.join(game, 'build', 'objcache'))   # the first build keeps the folder it always had
        cache, shelf = fb.build_paths(game, NEW)
        self.assertEqual(cache, os.path.join(game, 'build', 'objcache-2'))
        self.assertEqual(shelf, os.path.join(game, 'build', 'versions', NEW.upper()))

    def test_mods_dir(self):
        game = os.path.join(self.tmp, 'game')
        self.assertEqual(fb.mods_dir(game, NEW), os.path.join(game, 'mods'))           # the newest update: the plain folder
        self.assertEqual(fb.mods_dir(game, OLD), os.path.join(game, 'mods-1'))         # an older one: its own, with its version
        self.assertEqual(fb.mods_dir(game, 'cc' * 20), os.path.join(game, 'mods'))     # unknown: as the newest
        fb.select_build(OLD)
        self.assertEqual(fb.mods_dir(game), os.path.join(game, 'mods-1'))              # default: the selected build
        self.assertEqual(fb.mods_dir(game, 'cc' * 20), os.path.join(game, 'mods-1'))   # an sdk module's build ID: the selected main's

    def test_select_build(self):
        fb.select_build(NEW)
        self.assertEqual(fb.MAIN_BUILD, NEW.upper())
        self.assertEqual(fb.SITES, 'games/fefw/builds/%s/main.sites' % NEW.upper())

    def finished(self, game, bid, exe):
        os.makedirs(os.path.join(game, 'build'), exist_ok=True)
        os.makedirs(os.path.join(game, 'exefs'), exist_ok=True)
        with open(os.path.join(game, 'exefs', 'main'), 'wb') as f:
            f.write(exe + b'-main')
        with open(os.path.join(game, 'ObeliskChamber.exe'), 'wb') as f:
            f.write(exe)
        with open(os.path.join(game, 'ObeliskChamber.sites'), 'w') as f:
            f.write(bid)
        stamp = {'main_build_id': bid, 'tools': 't1'}
        with open(os.path.join(game, 'build', 'done.json'), 'w') as f:
            json.dump(dict(stamp, exe_sha256=sha(exe)), f)
        return stamp

    def test_shelve_and_unshelve(self):
        game = os.path.join(self.tmp, 'game')
        stamp_old = self.finished(game, OLD, b'exe-old')
        fb.shelve_other(game, OLD)                                     # the same version: nothing moves
        self.assertTrue(os.path.isfile(os.path.join(game, 'ObeliskChamber.exe')))
        fb.shelve_other(game, NEW)                                     # Set up for the other version
        _, shelf = fb.build_paths(game, OLD)
        self.assertFalse(os.path.exists(os.path.join(game, 'ObeliskChamber.exe')))
        self.assertFalse(os.path.exists(os.path.join(game, 'build', 'done.json')))
        self.assertEqual(sorted(os.listdir(shelf)), ['ObeliskChamber.exe', 'ObeliskChamber.sites', 'done.json', 'exefs'])
        self.finished(game, NEW, b'exe-new')                           # ... which builds
        _, new_shelf = fb.build_paths(game, NEW)
        self.assertFalse(fb.unshelve(game, new_shelf, {'main_build_id': NEW}))   # nothing shelved for it
        fb.shelve_other(game, OLD)                                     # and back: the new build is shelved, the old one returns
        self.assertFalse(fb.unshelve(game, shelf, dict(stamp_old, tools='t2')))  # other tools: built again instead
        self.assertTrue(fb.unshelve(game, shelf, stamp_old))
        self.assertEqual(read(os.path.join(game, 'ObeliskChamber.exe')), b'exe-old')
        self.assertEqual(read(os.path.join(game, 'exefs', 'main')), b'exe-old-main')
        self.assertEqual(json.loads(read(os.path.join(game, 'build', 'done.json'), 'r'))['main_build_id'], OLD)
        self.assertFalse(os.path.exists(shelf))
        self.assertTrue(os.path.isfile(os.path.join(new_shelf, 'ObeliskChamber.exe')))

    def test_the_mods_dll_goes_with_its_exe(self):
        game = os.path.join(self.tmp, 'game')
        swap, note, done_p = (os.path.join(game, *n) for n in (('ObeliskChamber.swap',), ('exefs', 'mod_swap.txt'), ('build', 'done.json')))
        shelf = fb.build_paths(game, OLD)[1]

        def swapped(exe):
            """A finished build of OLD whose mods are in a DLL -> its stamp and the DLL's name."""
            stamp = self.finished(game, OLD, exe)
            os.makedirs(os.path.join(game, 'mod_swap'), exist_ok=True)
            dll = os.path.join(game, 'mod_swap', 'new')
            with open(dll, 'wb') as f:
                f.write(exe)
            name = 'key.%s.dll' % fb.sha256(dll)[:12]
            os.replace(dll, os.path.join(game, 'mod_swap', name))
            for path in (swap, note):
                fb.write_swap(path, name)
            fb.write_json(done_p, dict(fb.read_json(done_p), swap={'dll': name, 'exe': [1, 2, 3]}))
            return stamp, name
        exe_header = fb.exe_header
        fb.exe_header = lambda exe: (1, 2, 3)
        try:
            stamp, name = swapped(b'exe-old')
            fb.shelve_other(game, NEW)
            self.assertFalse(os.path.exists(swap) or os.path.exists(os.path.join(game, 'mod_swap')))
            self.finished(game, NEW, b'exe-new')
            os.makedirs(os.path.join(game, 'mod_swap'))                # the new version's folder is shelved with it, not mixed in
            self.assertTrue(fb.unshelve(game, shelf, stamp))
            self.assertEqual((fb.read_swap(swap), fb.read_swap(note)), (name, name))
            self.assertEqual(os.listdir(os.path.join(game, 'mod_swap')), [name])
            # one that Set up was stopped in the middle of changing is built again, not put back
            fb.write_swap(swap, None)
            fb.shelve_other(game, NEW)
            self.assertFalse(fb.unshelve(game, shelf, stamp))
            # a later build of the same version leaves its .swap when the shelved one, without mods, comes back over it
            self.finished(game, OLD, b'exe-old')
            fb.write_swap(note, None)
            fb.shelve_other(game, NEW)
            swapped(b'exe-mods')
            self.assertTrue(fb.unshelve(game, shelf, stamp))
            self.assertEqual(read(os.path.join(game, 'ObeliskChamber.exe')), b'exe-old')
            self.assertFalse(os.path.exists(swap) or os.path.exists(note))
        finally:
            fb.exe_header = exe_header

    def test_unshelve_sets_the_other_build_aside_itself(self):
        game = os.path.join(self.tmp, 'game')
        stamp_old = self.finished(game, OLD, b'exe-old')
        fb.shelve_other(game, NEW)
        self.finished(game, NEW, b'exe-new')                           # the new version built and in place
        _, shelf = fb.build_paths(game, OLD)
        _, new_shelf = fb.build_paths(game, NEW)
        self.assertTrue(fb.unshelve(game, shelf, stamp_old))           # back to the old one, without shelving by hand
        self.assertEqual(read(os.path.join(game, 'ObeliskChamber.exe')), b'exe-old')
        self.assertEqual(read(os.path.join(new_shelf, 'ObeliskChamber.exe')), b'exe-new')

    def test_shelve_puts_back_what_it_moved_when_a_file_is_held(self):
        game = os.path.join(self.tmp, 'game')
        self.finished(game, OLD, b'exe-old')
        real = fb.replace_retry
        def held(src, dst):
            if src.endswith('ObeliskChamber.sites'):
                raise PermissionError('in use')
            real(src, dst)
        fb.replace_retry = held
        try:
            with self.assertRaises(fb.Fail):
                fb.shelve_other(game, NEW)
        finally:
            fb.replace_retry = real
        self.assertEqual(read(os.path.join(game, 'ObeliskChamber.exe')), b'exe-old')
        self.assertTrue(os.path.isfile(os.path.join(game, 'build', 'done.json')))
        self.assertTrue(os.path.isfile(os.path.join(game, 'exefs', 'main')))

    def test_unshelve_refuses_a_changed_exe(self):
        game = os.path.join(self.tmp, 'game')
        stamp = self.finished(game, OLD, b'exe-old')
        fb.shelve_other(game, NEW)
        _, shelf = fb.build_paths(game, OLD)
        with open(os.path.join(shelf, 'ObeliskChamber.exe'), 'wb') as f:
            f.write(b'damaged')
        self.assertFalse(fb.unshelve(game, shelf, stamp))


class ShaderStampCheck(unittest.TestCase):
    """check(): an unfinished shader stamp ({"complete": false}, written while translate_shaders works) keeps the exe; a finished
    stamp from another translator version does not."""
    def run_check(self, stamp):
        from unittest import mock
        game = tempfile.mkdtemp(prefix='fefw_stamp_')
        self.addCleanup(shutil.rmtree, game, True)
        os.makedirs(os.path.join(game, 'build'))
        os.makedirs(os.path.join(game, 'shader_cache'))
        open(os.path.join(game, 'ObeliskChamber.exe'), 'wb').close()
        with open(os.path.join(game, 'build', 'done.json'), 'w') as f:
            json.dump({'format': fb.FORMAT, 'tools': {'k': 'v'}, 'main_build_id': OLD, 'exe_sha256': sha(b'')}, f)
        if stamp is not None:
            with open(os.path.join(game, 'shader_cache', 'setup.json'), 'w') as f:
                json.dump(stamp, f)
        with mock.patch.multiple(fb, load_tune=mock.DEFAULT, select_build=mock.DEFAULT, hash_build=mock.Mock(return_value={'version': 'x'}),
                                 collect_exefs_patches=mock.Mock(return_value=([], {}, None)), module_patches=mock.Mock(return_value=False),
                                 layered_exefs=mock.Mock(return_value=False), exefs_patch_stamp=mock.DEFAULT,
                                 mod_sites_stamp=mock.DEFAULT, collect_mod_sites=mock.DEFAULT, tool_stamp=mock.Mock(return_value={'k': 'v'})):
            return fb.check(game, 'fma')

    def test_unfinished_stamp_keeps_the_exe(self):
        self.assertTrue(self.run_check({'complete': False, 'versions': {}})[0])

    def test_no_stamp_keeps_the_exe(self):
        self.assertTrue(self.run_check(None)[0])

    def test_other_translator_version_rebuilds(self):
        ok, why = self.run_check({'complete': True, 'translator_version': fb.SHADER_TRANSLATOR_VERSION - 1})
        self.assertFalse(ok)
        self.assertIn('shader translator', why)

    def test_same_translator_version_keeps_the_exe(self):
        self.assertTrue(self.run_check({'complete': True, 'translator_version': fb.SHADER_TRANSLATOR_VERSION})[0])


if __name__ == '__main__':
    unittest.main()
