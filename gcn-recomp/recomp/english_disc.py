"""The English data for Gekitou Ninja Taisen! 4, from your own disc and the SCON4 team's published patch.
    python english_disc.py <G4NJDA disc, a plain .iso> <patches.zip or vanilla.xdelta> <english.dat>
The patched disc is mostly the original one with its files moved, so english.dat only keeps what is new and a list of where every
part of the patched disc is: in the original, or in english.dat itself. The game reads both as one disc (di.cpp: di_open_joined).
The file begins with the patched disc's own header (0x440 bytes), so that whatever looks for that disc finds it. Then "GCNJOIN1", number of
entries, 4 zero bytes, size of the joined disc (8 bytes), the original's ID (8 bytes); entries of start, end, offset (8 bytes each; offset's top
bit set: in this file); then the data. Little-endian."""
import mmap, os, struct, sys, tempfile, zipfile, zlib

MAGIC = b'GCNJOIN1'


def code_table():
    """RFC 3284's default instruction table: for each code two (kind, size, mode); 0 nothing, 1 add, 2 run, 3 copy."""
    t = [((2, 0, 0), (0, 0, 0))] + [((1, s, 0), (0, 0, 0)) for s in range(18)]
    for m in range(9): t += [((3, 0 if s == 3 else s, m), (0, 0, 0)) for s in range(3, 19)]
    for m in range(6): t += [((1, a, 0), (3, c, m)) for a in range(1, 5) for c in range(4, 7)]
    for m in range(6, 9): t += [((1, a, 0), (3, 4, m)) for a in range(1, 5)]
    return t + [((3, 4, m), (1, 1, 0)) for m in range(9)]


def decode(source, delta, out):
    """Applies an xdelta3 patch (no second compression) window by window; every window's checksum must fit."""
    table = code_table(); assert len(table) == 256
    d = delta; p = 0

    def num():
        nonlocal p
        v = 0
        while True:
            c = d[p]; p += 1; v = v << 7 | c & 127
            if c < 128: return v

    if d[:4] != b'\xd6\xc3\xc4\x00': sys.exit('This is not an xdelta patch.')
    ind = d[4]; p = 5
    if ind & 3: sys.exit('This patch is compressed in a way this tool does not know.')
    if ind & 4: n = num(); p += n
    done = 0; bad = 0; src_len = len(source)
    while p < len(d):
        win = d[p]; p += 1; seg = b''
        if win & 1:
            size = num(); pos = num(); seg = source[pos:pos + size]; seg += bytes(size - len(seg))
        elif win & 2: sys.exit('This patch copies from its own result, which this tool does not know.')
        length = num(); end = p + length; target = num()
        if d[p]: sys.exit('This patch is compressed in a way this tool does not know.')
        p += 1; nd, ni, na = num(), num(), num(); check = None
        if win & 4: check = struct.unpack('>I', d[p:p + 4])[0]; p += 4
        data = p; inst = d[p + nd:p + nd + ni]; addr = d[p + nd + ni:p + nd + ni + na]; p = end
        o = bytearray(); base = len(seg); near = [0] * 4; nn = 0; same = [0] * 768; i = a = 0
        while i < ni:
            pair = table[inst[i]]; i += 1
            for kind, size, mode in pair:
                if not kind: continue
                if not size:
                    while True:
                        c = inst[i]; i += 1; size = size << 7 | c & 127
                        if c < 128: break
                if kind == 1: o += d[data:data + size]; data += size
                elif kind == 2: o += d[data:data + 1] * size; data += 1
                else:
                    if mode >= 6: at = same[(mode - 6) * 256 + addr[a]]; a += 1
                    else:
                        v = 0
                        while True:
                            c = addr[a]; a += 1; v = v << 7 | c & 127
                            if c < 128: break
                        at = v if mode == 0 else base + len(o) - v if mode == 1 else near[mode - 2] + v
                    near[nn] = at; nn = (nn + 1) & 3; same[at % 768] = at
                    if at + size <= base: o += seg[at:at + size]
                    else:
                        while size:   # the end of the source, or what has just been written, perhaps overlapping itself
                            if at < base: k = min(size, base - at); o += seg[at:at + k]
                            else: k = min(size, base + len(o) - at); o += o[at - base:at - base + k]
                            at += k; size -= k
        if len(o) != target: sys.exit('The patch does not fit: a part came out with the wrong length.')
        if check is not None and zlib.adler32(o) != check: bad += 1
        out.write(o); done += target
    return done, bad


def files(d):
    """Every file of a GameCube disc: name -> (offset, size)."""
    dol, fst, size = struct.unpack('>3I', d[0x420:0x42C]); t = d[fst:fst + size]; n = struct.unpack('>I', t[8:12])[0]; names = t[n * 12:]; out = {}; stack = [('', n)]
    for i in range(1, n):
        while i >= stack[-1][1]: stack.pop()
        a, o, l = struct.unpack('>3I', t[i * 12:i * 12 + 12]); q = a & 0xFFFFFF; path = stack[-1][0] + names[q:names.index(b'\0', q)].decode('latin1')
        if a >> 24: stack.append((path + '/', l))
        else: out[path] = (o, l)
    return out, dol, fst, size


def join(old, new, out):
    fo, *_ = files(old); fn, dol, fst, size = files(new); h = struct.unpack('>54I', new[dol:dol + 216]); prog = dol + max(h[i] + h[i + 36] for i in range(18))
    parts = sorted([(0, 0x440 + 0x2000, None), (0x2440, 0x2440 + 32 + sum(struct.unpack('>2I', new[0x2454:0x245C])), None), (dol, prog, None), (fst, fst + size, None)])   # header, loader, program, table of files
    for a, b in zip(parts, parts[1:]):
        if b[0] < a[1]: sys.exit('This disc is laid out in a way this tool does not know.')
    for k, (o, l) in sorted(fn.items(), key=lambda e: e[1]):
        if not l: continue
        if o < parts[-1][1]: sys.exit('Two files share a place on the patched disc.')
        same = k in fo and fo[k][1] == l and old[fo[k][0]:fo[k][0] + l] == new[o:o + l]
        parts.append((o, o + l, fo[k][0] if same else None))
    merged = []
    for s, e, at in parts:
        if merged and merged[-1][1] == s and at is not None and merged[-1][2] is not None and merged[-1][2] + merged[-1][1] - merged[-1][0] == at: merged[-1][1] = e
        else: merged.append([s, e, at])
    pos = 0x460 + 24 * len(merged); pos = pos + 2047 & ~2047; head = new[:0x440] + MAGIC + struct.pack('<IIQ', len(merged), 0, len(new)) + old[:6] + bytes(2); body = []
    for s, e, at in merged:
        if at is None: body.append((pos, s, e)); at = pos | 1 << 63; pos = pos + (e - s) + 2047 & ~2047
        head += struct.pack('<3Q', s, e, at)
    with open(str(out) + '.new', 'wb') as f:
        f.write(head)
        for at, s, e in body: f.seek(at); f.write(new[s:e])
        f.truncate(pos)
    os.replace(str(out) + '.new', out); return len(merged), pos


def main():
    if len(sys.argv) != 4: sys.exit(__doc__)
    iso, patch, out = sys.argv[1:]
    with open(iso, 'rb') as f, tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(out))) as tmp:
        old = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        if old[:6] != b'G4NJDA': sys.exit('This is not the Gekitou Ninja Taisen! 4 disc (G4NJDA) as a plain .iso.')
        delta = zipfile.ZipFile(patch).read('vanilla.xdelta') if zipfile.is_zipfile(patch) else open(patch, 'rb').read()
        with open(os.path.join(tmp, 'patched.iso'), 'w+b') as g:
            size, bad = decode(old, delta, g); g.flush()
            if bad: print(f'{bad} parts differ from the disc the patch was made from; only their unused space should.')
            new = mmap.mmap(g.fileno(), 0, access=mmap.ACCESS_READ)
            if new[:6] != b'SG4JDA': sys.exit('The patch did not give the disc it should.')
            n, total = join(old, new, out); print(f'{out}: {total >> 20} MB, {n} pieces'); new.close()
        old.close()


main()
