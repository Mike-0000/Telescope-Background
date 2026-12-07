# Writes synthetic TIFF / BigTIFF files with known content and checks decode_test output.
# usage: synth.py decode_test.exe
import os, random, struct, subprocess, sys, zlib

EXE = sys.argv[1]
DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'synth')
os.makedirs(DIR, exist_ok=True)

# ---------------------------------------------------------------- encoders
def lzw_encode(data):
    out = bytearray(); acc = 0; nacc = 0; nbits = 9
    def put(code):
        nonlocal acc, nacc
        acc = (acc << nbits) | code; nacc += nbits
        while nacc >= 8:
            out.append((acc >> (nacc - 8)) & 0xFF); nacc -= 8
        acc &= (1 << nacc) - 1
    d = {}; nxt = 258
    put(256)
    if not data:
        put(257)
    else:
        w = data[0]
        for b in data[1:]:
            k = (w << 8) | b
            if k in d:
                w = d[k]; continue
            put(w); d[k] = nxt; nxt += 1
            if nxt in (512, 1024, 2048): nbits += 1
            if nxt == 4094:
                put(256); d = {}; nxt = 258; nbits = 9
            w = b
        put(w); nxt += 1
        if nxt in (512, 1024, 2048): nbits += 1
        put(257)
    if nacc: out.append((acc << (8 - nacc)) & 0xFF)
    return bytes(out)

def packbits_encode(data):
    out = bytearray(); i = 0; n = len(data)
    while i < n:
        j = i
        while j + 1 < n and data[j + 1] == data[i] and j - i < 127: j += 1
        if j > i:
            out.append((257 - (j - i + 1)) & 0xFF); out.append(data[i]); i = j + 1
        else:
            j = i
            while j < n and j - i < 128 and not (j + 1 < n and data[j + 1] == data[j]): j += 1
            if j == i: j = i + 1
            out.append(j - i - 1); out += data[i:j]; i = j
    out.append(0x80)  # no-op code must be ignored
    return bytes(out)

def compress(comp, raw):
    if comp == 1: return raw
    if comp == 5: return lzw_encode(raw)
    if comp in (8, 32946): return zlib.compress(raw, 6)
    if comp == 32773: return packbits_encode(raw)
    return raw

# ---------------------------------------------------------------- image model
def sample(x, y, c, bps):
    v = (x * 37 + y * 11 + c * 101 + ((x * y) >> 3) + (x ^ (y * 3)) * c) & 0xFFFF
    if bps == 8:
        return ((x * 3 + y * 5 + c * 70) + (((x * y) >> 2) & 15)) & 0xFF
    return (v * 2654435761 >> 7) & 0xFFFF if (x + y) % 5 == 0 else (v * 9 + x * 300) & 0xFFFF

def expected_rgb(W, H, spp, bps, photo):
    out = bytearray()
    for y in range(H):
        for x in range(W):
            s = [sample(x, y, c, bps) for c in range(spp)]
            if bps == 16:
                if photo == 0: s = [65535 - v for v in s]
                s = [(v * 255 + 32767) // 65535 for v in s]
            elif photo == 0:
                s = [255 - v for v in s]
            out += bytes(s[:3]) if photo == 2 else bytes([s[0]] * 3)
    return bytes(out)

def raw_rows(W, y0, rows, spp, bps, bo, pred, xoff=0, rowW=None):
    """Raw (file-order) sample bytes for a block of rows; columns beyond the image are zero-padded."""
    rowW = rowW or W
    out = bytearray()
    for y in range(y0, y0 + rows):
        vals = []
        for x in range(xoff, xoff + rowW):
            for c in range(spp):
                vals.append(sample(x, y, c, bps) if x < W else 0)
        if pred == 2:
            mod = 256 if bps == 8 else 65536
            d = vals[:]
            for i in range(len(vals) - 1, spp - 1, -1):
                d[i] = (vals[i] - vals[i - spp]) % mod
            vals = d
        if bps == 8:
            out += bytes(vals)
        else:
            out += struct.pack(bo + 'H' * len(vals), *vals)
    return bytes(out)

# ---------------------------------------------------------------- writer
TYPES = {'B': (1, 1), 'H': (3, 2), 'I': (4, 4), 'Q': (16, 8)}

def write_tiff(path, W, H, spp=3, bps=8, photo=2, comp=1, pred=1, big=False, bo='<', rps=None,
               tile=None, cnt_type=None, off_type=None, omit=(), extra=None, sampleformat=None,
               planar=None, corrupt=None):
    chunks = []
    if tile:
        tw, th = tile
        for ty in range(0, H, th):
            for tx in range(0, W, tw):
                rows = []
                raw = bytearray()
                for y in range(ty, ty + th):
                    if y < H:
                        raw += raw_rows(W, y, 1, spp, bps, bo, pred, tx, tw)
                    else:
                        raw += bytes(tw * spp * bps // 8)
                chunks.append(compress(comp, bytes(raw)))
    else:
        r = rps if rps else H
        for y in range(0, H, r):
            n = min(r, H - y)
            chunks.append(compress(comp, raw_rows(W, y, n, spp, bps, bo, pred)))
    hdr_len = 16 if big else 8
    data = bytearray()
    offs = []
    for c in chunks:
        offs.append(hdr_len + len(data)); data += c
        if len(data) % 2: data += b'\0'
    cnts = [len(c) for c in chunks]
    ot = off_type or ('Q' if big else 'I')
    ct = cnt_type or ('Q' if big else 'I')
    tags = [(256, 'I', [W]), (257, 'I', [H]), (258, 'H', [bps] * spp), (259, 'H', [comp]),
            (262, 'H', [photo]), (277, 'H', [spp])]
    if tile:
        tags += [(322, 'H', [tile[0]]), (323, 'H', [tile[1]]), (324, ot, offs), (325, ct, cnts)]
    else:
        tags += [(273, ot, offs), (279, ct, cnts)]
        if rps: tags.append((278, 'I', [rps]))
    if pred != 1: tags.append((317, 'H', [pred]))
    if planar: tags.append((284, 'H', [planar]))
    if spp > 3 or (photo != 2 and spp > 1): tags.append((338, 'H', [2] * (spp - (3 if photo == 2 else 1))))
    if sampleformat: tags.append((339, 'H', [sampleformat] * spp))
    if extra: tags += extra
    tags = [t for t in tags if t[0] not in omit]
    tags.sort()
    ifd_off = hdr_len + len(data)
    if ifd_off % 2: data += b'\0'; ifd_off += 1
    esz = 20 if big else 12
    ifd_size = (8 if big else 2) + len(tags) * esz + (8 if big else 4)
    ext = bytearray(); ext_base = ifd_off + ifd_size
    ifd = bytearray(struct.pack(bo + ('Q' if big else 'H'), len(tags)))
    inline = 8 if big else 4
    for tag, t, vals in tags:
        code, size = TYPES[t]
        payload = struct.pack(bo + t * len(vals), *vals)
        if len(payload) <= inline:
            field = payload + bytes(inline - len(payload))
        else:
            field = struct.pack(bo + ('Q' if big else 'I'), ext_base + len(ext))
            ext += payload
            if len(ext) % 2: ext += b'\0'
        ifd += struct.pack(bo + 'HH', tag, code) + struct.pack(bo + ('Q' if big else 'I'), len(vals)) + field
    ifd += bytes(8 if big else 4)
    if big:
        head = (b'II' if bo == '<' else b'MM') + struct.pack(bo + 'HHHQ', 43, 8, 0, ifd_off)
    else:
        head = (b'II' if bo == '<' else b'MM') + struct.pack(bo + 'HI', 42, ifd_off)
    blob = bytearray(head + data + ifd + ext)
    if corrupt: blob = corrupt(blob, offs, cnts)
    with open(path, 'wb') as f: f.write(blob)

def run(*args):
    p = subprocess.run([EXE] + list(args), capture_output=True, text=True)
    return p.returncode, p.stdout

failures = 0
def check(name, ok, info=''):
    global failures
    print('%-58s %s %s' % (name, 'ok' if ok else 'FAIL', info))
    if not ok: failures += 1

def good(name, W=37, H=23, **kw):
    path = os.path.join(DIR, name + '.tif')
    write_tiff(path, W, H, **kw)
    exp = expected_rgb(W, H, kw.get('spp', 3), kw.get('bps', 8), kw.get('photo', 2))
    out = os.path.join(DIR, name + '.ppm')
    rc, so = run('crop', path, '0', '0', str(W), str(H), out)
    if rc != 0:
        check(name, False, so.strip()); return
    d = open(out, 'rb').read(); hdr = b'P6\n%d %d\n255\n' % (W, H)
    ok = d == hdr + exp
    # thread-count independence
    h1 = run('hash', path, '1')[1].split('hash ')[-1].strip()
    h7 = run('hash', path, '7')[1].split('hash ')[-1].strip()
    desc = run('info', path)[1].strip().splitlines()[-1]
    check(name, ok and h1 == h7 and len(h1) == 16, '[' + desc + ']')
    if not ok:
        diff = next(i for i in range(min(len(d) - len(hdr), len(exp))) if d[len(hdr) + i] != exp[i]) if len(d) - len(hdr) == len(exp) else -1
        print('   first diff at byte', diff, 'pixel', diff // 3 % W if diff >= 0 else '', diff // 3 // W if diff >= 0 else '')
    os.remove(out)

def bad(name, expect, W=37, H=23, **kw):
    path = os.path.join(DIR, name + '.tif')
    write_tiff(path, W, H, **kw)
    rc, so = run('hash', path, '4')
    ok = rc == 1 and expect.lower() in so.lower()
    check(name + ' (must fail)', ok, so.strip().splitlines()[-1] if so.strip() else 'rc=%d' % rc)

# ---------------------------------------------------------------- cases
good('le_none_rgb8_rps7', rps=7)
good('be_none_rgb8_rps7', bo='>', rps=7)
good('le_none_rgb8_norps', omit=(278,))
good('le_none_rgb8_rps_gt_h', rps=1000)
good('le_none_rgb8_rps1', rps=1)
good('le_none_rgb8_pred2', rps=5, pred=2)
good('le_none_rgb8_nocounts', rps=4, omit=(279,))
good('le_deflate_pred2_rgb8', comp=8, pred=2, rps=3)
good('be_deflate_pred2_rgb8', comp=8, pred=2, rps=3, bo='>')
good('le_deflate32946_rgb8', comp=32946, rps=6)
good('le_lzw_rgb8', comp=5, rps=4)
good('le_lzw_pred2_rgb8_big', W=300, H=200, comp=5, pred=2, rps=2)
good('be_lzw_pred2_rgb16', comp=5, pred=2, bps=16, bo='>', rps=5)
good('le_lzw_pred2_rgb16', comp=5, pred=2, bps=16, rps=5)
good('le_packbits_gray8', comp=32773, spp=1, photo=1, rps=8)
good('be_packbits_rgb8', comp=32773, bo='>', rps=8)
good('le_deflate_pred2_gray16_wiz', comp=8, pred=2, spp=1, bps=16, photo=0, rps=9)
good('be_none_gray8_wiz', spp=1, photo=0, bo='>', rps=10)
good('le_lzw_pred2_rgba8', comp=5, pred=2, spp=4, rps=6)
good('le_deflate_graya8', comp=8, spp=2, photo=1, rps=6)
good('le_none_rgba16', spp=4, bps=16, rps=6)
good('be_none_rgb16_shortcounts', bps=16, bo='>', rps=6, cnt_type='H')
good('big_le_deflate_pred2_rgb8', big=True, comp=8, pred=2, rps=5, cnt_type='I')
good('big_be_deflate_pred2_rgb8', big=True, bo='>', comp=8, pred=2, rps=5)
good('big_le_none_rgb8_long8', big=True, rps=4)
good('big_be_lzw_rgb16', big=True, bo='>', comp=5, bps=16, rps=4)
good('big_le_none_rgb8_1strip', big=True)
good('le_tiled_deflate_pred2_rgb8', comp=8, pred=2, tile=(16, 16))
good('be_tiled_none_rgb8', bo='>', tile=(16, 16))
good('big_le_tiled_lzw_rgb16', big=True, comp=5, bps=16, tile=(16, 32))
good('big_be_tiled_deflate_gray8', big=True, bo='>', comp=8, spp=1, photo=1, tile=(32, 16))
good('le_tiled_packbits_rgba8_wide', W=100, H=70, comp=32773, spp=4, tile=(48, 32))
good('le_tiled_exact', W=32, H=32, comp=8, pred=2, tile=(16, 16))
good('le_rgb8_sampleformat1', comp=8, rps=6, sampleformat=1)

bad('jpeg_compression', 'compression', comp=7, rps=6)
bad('planar2', 'planar', rps=6, planar=2)
bad('predictor3', 'predictor', comp=8, rps=6, pred=3)
bad('sampleformat_float', 'sampleformat', rps=6, sampleformat=3)
bad('palette', 'photometric', spp=1, photo=3, rps=6)
def set_tag(blob, tag, newval, bo='<'):
    # find classic IFD entry and patch its inline SHORT value
    ifd = struct.unpack(bo + 'I', blob[4:8])[0]
    n = struct.unpack(bo + 'H', blob[ifd:ifd + 2])[0]
    for i in range(n):
        e = ifd + 2 + i * 12
        if struct.unpack(bo + 'H', blob[e:e + 2])[0] == tag:
            blob[e + 8:e + 12] = struct.pack(bo + 'I', newval)
    return blob
bad('width_zero', 'zero', rps=6, corrupt=lambda b, o, c: set_tag(b, 256, 0))
def trunc_strip(b, o, c):
    # point last strip's data partly past EOF by truncating the file just after the IFD+tags,
    # then moving the strip offset table entries: simpler: set strip 1 offset to huge value
    ifd = struct.unpack('<I', b[4:8])[0]
    n = struct.unpack('<H', b[ifd:ifd + 2])[0]
    for i in range(n):
        e = ifd + 2 + i * 12
        if struct.unpack('<H', b[e:e + 2])[0] == 273:
            p = struct.unpack('<I', b[e + 8:e + 12])[0]
            b[p + 4:p + 8] = struct.pack('<I', 0xFFFFFF00)
    return b
bad('strip_offset_huge', 'outside', comp=8, rps=6, corrupt=trunc_strip)
def garble_strip(b, o, c):
    for k in range(4, c[1] - 4): b[o[1] + k] ^= 0x5A
    return b
bad('deflate_garbage', 'strip 1', comp=8, rps=6, corrupt=garble_strip)
bad('lzw_garbage', 'strip 1', comp=5, rps=6, corrupt=garble_strip)
def short_strip(b, o, c):
    ifd = struct.unpack('<I', b[4:8])[0]
    n = struct.unpack('<H', b[ifd:ifd + 2])[0]
    for i in range(n):
        e = ifd + 2 + i * 12
        if struct.unpack('<H', b[e:e + 2])[0] == 279:
            p = struct.unpack('<I', b[e + 8:e + 12])[0]
            b[p:p + 4] = struct.pack('<I', 5)
    return b
bad('uncompressed_strip_short', 'too short', rps=6, corrupt=short_strip)
bad('deflate_strip_truncated', 'strip 0', comp=8, rps=6, corrupt=short_strip)
# the placeholder cases above that could not express their corruption simply are checked
# again here with direct file edits
path = os.path.join(DIR, 'bps4.tif')
write_tiff(path, 37, 23, rps=6, extra=None)
b = bytearray(open(path, 'rb').read())
ifd = struct.unpack('<I', b[4:8])[0]; n = struct.unpack('<H', b[ifd:ifd + 2])[0]
for i in range(n):
    e = ifd + 2 + i * 12
    if struct.unpack('<H', b[e:e + 2])[0] == 258:
        p = struct.unpack('<I', b[e + 8:e + 12])[0]
        b[p:p + 6] = struct.pack('<HHH', 4, 4, 4)
open(path, 'wb').write(b)
rc, so = run('hash', path)
check('bps4 (direct edit, must fail)', rc == 1 and 'bitspersample' in so.lower(), so.strip())

path = os.path.join(DIR, 'truncated.tif')
write_tiff(path, 37, 23, comp=8, rps=6)
b = open(path, 'rb').read()
open(path, 'wb').write(b[:len(b) // 2])
rc, so = run('hash', path)
check('truncated file (must fail)', rc == 1, so.strip())

# ---------------------------------------------------------------- fuzz
random.seed(1)
bases = []
for name, kw in [('fz_lzw', dict(comp=5, pred=2, rps=4)), ('fz_deflate_big', dict(big=True, comp=8, pred=2, rps=4)),
                 ('fz_tiled', dict(comp=8, tile=(16, 16))), ('fz_packbits', dict(comp=32773, rps=3, bps=16)),
                 ('fz_none', dict(rps=5))]:
    p = os.path.join(DIR, name + '.tif'); write_tiff(p, 37, 23, **kw); bases.append(open(p, 'rb').read())
crashes = 0; codes = {}
N = int(os.environ.get('FUZZ_N', '300'))
fp = os.path.join(DIR, 'fuzz.tif')
for i in range(N):
    b = bytearray(random.choice(bases))
    for _ in range(random.randint(1, 8)):
        pos = random.randrange(len(b))
        if random.random() < 0.5 and pos > len(b) - 300:  # bias toward IFD area
            b[pos] = random.randrange(256)
        else:
            b[random.randrange(len(b))] ^= 1 << random.randrange(8)
    if random.random() < 0.15: b = b[:random.randrange(8, len(b))]
    open(fp, 'wb').write(b)
    p = subprocess.run([EXE, 'hash', fp, '3'], capture_output=True, text=True)
    codes[p.returncode] = codes.get(p.returncode, 0) + 1
    if p.returncode not in (0, 1):
        crashes += 1
        open(os.path.join(DIR, 'crash_%d.tif' % i), 'wb').write(b)
check('fuzz %d mutated TIFFs: no crashes' % N, crashes == 0, str(codes))

print('FAILURES: %d' % failures if failures else 'ALL SYNTHETIC TESTS PASSED')
