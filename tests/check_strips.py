# Independent Python stdlib decode of selected strips of a (Big)TIFF deflate/LZW-free file,
# compared byte-for-byte against `decode_test crop` output for the same rows.
# usage: check_strips.py decode_test.exe file.tif strip [strip...]
import struct, subprocess, sys, zlib, os, itertools

exe, path = sys.argv[1], sys.argv[2]
strips = [int(s) for s in sys.argv[3:]]

def read_ifd(f):
    hdr = f.read(16)
    bo = '<' if hdr[:2] == b'II' else '>'
    magic = struct.unpack(bo + 'H', hdr[2:4])[0]
    big = magic == 43
    ifd = struct.unpack(bo + 'Q', hdr[8:16])[0] if big else struct.unpack(bo + 'I', hdr[4:8])[0]
    f.seek(ifd)
    n = struct.unpack(bo + ('Q' if big else 'H'), f.read(8 if big else 2))[0]
    esz = 20 if big else 12
    ents = f.read(n * esz)
    tsz = {1: 1, 3: 2, 4: 4, 16: 8}
    tfmt = {1: 'B', 3: 'H', 4: 'I', 16: 'Q'}
    tags = {}
    for i in range(n):
        e = ents[i * esz:(i + 1) * esz]
        tag, typ = struct.unpack(bo + 'HH', e[:4])
        cnt = struct.unpack(bo + ('Q' if big else 'I'), e[4:12] if big else e[4:8])[0]
        field = e[12:20] if big else e[8:12]
        if typ not in tsz:
            continue
        total = cnt * tsz[typ]
        if total <= len(field):
            data = field[:total]
        else:
            off = struct.unpack(bo + ('Q' if big else 'I'), field)[0]
            pos = f.tell()
            f.seek(off)
            data = f.read(total)
            f.seek(pos)
        tags[tag] = list(struct.unpack(bo + tfmt[typ] * cnt, data))
    return bo, big, tags

with open(path, 'rb') as f:
    bo, big, tags = read_ifd(f)
    W, H = tags[256][0], tags[257][0]
    spp = tags.get(277, [1])[0]
    rps = tags.get(278, [H])[0]
    comp = tags.get(259, [1])[0]
    pred = tags.get(317, [1])[0]
    offs, cnts = tags[273], tags[279]
    assert spp == 3 and tags[258][0] == 8 and comp in (1, 8, 32946), (spp, tags[258], comp)
    allok = True
    for s in strips:
        rows = min(rps, H - s * rps)
        f.seek(offs[s])
        raw = f.read(cnts[s])
        if comp != 1:
            raw = zlib.decompress(raw)
        raw = bytearray(raw[:rows * W * 3])
        assert len(raw) == rows * W * 3
        if pred == 2:
            rb = W * 3
            for r in range(rows):
                row = raw[r * rb:(r + 1) * rb]
                for c in range(3):
                    raw[r * rb + c:(r + 1) * rb:3] = bytes(itertools.accumulate(row[c::3], lambda a, b: (a + b) & 255))
        tmp = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'strip_%d.ppm' % s)
        out = subprocess.run([exe, 'crop', path, '0', str(s * rps), str(W), str(rows), tmp], capture_output=True, text=True)
        with open(tmp, 'rb') as g:
            ppm = g.read()
        os.remove(tmp)
        hdr = b'P6\n%d %d\n255\n' % (W, rows)
        ok = ppm.startswith(hdr) and ppm[len(hdr):] == bytes(raw)
        allok &= ok
        print('strip %d (rows %d..%d): %s  [python crc32 %08x]' % (s, s * rps, s * rps + rows - 1, 'MATCH' if ok else 'MISMATCH', zlib.crc32(raw)))
    print('ALL MATCH' if allok else 'FAILED')
