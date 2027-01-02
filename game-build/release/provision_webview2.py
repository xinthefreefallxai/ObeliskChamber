# SPDX-License-Identifier: GPL-3.0-or-later
"""Provision or refresh the Proton GUI runtime. Rust verifies the signed feed."""
import ctypes as c
import hashlib
import json
from pathlib import Path, PureWindowsPath
import shutil
import sys
import urllib.error
import urllib.request


def manifest():
    url = 'https://raw.githubusercontent.com/xinthefreefallxai/ObeliskChamber/master/launcher/src-tauri/webview2.json'
    with urllib.request.urlopen(url, timeout=8) as response:
        data = response.read(8193)
        if not response.url.startswith('https://') or len(data) > 8192:
            raise ValueError('Invalid WebView2 manifest response.')
        return data


def progress(percent, message):
    print(percent, message, flush=True)


def download(cab, url, size, digest):
    progress(0, 'Connecting to Microsoft...')
    check = hashlib.sha256()
    count = 0
    with urllib.request.urlopen(url, timeout=45) as response, cab.open('xb') as out:
        if not response.url.startswith('https://'):
            raise ValueError('The runtime download requires HTTPS.')
        while chunk := response.read(1024 * 1024):
            count += len(chunk)
            if count > size:
                raise ValueError('The runtime download is larger than expected.')
            out.write(chunk)
            check.update(chunk)
            progress(75 * count // size, f'Downloading {count / 1048576:.0f} of {size / 1048576:.0f} MiB from Microsoft')
    if count != size or check.hexdigest() != digest:
        raise ValueError('WebView2 download verification failed. No files were installed.')


class CabinetFile(c.Structure):
    # FILE_IN_CABINET_INFO_W, setupapi.h
    _fields_ = [('name', c.c_wchar_p), ('size', c.c_uint32), ('error', c.c_uint32),
                ('date', c.c_uint16), ('time', c.c_uint16), ('attributes', c.c_uint16),
                ('target', c.c_wchar * 260)]


def member(name, folder):
    path = PureWindowsPath(name)
    if path.anchor or len(path.parts) < 2 or path.parts[0] != folder or '..' in path.parts or ':' in name:
        raise ValueError(f'Unexpected runtime file {name}')
    return Path(*path.parts[1:])


def extract(cab, dest, version):
    """Use Wine's SetupAPI, with no dependency on an external cabextract or shell."""
    folder = f'Microsoft.WebView2.FixedVersionRuntime.{version}.x64'
    files = {}
    errors = []
    dest.mkdir()
    progress(75, 'Extracting WebView2...')

    @c.WINFUNCTYPE(c.c_uint, c.c_void_p, c.c_uint, c.c_size_t, c.c_size_t)
    def callback(context, notification, param1, param2):
        if notification != 0x11:  # SPFILENOTIFY_FILEINCABINET
            return 0
        try:
            info = CabinetFile.from_address(param1)
            relative = member(info.name, folder)
            path = dest / relative
            path.parent.mkdir(exist_ok=True, parents=True)
            info.target = str(path)
            files[relative.as_posix()] = info.size
            if len(files) % 10 == 0:
                progress(min(99, 75 + len(files) // 10), f'Extracting WebView2 ({len(files)} files)')
            return 1  # FILEOP_DOIT
        except Exception as exc:
            # ctypes callbacks must communicate errors through their return value.
            errors.append(exc)
            return 0  # FILEOP_ABORT

    ok = c.windll.setupapi.SetupIterateCabinetW(str(cab), 0, callback, None)
    if errors:
        raise errors[0]
    if not ok:
        raise c.WinError()
    for name, size in files.items():
        if (dest / name).stat().st_size != size:
            raise ValueError(f'Incomplete runtime file {name}')
    (dest / 'complete.json').write_text(json.dumps(files), encoding='utf-8')
    progress(100, 'Starting the launcher...')


def provision(work, version, url, size, digest):
    if shutil.disk_usage(work).free < size + (1 << 30):
        raise OSError('Free at least 1.5 GiB on the drive containing your Proton prefix and try again.')
    cab = work / 'runtime.cab'
    download(cab, url, size, digest)
    extract(cab, work / 'runtime', version)


if __name__ == '__main__':
    try:
        if sys.argv[1:] == ['--manifest']:
            sys.stdout.buffer.write(manifest())
        else:
            provision(Path(sys.argv[1]), sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5])
    except urllib.error.HTTPError as exc:
        print(f'Microsoft returned HTTP {exc.code}. Check for an updated launcher or use the offline option.', file=sys.stderr)
        sys.exit(1)
    except urllib.error.URLError as exc:
        print(f'Could not reach Microsoft. {exc.reason}', file=sys.stderr)
        sys.exit(1)
    except Exception as exc:
        print(str(exc), file=sys.stderr)
        sys.exit(1)
