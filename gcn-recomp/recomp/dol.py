"""DOL loader, disc image reader and dtk symbols.txt parser."""
import bisect
import os
import re
import struct


class DiscImage:
    """Positional reads from a GameCube disc image: a plain .iso, or a CISO.

    CISO is a 0x8000-byte header -- "CISO", a little-endian block size, then one byte
    per block saying whether that block is stored -- followed by the stored blocks in
    order. Blocks that are not stored read as zero.

    `path` may also be a directory: a tree that tools/extract_disc.py made from an image,
    holding the disc's files beside a `disc.manifest` that names the disc offset each one
    came from. Reads are served from those files, and anything the manifest does not
    cover is the disc's padding, which reads as zero.
    """

    def __init__(self, path):
        self.f = None
        self.block = 0
        self.spans = []      # (start, end) of each file's bytes on the disc
        self.files = []      # (path, offset into that file) for each span
        if os.path.isdir(path):
            self._open_tree(path)
            return
        self.f = open(path, 'rb')
        hdr = self.f.read(0x8000)
        if hdr[0x440:0x448] == b'GCNJOIN1':   # english_disc.py: the original disc with a patch's data, as runtime/hw/di.cpp reads it
            self._open_joined(path)
            return
        if hdr[:4] == b'CISO':
            self.block = struct.unpack('<I', hdr[4:8])[0]
            self.map = {}
            stored = 0
            for i, present in enumerate(hdr[8:]):
                if present == 1:
                    self.map[i] = stored
                    stored += 1

    def _open_joined(self, path):
        self.f.seek(0x440)
        h = self.f.read(32)
        n = struct.unpack('<I', h[8:12])[0]
        folder = os.path.dirname(os.path.abspath(path))
        for name in os.listdir(folder):
            original = os.path.join(folder, name)
            if os.path.isfile(original):
                with open(original, 'rb') as f:
                    if f.read(6) == h[24:30]:
                        break
        else:
            original = None      # the program itself is in this file; only the game's data needs the original disc
        self.f.seek(0x460)
        for _ in range(n):
            start, end, at = struct.unpack('<3Q', self.f.read(24))
            self.spans.append((start, end))
            self.files.append((path if at >> 63 else original, at & ~(1 << 63)))
        self.f = None

    def _open_tree(self, path):
        manifest = os.path.join(path, 'disc.manifest')
        if not os.path.isfile(manifest):
            raise SystemExit(f'error: {path} is a directory but has no disc.manifest')
        for line in open(manifest):
            line = line.strip()
            if not line.startswith('extent '):
                continue
            _, off, size, foff, name = line.split(None, 4)
            off, size, foff = int(off, 16), int(size, 16), int(foff, 16)
            self.spans.append((off, off + size))
            self.files.append((os.path.join(path, name), foff))
        if not self.spans:
            raise SystemExit(f'error: {manifest} lists no files')

    def _read_tree(self, offset, n):
        out = bytearray(n)
        while n:
            i = bisect.bisect_right(self.spans, (offset, float('inf'))) - 1
            if i < 0 or offset >= self.spans[i][1]:      # padding between files
                nxt = self.spans[i + 1][0] if i + 1 < len(self.spans) else offset + n
                k = min(n, nxt - offset)
            else:
                start, end = self.spans[i]
                k = min(n, end - offset)
                path, foff = self.files[i]
                if path is None:
                    raise SystemExit('error: this part needs the original disc image beside english.dat')
                with open(path, 'rb') as f:
                    f.seek(foff + offset - start)
                    data = f.read(k)
                if len(data) != k:
                    raise SystemExit(f'error: {path} is shorter than the manifest says')
                at = len(out) - n
                out[at:at + k] = data
            offset += k
            n -= k
        return bytes(out)

    def read(self, offset, n):
        if self.spans:
            return self._read_tree(offset, n)
        if not self.block:
            self.f.seek(offset)
            return self.f.read(n)
        out = bytearray()
        while n:
            blk, off = divmod(offset, self.block)
            k = min(n, self.block - off)
            if blk in self.map:
                self.f.seek(0x8000 + self.map[blk] * self.block + off)
                out += self.f.read(k)
            else:
                out += bytes(k)
            offset += k
            n -= k
        return bytes(out)


class Dol:
    def __init__(self, path):
        data = open(path, 'rb').read()
        self.data = data
        offs = struct.unpack('>18I', data[0x00:0x48])
        addrs = struct.unpack('>18I', data[0x48:0x90])
        sizes = struct.unpack('>18I', data[0x90:0xD8])
        self.bss_addr, self.bss_size, self.entry = struct.unpack('>3I', data[0xD8:0xE4])
        self.sections = []  # (addr, size, file_offset, is_text)
        for i in range(18):
            if sizes[i]:
                self.sections.append((addrs[i], sizes[i], offs[i], i < 7))

    def read32(self, addr):
        for a, s, o, _ in self.sections:
            if a <= addr < a + s:
                return struct.unpack_from('>I', self.data, o + addr - a)[0]
        raise KeyError(hex(addr))

    def read_bytes(self, addr, n):
        for a, s, o, _ in self.sections:
            if a <= addr and addr + n <= a + s:
                return self.data[o + addr - a:o + addr - a + n]
        raise KeyError(hex(addr))

    def in_text(self, addr):
        return any(t and a <= addr < a + s for a, s, _, t in self.sections)

    def text_sections(self):
        return [(a, s, o) for a, s, o, t in self.sections if t]


SYM_RE = re.compile(r'^(\S+) = (\.\w+):0x([0-9A-Fa-f]+); // (.*)$')


def load_symbols(path):
    """Returns list of dicts: name, section, addr, type, size."""
    out = []
    for line in open(path):
        m = SYM_RE.match(line.strip())
        if not m:
            continue
        name, sect, addr, rest = m.groups()
        attrs = {}
        for tok in rest.split():
            if ':' in tok:
                k, v = tok.split(':', 1)
                attrs[k] = v
        out.append(dict(name=name, section=sect, addr=int(addr, 16),
                        type=attrs.get('type'),
                        size=int(attrs['size'], 16) if 'size' in attrs else None))
    return out
