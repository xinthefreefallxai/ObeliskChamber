# SPDX-License-Identifier: GPL-3.0-or-later
"""Proton bootstrap tests. No network, WebView2 installation or game dump required."""
import hashlib
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('webview2', Path(__file__).resolve().parents[1] / 'provision_webview2.py')
wv = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wv)


class Provision(unittest.TestCase):
    def test_manifest_is_bounded_and_requires_https(self):
        for length, scheme, valid in [(8192, 'https', True), (8193, 'https', False), (25, 'http', False)]:
            with self.subTest(length=length, scheme=scheme):
                response = io.BytesIO(b'x' * length)
                response.url = scheme + '://raw.githubusercontent.com/test'
                with patch.object(wv.urllib.request, 'urlopen', return_value=response) as request:
                    if valid:
                        self.assertEqual(wv.manifest(), b'x' * length)
                    else:
                        with self.assertRaises(ValueError):
                            wv.manifest()
                    self.assertTrue(request.call_args.args[0].endswith('/master/launcher/src-tauri/webview2.json'))

    def test_only_verified_download_reaches_extractor(self):
        expected = b'example'
        digest = hashlib.sha256(expected).hexdigest()
        for body, scheme, valid in [(expected, 'https', True), (expected, 'http', False),
                                    (b'tricked', 'https', False), (b'short', 'https', False),
                                    (expected + b'extra', 'https', False)]:
            with self.subTest(body=body, scheme=scheme), tempfile.TemporaryDirectory() as d:
                response = io.BytesIO(body)
                response.url = scheme + '://example.com/test.cab'
                with patch.object(wv.urllib.request, 'urlopen', return_value=response), \
                        patch.object(wv, 'extract') as extract, patch.object(wv, 'progress'), \
                        patch.object(wv.shutil, 'disk_usage') as usage:
                    usage.return_value.free = 2 << 30
                    args = (Path(d), 'test', 'https://example.com', len(expected), digest)
                    if valid:
                        wv.provision(*args)
                        extract.assert_called_once_with(Path(d) / 'runtime.cab', Path(d) / 'runtime', 'test')
                    else:
                        with self.assertRaises(ValueError):
                            wv.provision(*args)
                        extract.assert_not_called()

    def test_disk_space_before_network(self):
        with patch.object(wv.shutil, 'disk_usage') as usage, patch.object(wv.urllib.request, 'urlopen') as request:
            usage.return_value.free = 0
            with self.assertRaises(OSError):
                wv.provision(Path('.'), 'test', 'https://example.com', 10, '')
            request.assert_not_called()

    def test_only_paths_inside_versioned_folder(self):
        self.assertEqual(wv.member(r'fixed\locales\en-US.pak', 'fixed'), Path('locales/en-US.pak'))
        for path in ['fixed', 'different/file', 'fixed/../bad', r'fixed\C:\bad', r'\fixed\file', 'fixed/bad:stream']:
            with self.assertRaises(ValueError, msg=path):
                wv.member(path, 'fixed')


if __name__ == '__main__':
    unittest.main()
