# SPDX-License-Identifier: GPL-3.0-or-later
"""setup.py: the .nup unpacker against nup.rs's behaviour, the dump scan (dump.rs) and the ini editor (ini.rs).
Run: tools/.venv/bin/python -m unittest game-build/release/tests/test_setup.py   (needs the zstandard module for the codec 1 files)
"""
import contextlib
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import setup as S  # noqa: E402

try:
    import zstandard
except ImportError:
    zstandard = None


def make_nup(path, packages, files, dirs, children, pool_names=None, uuid=b'\x11' * 16, header_edit=None):
    """Writes a .nup the way nup.rs reads it. files: [(name, data, codec)], dirs: [(name, first_child, child_count)], children: ids (a
    directory id < len(dirs), else a file id + len(dirs)), packages: [(title, root, exefs, romfs, version, kind)]."""
    pool = bytearray()

    def name(n):
        off = len(pool)
        pool.extend(n.encode())
        return off, len(n.encode())

    body = bytearray(b'\0' * 0x80)
    extents = []
    for fname, data, codec in files:
        raw = data
        if codec == 1:
            raw = zstandard.ZstdCompressor().compress(data)
        extents.append((len(body), len(raw)))
        body += raw
    toc = bytearray()
    toc += b'TOC\x01' + struct.pack('<I', len(packages)) + struct.pack('<QQ', len(dirs), len(files))
    toc += b'\0' * 0x18                                  # pool offset and size are patched below
    toc += b'\0' * (0x30 - len(toc))
    for title, root, ex, rf, ver, kind in packages:
        toc += struct.pack('<QIIII', title, root, ex, rf, ver) + bytes([kind]) + b'\0' * (0x40 - 0x19)
    for dname, first, count in dirs:
        off, ln = name(dname)
        toc += struct.pack('<IIII', off, ln, first, count) + b'\0' * 8
    for (fname, data, codec), (eo, es) in zip(files, extents):
        off, ln = name(fname)
        toc += struct.pack('<IIQQQ', off, ln, len(data), eo, es) + b'\0' * 0x20 + bytes([codec]) + b'\0' * 0xF
    toc += b''.join(struct.pack('<I', c) for c in children)
    struct.pack_into('<QQ', toc, 0x18, len(toc), len(pool))
    toc += pool
    toc_off = len(body)
    body += toc
    sb = bytearray(0x80)
    sb[0:4] = b'NUP\x01'
    struct.pack_into('<QQ', sb, 0x08, toc_off, len(toc))
    struct.pack_into('<Q', sb, 0x40, len(body))
    sb[0x50:0x60] = uuid
    if header_edit:
        header_edit(sb)
    body[0:0x80] = sb
    with open(path, 'wb') as f:
        f.write(body)


def sample(path, codec=0, addon=True, **kw):
    """base: exefs/main (raw), romfs/a/b.bin + romfs/c.txt; update 7: the same layout with other bytes; one add-on with a romfs."""
    c = codec
    files = [('main', b'MAIN' * 100, 0), ('b.bin', bytes(range(256)) * 50, c), ('c.txt', b'text', c), ('empty', b'', 0),
             ('main', b'UPDATEMAIN', 0), ('d.bin', b'x' * 5000, c), ('dlc.bin', b'dlc', c)]
    # dirs: 0 base-root, 1 base exefs, 2 base romfs, 3 dir a, 4 update root, 5 update exefs, 6 update romfs, 7 dlc root, 8 dlc romfs
    dirs = [('', 0, 0), ('exefs', 0, 1), ('romfs', 1, 3), ('a', 4, 1), ('', 5, 0), ('exefs', 5, 1), ('romfs', 6, 1), ('', 7, 0), ('romfs', 7, 1)]
    nd = len(dirs)
    children = [nd + 0, 3, nd + 2, nd + 1, nd + 3, nd + 4, nd + 5, nd + 6]
    # fix up listings: exefs -> [main]; romfs -> [a, c.txt, empty]; a -> [b.bin]; update exefs -> [main]; update romfs -> [d.bin]; dlc romfs -> [dlc.bin]
    children = [nd + 0,                 # 0: base exefs
                3, nd + 2, nd + 3,      # 1-3: base romfs: a, c.txt, empty
                nd + 1,                 # 4: a: b.bin
                nd + 4,                 # 5: update exefs
                nd + 5,                 # 6: update romfs
                nd + 6]                 # 7: dlc romfs
    packages = [(0x04007EF01F8AE000, 0, 1, 2, 0, 0), (0x04007EF01F8AE800, 4, 5, 6, 131072, 1)]
    if addon:
        packages.append((0x04007EF01F8AF001, 7, NO, 8, 0, 2))
    make_nup(path, packages, files, dirs, children, **kw)


NO = S.NO_DIR


class NupTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='setup-test-')
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.nup = os.path.join(self.tmp, 'g.nup')

    def read(self, *p):
        with open(os.path.join(self.tmp, 'out', *p), 'rb') as f:
            return f.read()

    def extract(self):
        calls = []
        S.nup_extract(self.nup, os.path.join(self.tmp, 'out'), lambda d, t, n: calls.append((d, t, n)))
        return calls

    def test_layout_of_base_update_and_addon(self):
        sample(self.nup)
        calls = self.extract()
        self.assertEqual(self.read('base', 'exefs', 'main'), b'MAIN' * 100)
        self.assertEqual(self.read('base', 'romfs', 'a', 'b.bin'), bytes(range(256)) * 50)
        self.assertEqual(self.read('base', 'romfs', 'c.txt'), b'text')
        self.assertEqual(self.read('base', 'romfs', 'empty'), b'')
        self.assertEqual(self.read('updates', '131072', 'exefs', 'main'), b'UPDATEMAIN')
        self.assertEqual(self.read('updates', '131072', 'romfs', 'd.bin'), b'x' * 5000)
        self.assertEqual(self.read('dlc', '04007EF01F8AF001', 'romfs', 'dlc.bin'), b'dlc')
        self.assertEqual(self.read('.nup_done').decode(), '11' * 16 + ':%d:dlc' % os.path.getsize(self.nup))
        self.assertEqual(calls[-1][0], calls[-1][1])                    # the last report is done == total
        self.assertEqual(calls[-1][1], 400 + 12800 + 4 + 0 + 10 + 5000 + 3)

    @unittest.skipUnless(zstandard, 'zstandard is not installed')
    def test_zstd_files(self):
        sample(self.nup, codec=1)
        self.extract()
        self.assertEqual(self.read('base', 'romfs', 'a', 'b.bin'), bytes(range(256)) * 50)
        self.assertEqual(self.read('updates', '131072', 'romfs', 'd.bin'), b'x' * 5000)

    def test_a_finished_unpack_is_reused(self):
        sample(self.nup)
        self.extract()
        marker = os.path.join(self.tmp, 'out', 'base', 'extra')
        open(marker, 'w').close()
        self.assertEqual(self.extract(), [])                            # nothing read again
        self.assertTrue(os.path.exists(marker))
        self.assertTrue(S.nup_current(self.nup, os.path.join(self.tmp, 'out')))

    def test_an_unfinished_unpack_starts_over(self):
        sample(self.nup)
        self.extract()
        os.remove(os.path.join(self.tmp, 'out', '.nup_done'))
        open(os.path.join(self.tmp, 'out', 'stale'), 'w').close()
        self.extract()
        self.assertFalse(os.path.exists(os.path.join(self.tmp, 'out', 'stale')))
        self.assertEqual(self.read('base', 'romfs', 'c.txt'), b'text')

    def test_a_package_without_addons_has_no_dlc_stamp(self):
        sample(self.nup, addon=False)
        self.extract()
        self.assertFalse(self.read('.nup_done').decode().endswith(':dlc'))
        self.assertFalse(os.path.exists(os.path.join(self.tmp, 'out', 'dlc')))

    def test_errors_use_the_launchers_messages(self):
        def fails(text):
            with self.assertRaises(S.Fail) as cm:
                self.extract()
            self.assertIn(text, str(cm.exception))

        open(self.nup, 'wb').write(b'tiny')
        fails('too small')
        sample(self.nup, header_edit=lambda sb: sb.__setitem__(slice(0, 4), b'XXXX'))
        fails('wrong header')
        sample(self.nup, header_edit=lambda sb: struct.pack_into('<I', sb, 0x4C, 1))
        fails('features')
        sample(self.nup)
        with open(self.nup, 'ab') as f:
            f.write(b'x')
        fails('size mismatch')

    def test_unsafe_names_are_refused(self):
        for bad in ('..', 'a/b', 'a\\b', 'c:x', ''):
            make_nup(self.nup, [(1, 0, 1, NO, 0, 0)], [(bad, b'x', 0)], [('', 0, 0), ('exefs', 0, 1)], [2])
            shutil.rmtree(os.path.join(self.tmp, 'out'), ignore_errors=True)
            with self.assertRaises(S.Fail) as cm:
                self.extract()
            self.assertIn('unsafe file name', str(cm.exception), bad)

    def test_unknown_codec_and_bad_sizes(self):
        make_nup(self.nup, [(1, 0, 1, NO, 0, 0)], [('main', b'abc', 7)], [('', 0, 0), ('exefs', 0, 1)], [2])
        with self.assertRaises(S.Fail) as cm:
            self.extract()
        self.assertIn('unknown compression (7)', str(cm.exception))
        shutil.rmtree(os.path.join(self.tmp, 'out'), ignore_errors=True)
        # the file claims more bytes than its stored extent holds
        make_nup(self.nup, [(1, 0, 1, NO, 0, 0)], [('main', b'abc', 0)], [('', 0, 0), ('exefs', 0, 1)], [2])
        data = bytearray(open(self.nup, 'rb').read())
        toc_off = struct.unpack_from('<Q', data, 8)[0]
        file_rec = toc_off + 0x30 + 0x40 + 2 * 0x18
        struct.pack_into('<Q', data, file_rec + 8, 10)
        open(self.nup, 'wb').write(data)
        with self.assertRaises(S.Fail) as cm:
            self.extract()
        self.assertIn('wrong size after unpacking', str(cm.exception))

    def test_no_base_or_update(self):
        make_nup(self.nup, [(1, 0, NO, 1, 0, 2)], [('x', b'x', 0)], [('', 0, 0), ('romfs', 0, 1)], [2])
        with self.assertRaises(S.Fail) as cm:
            self.extract()
        self.assertIn('no base game or update', str(cm.exception))


def nso(bid_hex):
    h = bytearray(0x60)
    h[:4] = b'NSO0'
    h[0x40:0x54] = bytes.fromhex(bid_hex)
    return bytes(h)


GOOD = 'db93b0125f4850601d61c3edde012f8eb2ecfe77'
OTHER = '45eac7636ffc32c7' + '00' * 12


class DumpTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='setup-dump-')
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def mk(self, *rel, bid=GOOD, romfs=True, files=S.EXEFS_FILES):
        d = os.path.join(self.tmp, *rel)
        os.makedirs(os.path.join(d, 'exefs'))
        for n in files:
            open(os.path.join(d, 'exefs', n), 'wb').write(nso(bid) if n == 'main' else b'x')
        if romfs:
            os.makedirs(os.path.join(d, 'romfs'))

    def test_a_plain_folder(self):
        self.mk()
        c, dlc = S.scan_dump(self.tmp, GOOD, 'update 131072')
        self.assertEqual((c['kind'], dlc), ('folder', None))

    def test_the_newest_complete_candidate_with_the_supported_main(self):
        self.mk('updates', '131072')
        self.mk('updates', '9', bid=OTHER)
        self.mk('updates', '262144', bid=OTHER)             # newer, but another build
        self.mk('base', bid=GOOD)
        c, _ = S.scan_dump(self.tmp, GOOD, 'update 131072')
        self.assertEqual((c['kind'], c['version']), ('update', '131072'))

    def test_every_build_of_dump_hashes_is_accepted(self):
        ids, names = S.supported_builds()
        self.assertGreaterEqual(len(ids), 2)
        for b in ids:
            self.mk('updates', b[:4], bid=b)
            c, _ = S.scan_dump(self.tmp, ids, names)
            self.assertEqual(c['version'], b[:4])
            shutil.rmtree(os.path.join(self.tmp, 'updates'))
        self.mk(bid=OTHER)
        with self.assertRaises(S.Fail) as cm:
            S.scan_dump(self.tmp, ids, names)
        self.assertIn(names, str(cm.exception))

    def test_version_order_is_numeric_and_descending(self):
        self.assertEqual(sorted(['9', '131072', 'b', '10', 'a'], key=S.version_key), ['131072', '10', '9', 'b', 'a'])

    def test_wrong_version_and_incomplete_dumps_say_why(self):
        self.mk(bid=OTHER)
        with self.assertRaises(S.Fail) as cm:
            S.scan_dump(self.tmp, GOOD, 'update 131072')
        self.assertIn('different version', str(cm.exception))
        shutil.rmtree(self.tmp)
        os.makedirs(self.tmp)
        self.mk(files=['main'])
        with self.assertRaises(S.Fail) as cm:
            S.scan_dump(self.tmp, GOOD, 'update 131072')
        self.assertIn('No usable game files', str(cm.exception))

    def test_dlc_folders_need_a_title_id_and_a_romfs(self):
        d = os.path.join(self.tmp, 'dlc')
        os.makedirs(os.path.join(d, '04007ef01f8af002', 'romfs'))
        os.makedirs(os.path.join(d, '04007EF01F8AF001', '0', 'romfs'))
        os.makedirs(os.path.join(d, '04007EF01F8AF003'))
        os.makedirs(os.path.join(d, 'notes', 'romfs'))
        self.assertEqual(S.scan_dlc(d), ['04007EF01F8AF001', '04007EF01F8AF002'])
        self.assertEqual(S.scan_dlc(os.path.join(d, 'missing')), [])

    def test_a_folder_that_is_not_a_dump(self):
        with self.assertRaises(S.Fail):
            S.scan_dump(self.tmp, GOOD, '')
        with self.assertRaises(S.Fail):
            S.scan_dump(os.path.join(self.tmp, 'nope'), GOOD, '')


class IniTests(unittest.TestCase):
    SAMPLE = '# header comment\r\n\r\n[display]\r\nwindow_mode = windowed ; keep\r\nvsync=1\r\nUnknownKey = 5\r\n\r\n[mouse]\r\nyaw = 0.5\r\n'

    def test_edits_keep_everything_else(self):
        ini = S.Ini(self.SAMPLE)
        self.assertEqual(ini.get('DISPLAY', 'Window_Mode'), 'windowed')
        ini.set('display', 'window_mode', 'borderless')
        ini.set('display', 'vsync', '0')
        out = ini.text()
        self.assertIn('window_mode = borderless ; keep\r\n', out)
        self.assertIn('vsync=0\r\n', out)
        self.assertIn('UnknownKey = 5\r\n', out)
        self.assertTrue(out.startswith('# header comment\r\n'))
        self.assertTrue(out.endswith('yaw = 0.5\r\n'))

    def test_inserts_keys_and_sections(self):
        ini = S.Ini(self.SAMPLE)
        ini.set('display', 'fps_limit', 'auto')
        ini.set('audio', 'volume', '0.5')
        out = ini.text()
        self.assertIn('UnknownKey = 5\r\nfps_limit = auto\r\n\r\n[mouse]', out)
        self.assertTrue(out.endswith('[audio]\r\nvolume = 0.5\r\n'))
        self.assertEqual(S.Ini(out).get('audio', 'volume'), '0.5')

    def test_paths_with_comment_chars_are_quoted(self):
        ini = S.Ini('[x]\n')
        ini.set('fs', 'romfs', '/a b/x ; y')
        self.assertEqual(ini.get('fs', 'romfs'), '/a b/x ; y')
        self.assertIn('"/a b/x ; y"', ini.text())
        ini.set('fs', 'romfs', '/plain/path')
        self.assertEqual(ini.text(), '[x]\n\n[fs]\nromfs = /plain/path\n')

    def test_lf_files_stay_lf_and_empty_values_work(self):
        ini = S.Ini('[fs]\nsave_dir = \n')
        ini.set('fs', 'save_dir', '/s')
        self.assertEqual(ini.text(), '[fs]\nsave_dir = /s\n')
        ini.set('fs', 'save_dir', '')
        self.assertEqual(ini.get('fs', 'save_dir'), '')


class InstallTests(unittest.TestCase):
    def test_ini_paths_are_absolute(self):
        A = os.path.abspath   # on Windows '/play/game' becomes '<drive>:\\play\\game'
        i = S.Install('/play/game', '/dump/exefs', '/play/game/nup_dump/updates/131072/romfs', '/elsewhere/dlc')
        self.assertEqual(i.ini_path(i.exefs), A('/play/game/exefs'))
        self.assertEqual(i.ini_path(i.romfs), A('/play/game/nup_dump/updates/131072/romfs'))
        self.assertEqual(i.ini_path(i.dlc), A('/elsewhere/dlc'))
        owned = dict(((s, k), v) for s, k, v in i.owned())
        self.assertEqual(owned[('nvn', 'shader_cache')], A(os.path.join('/play/game', 'shader_cache', 'spirv')))
        self.assertEqual(owned[('nvn', 'bc7_cache')], A(os.path.join('/play/game', 'shader_cache', 'bc7')))
        self.assertEqual(owned[('fs', 'mods')], A(os.path.join('/play/game', 'mods')))

    def test_no_addons_leave_the_aoc_dir_empty(self):
        i = S.Install('/play/game', '/dump/exefs', '/dump/romfs', None)
        self.assertEqual(dict(((s, k), v) for s, k, v in i.owned())[('aoc', 'dir')], '')


class ShaderStampTests(unittest.TestCase):
    """The shader stamp and the lighting marker: replaced inputs and a failed lighting edit are not 'current'."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.inst = S.Install(os.path.join(self.tmp, 'game'), os.path.join(self.tmp, 'dump', 'exefs'),
                              os.path.join(self.tmp, 'dump', 'romfs'), None)
        os.makedirs(self.inst.romfs)
        os.makedirs(self.inst.exefs)
        os.makedirs(self.inst.spirv)
        self.put(os.path.join(self.inst.romfs, 'shader', 'a.bfsha'), b'A' * 10)
        self.put(os.path.join(self.inst.romfs, 'text', 'b.msbt'), b'B' * 10)
        self.put(os.path.join(self.inst.exefs, 'main'), b'NSO0' + b'\0' * 0x50)
        self.put(os.path.join(self.inst.dump_exefs, 'main'), b'NSO0' + b'\0' * 0x50)
        self.put(os.path.join(self.inst.dump_exefs, 'sdk'), b'S' * 10)
        self.put(os.path.join(self.inst.spirv, 'results.tsv'), b'hash\n')
        S.write_json(self.inst.stamp, {'complete': True, 'translator_version': S.SHADER_TRANSLATOR_VERSION,
                                       'romfs': self.inst.ini_path(self.inst.romfs), 'crashed': 0, 'intel_shaders': False,
                                       'inputs': S.shader_inputs_id(self.inst)})

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    @staticmethod
    def put(path, data):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(data)

    def test_a_replaced_shader_file_at_the_same_path_is_not_current(self):
        self.assertTrue(S.shaders_current(self.inst))
        self.put(os.path.join(self.inst.romfs, 'shader', 'a.bfsha'), b'A' * 11)
        self.assertFalse(S.shaders_current(self.inst))

    def test_a_rebuild_of_the_installs_main_keeps_the_shaders(self):
        self.put(os.path.join(self.inst.exefs, 'main'), b'NSO0' + b'\0' * 0x60)   # fefw_build.py writes exefs/main on every build
        self.assertTrue(S.shaders_current(self.inst))

    def test_a_changed_sdk_nso_or_ktgl_asset_is_not_current(self):
        self.put(os.path.join(self.inst.dump_exefs, 'sdk'), b'S' * 11)
        self.assertFalse(S.shaders_current(self.inst))

    def test_other_romfs_files_do_not_matter(self):
        self.put(os.path.join(self.inst.romfs, 'text', 'b.msbt'), b'B' * 11)
        self.assertTrue(S.shaders_current(self.inst))

    def test_a_failed_lighting_edit_writes_no_marker_and_leaves_no_module(self):
        inst = self.inst
        tool = os.path.join(self.tmp, 'lighting_edit.py')
        self.put(tool, b'')

        class Runner:
            calls = 0

            def run(self, cmd, cwd=None):
                Runner.calls += 1
                ShaderStampTests.put(os.path.join(inst.edited, 'half.spv'), b'x')   # a tool that dies half way
                return 1, 'compiler failed'

        old_tool, old_which, old_progress = S.lighting_tool, S.shutil.which, S.progress
        S.lighting_tool, S.shutil.which, S.progress = (lambda: tool), (lambda *a, **k: '/bin/true'), (lambda *a: None)
        try:
            S.lighting_step(inst, Runner(), True)
            self.assertFalse(os.path.exists(os.path.join(inst.edited, 'setup.json')))
            self.assertEqual(S.edited_modules(inst), [])
            self.assertFalse(S.lighting_current(inst, True))
            S.lighting_step(inst, Runner(), True)   # the next setup tries again
            self.assertEqual(Runner.calls, 2)
        finally:
            S.lighting_tool, S.shutil.which, S.progress = old_tool, old_which, old_progress

    def test_a_same_size_file_replaced_within_one_second_is_not_current(self):
        f = os.path.join(self.inst.romfs, 'shader', 'a.bfsha')
        st = os.stat(f)
        self.put(f, b'C' * 10)
        os.utime(f, ns=(st.st_atime_ns, st.st_mtime_ns + 1000))   # same size, same whole second
        self.assertFalse(S.shaders_current(self.inst))

    def test_a_dump_replaced_after_a_stopped_translation_is_extracted_again(self):
        inst = self.inst
        os.remove(inst.stamp)
        # a run that stopped in the translation left the corpus of the old dump, with its marker
        self.put(os.path.join(inst.corpus, 'unique.tsv'), b'old')
        S.write_json(os.path.join(inst.corpus, 'setup-corpus.json'), S.corpus_marker(inst, S.shader_inputs_id(inst)))
        self.put(os.path.join(inst.romfs, 'shader', 'a.bfsha'), b'N' * 12)   # the player replaces the dump at the same path
        calls = []

        class Runner:
            def run(self, cmd, cwd=None):
                calls.append(cmd)
                if '--batch' in cmd:
                    ShaderStampTests.put(os.path.join(inst.spirv, 'results.tsv'), b'hash\n')
                else:
                    ShaderStampTests.put(os.path.join(inst.corpus, 'unique.tsv'), b'new')
                return 0, None

        harness = os.path.join(self.tmp, 'harness')
        self.put(harness, b'')
        old = S.harness, S.progress
        S.harness, S.progress = (lambda: harness), (lambda *a: None)
        try:
            S.step_shaders(inst, Runner(), 1, False)
        finally:
            S.harness, S.progress = old
        self.assertTrue(any(S.extractor() in c for c in calls), calls)   # not 'Reusing the shaders found earlier'
        self.assertTrue(S.shaders_current(inst))

    def test_the_lighting_tool_reports_a_compiler_failure_as_retryable(self):
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'tools', 'shaders', 'lighting_edit.py')
        if not os.path.isfile(path):
            self.skipTest('a staged release has no tools sources here')
        import importlib.util
        spec = importlib.util.spec_from_file_location('lighting_edit_under_test', path)
        L = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(L)

        def edit_one(*a, **k):
            raise L.ToolFail('glslang could not compile the edited shader: 1 error')

        out = os.path.join(self.tmp, 'edited')
        old_argv = sys.argv
        L.edit_one, L.find_tool = edit_one, (lambda given, names: '/bin/true')
        sys.argv = ['lighting_edit.py', '--spirv', self.inst.spirv, '--out', out]
        try:
            with contextlib.redirect_stdout(io.StringIO()) as o:
                rc = L.main()
        finally:
            sys.argv = old_argv
        self.assertEqual(rc, L.EXIT_RETRY)
        self.assertIn('@error ', o.getvalue())
        self.assertEqual([f for f in os.listdir(out) if f.endswith('.spv')], [])

        # the real edit_one: a failing spirv-cross on a shader the edit is meant for is a tool failure; on a shader it was not
        # measured on, the edit is taken not to fit and the shader is left alone (not retried every run)
        # tools that are not there (quarantined, deleted): retried, with the contract the launcher reads (exit 3 + edit.json "failed")
        L.find_tool = lambda given, names: None
        stale = os.path.join(out, next(iter(L.TARGETS)) + '.spv')
        self.put(stale, b'old edit')
        sys.argv = ['lighting_edit.py', '--spirv', self.inst.spirv, '--out', out]
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                rc = L.main()
        finally:
            sys.argv = old_argv
        self.assertEqual(rc, L.EXIT_RETRY)
        self.assertTrue(json.load(open(os.path.join(out, 'edit.json')))['failed'])
        self.assertFalse(os.path.exists(stale))

        # a crash code from the tool (NTSTATUS on Windows, unsigned as Python reports it) is a tool failure, not a refusal
        old_run = L.subprocess.run
        L.subprocess.run = lambda *a, **k: subprocess.CompletedProcess(a[0], 0xC0000005, stdout='')
        try:
            with self.assertRaises(L.ToolFail) as cm:
                L.run(['spirv-cross'])
            self.assertNotIsInstance(cm.exception, L.ToolReject)
        finally:
            L.subprocess.run = old_run

        if os.name == 'nt':
            return   # the stand-in tools below are POSIX executables (/bin/false, a shell script)
        h = next(iter(L.TARGETS))
        self.put(os.path.join(self.inst.spirv, h + '.spv'), struct.pack('<5I', 0x07230203, 0x10000, 0, 8, 0))
        L2 = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(L2)
        with self.assertRaises(L2.ToolFail):
            L2.edit_one(h, self.inst.spirv, out, '/bin/false', '/bin/false', True, None)
        L2.verify_exact = lambda *a: ('pass', '')
        r = L2.edit_one(h, self.inst.spirv, out, '/bin/false', '/bin/false', False, None, verify='/bin/true')
        self.assertIsInstance(r, str)
        self.assertIn('left alone', r)
        # a tool that does not run (missing, no permission, timeout, crash) is retried on an unmeasured shader too
        missing = os.path.join(self.tmp, 'no-such-spirv-cross')
        with self.assertRaises(L2.ToolFail) as cm:
            L2.edit_one(h, self.inst.spirv, out, missing, missing, False, None, verify='/bin/true')
        self.assertNotIsInstance(cm.exception, L2.ToolReject)
        crash = os.path.join(self.tmp, 'crash.sh')
        self.put(crash, b'#!/bin/sh\nkill -SEGV $$\n')
        os.chmod(crash, 0o755)
        with self.assertRaises(L2.ToolFail) as cm:
            L2.edit_one(h, self.inst.spirv, out, crash, crash, False, None, verify='/bin/true')
        self.assertNotIsInstance(cm.exception, L2.ToolReject)


class VersionTests(unittest.TestCase):
    def test_shader_translator_version_matches_fefw_build_and_launcher(self):
        """fefw_build.py --check compares the shader stamp setup.py writes with its own number: unequal, a fresh install is never current."""
        import re
        here = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
        fb = open(os.path.join(here, 'fefw_build.py'), encoding='utf-8').read()
        self.assertEqual(int(re.search(r'^SHADER_TRANSLATOR_VERSION = (\d+)', fb, re.M).group(1)), S.SHADER_TRANSLATOR_VERSION)
        rs = os.path.join(here, '..', '..', 'launcher', 'src-tauri', 'src', 'setup.rs')
        if os.path.isfile(rs):   # a staged release has no launcher sources
            m = re.search(r'const SHADER_TRANSLATOR_VERSION: u32 = (\d+);', open(rs, encoding='utf-8').read())
            self.assertEqual(int(m.group(1)), S.SHADER_TRANSLATOR_VERSION)


if __name__ == '__main__':
    unittest.main()
