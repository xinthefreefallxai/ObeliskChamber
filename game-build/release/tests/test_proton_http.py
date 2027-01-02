# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for the bundled Proton downloader, with no network or Wine required."""
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('proton_http', Path(__file__).resolve().parents[1] / 'proton_http.py')
http = importlib.util.module_from_spec(spec)
spec.loader.exec_module(http)


def response(data, length=None):
    stream = io.BytesIO(data)
    stream.headers = {} if length is None else {'Content-Length': str(length)}
    return stream


class HttpTests(unittest.TestCase):
    def test_https_only_including_redirects(self):
        with self.assertRaises(ValueError):
            http.fetch('agent', 'http://example.org/', 1, 1, 0, 0, 'web')
        with self.assertRaises(ValueError):
            http.HttpsRedirect().redirect_request(None, None, 302, '', {}, 'http://example.org/')

    def test_limits_apply_before_and_during_transfers(self):
        for length in (None, 12):
            with self.assertRaises(ValueError):
                http.transfer(response(b'abcd', length), io.BytesIO(), 3, 0, 0, 0)
        with self.assertRaises(OSError):
            http.transfer(response(b'a', 2), io.BytesIO(), 0, 0, 0, 0)
        with patch.object(http.time, 'monotonic', return_value=61):
            for timeout, stall in [(30, 0), (0, 60)]:
                with self.assertRaises(TimeoutError):
                    http.transfer(response(b'a'), io.BytesIO(), 0, timeout, stall, 0)

    def test_retry_resets_both_output_modes(self):
        for to_file in (True, False):
            with tempfile.TemporaryDirectory() as tmp, patch.object(http.time, 'sleep'), \
                    patch.object(http.urllib.request, 'build_opener') as build, patch.object(http.sys, 'stdout') as stdout:
                dest = Path(tmp) / 'file with spaces.zip' if to_file else None
                stdout.buffer = io.BytesIO()
                opener = build.return_value
                opener.open.side_effect = [response(b'incomplete', 20), response(b'OK', 2)]
                http.fetch('agent', 'https://example.org/', 20, 30, 0, 1, 'github', dest)
                request = opener.open.call_args.args[0]
                self.assertEqual(request.headers['Accept'], 'application/vnd.github+json')
                self.assertEqual(request.headers['User-agent'], 'agent')
                self.assertEqual(dest.read_bytes() if dest else stdout.buffer.getvalue(), b'OK')


if __name__ == '__main__':
    unittest.main()
