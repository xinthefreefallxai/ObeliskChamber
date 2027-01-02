# SPDX-License-Identifier: GPL-3.0-or-later
"""HTTPS downloads for the Windows launcher in a Proton prefix without curl.exe."""
import http.client
import io
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path


class HttpsRedirect(urllib.request.HTTPRedirectHandler):
    max_redirections = 5

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not newurl.lower().startswith('https://'):
            raise ValueError('Only HTTPS redirects are allowed.')
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def transfer(response, out, limit, timeout, stall, start):
    length = response.headers.get('Content-Length')
    expected = int(length) if length is not None else None
    if limit and expected is not None and expected > limit:
        raise ValueError('Download exceeds the maximum allowed size.')
    count = 0
    window, previous = start, 0
    while chunk := response.read1(256 * 1024):
        count += len(chunk)
        if limit and count > limit:
            raise ValueError('Download exceeds the maximum allowed size.')
        now = time.monotonic()
        if timeout and now - start > timeout:
            raise TimeoutError('Download timed out.')
        if stall and now - window >= stall:
            if count - previous < 1024 * (now - window):
                raise TimeoutError('Download stalled.')
            window, previous = now, count
        out.write(chunk)
    if expected is not None and count != expected:
        raise OSError('Download was interrupted.')


def fetch(agent, url, limit, timeout, stall, retries, mode, dest=None):
    if not url.startswith('https://'):
        raise ValueError('Only HTTPS URLs are allowed.')
    headers = {'User-Agent': agent}
    if mode == 'github':
        headers['Accept'] = 'application/vnd.github+json'
    request = urllib.request.Request(url, headers=headers)
    opener = urllib.request.build_opener(HttpsRedirect())
    for attempt in range(retries + 1):
        try:
            start = time.monotonic()
            with opener.open(request, timeout=min(timeout or stall or 30, 30)) as response:
                if dest is None:
                    # Buffer metadata so a retry never concatenates partial JSON.
                    data = io.BytesIO()
                    transfer(response, data, limit or 16 * 1024 * 1024, timeout, stall, start)
                    sys.stdout.buffer.write(data.getbuffer())
                else:
                    with Path(dest).open('wb') as out:
                        transfer(response, out, limit, timeout, stall, start)
            return
        except (OSError, http.client.HTTPException) as exc:
            if attempt == retries or (isinstance(exc, urllib.error.HTTPError) and exc.code not in (408, 429, 500, 502, 503, 504)):
                raise
            time.sleep(2 ** attempt)


if __name__ == '__main__':
    try:
        fetch(*sys.argv[1:3], *map(int, sys.argv[3:7]), *sys.argv[7:])
    except Exception as error:
        print(str(error)[:1024], file=sys.stderr)
        sys.exit(1)
