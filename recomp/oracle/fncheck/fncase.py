# SPDX-License-Identifier: GPL-3.0-or-later
"""File format of whole-function test cases (fncheck): one entry state of a guest function, or a memory image.

A file holds a JSON header and memory regions, each a run of whole 4 KiB pages:

    b'NXFC' | u32 version (1) | u32 header length | header (UTF-8 JSON) | zero padding to 16 bytes | the regions' bytes, in order

Header keys:
    kind      'case' (an entry state), 'base' (memory shared by every case of a recording: the module's segments) or
              'modules' (the other modules' code, laid over the base when a check follows imports)
    modules   base: [[name, base, size]] of every module in load order (fncheck.py link_imports)
    fn        guest address of the function (case)
    regs      x (31 values), sp, v (32 values, each a 32-digit hex string, high half first), nzcv (4 bits), fpcr, fpsr,
              tpidr, tpidrro (case)
    regions   list of [address, size, flags]: flags bit 0 = writable (compared after the run), bit 1 = code
    note      free text (where the case came from)
    rec       optional: an id of the recording run, the same in its base and its cases (fncheck check skips cases of another run)

A case is replayed over its base: the case's pages replace the base's pages at the same addresses. Files written from a
game's memory are game data: they stay on the PC that recorded them (work\\fncheck), never in the repository.
"""
import json
import struct

MAGIC = b'NXFC'
VERSION = 1
PAGE = 0x1000
W, X = 1, 2          # region flags


class Mem:
    """Pages by address (4 KiB aligned). `flags[page]` holds the region flags of each page."""

    def __init__(self):
        self.pages, self.flags = {}, {}

    def add(self, addr, data, flags):
        assert addr % PAGE == 0 and len(data) % PAGE == 0, 'regions are whole pages'
        for o in range(0, len(data), PAGE):
            self.pages[addr + o] = bytes(data[o:o + PAGE])
            self.flags[addr + o] = flags

    def overlay(self, other):
        out = Mem()
        out.pages, out.flags = dict(self.pages), dict(self.flags)
        out.pages.update(other.pages)
        out.flags.update(other.flags)
        return out

    def runs(self):
        """Contiguous runs of pages with equal flags: [(address, bytes, flags)]."""
        out = []
        for a in sorted(self.pages):
            if out and out[-1][0] + len(out[-1][1]) == a and out[-1][2] == self.flags[a]:
                out[-1][1].extend(self.pages[a])
            else:
                out.append([a, bytearray(self.pages[a]), self.flags[a]])
        return [(a, bytes(b), f) for a, b, f in out]


def write(path, header, mem):
    runs = mem.runs()
    header = dict(header)
    header['regions'] = [[a, len(b), f] for a, b, f in runs]
    h = json.dumps(header, separators=(',', ':')).encode()
    with open(path, 'wb') as f:
        f.write(MAGIC + struct.pack('<II', VERSION, len(h)) + h)
        f.write(b'\0' * (-(12 + len(h)) % 16))
        for _, b, _ in runs:
            f.write(b)


def read(path):
    with open(path, 'rb') as f:
        data = f.read()
    if data[:4] != MAGIC:
        raise ValueError('%s: not an fncheck file' % path)
    ver, hl = struct.unpack_from('<II', data, 4)
    if ver != VERSION:
        raise ValueError('%s: version %d, expected %d' % (path, ver, VERSION))
    header = json.loads(data[12:12 + hl])
    p = 12 + hl
    p += -p % 16
    mem = Mem()
    for a, size, fl in header['regions']:
        mem.add(a, data[p:p + size], fl)
        p += size
    return header, mem


def read_header(path):
    """The JSON header alone, without reading the regions (a game's base file is tens of MB)."""
    with open(path, 'rb') as f:
        head = f.read(12)
        if head[:4] != MAGIC:
            raise ValueError('%s: not an fncheck file' % path)
        ver, hl = struct.unpack_from('<II', head, 4)
        if ver != VERSION:
            raise ValueError('%s: version %d, expected %d' % (path, ver, VERSION))
        return json.loads(f.read(hl))


def empty_regs():
    return {'x': [0] * 31, 'sp': 0, 'v': ['0' * 32] * 32, 'nzcv': 0, 'fpcr': 0, 'fpsr': 0, 'tpidr': 0, 'tpidrro': 0}
