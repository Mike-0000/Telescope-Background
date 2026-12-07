"""Draws the app icon (a star with diffraction spikes on a deep-space disc) and writes
src/app.ico with PNG-compressed 16/24/32/48/64/256 px images. Standard library only."""
import math, struct, zlib, random, sys, os

def render(size):
    ss = 4  # supersampling
    n = size * ss
    random.seed(7)
    stars = [(random.random(), random.random(), random.uniform(0.004, 0.012)) for _ in range(14)]
    px = []
    for j in range(size):
        row = []
        for i in range(size):
            acc = [0.0, 0.0, 0.0, 0.0]
            for sj in range(ss):
                for si in range(ss):
                    x = (i * ss + si + 0.5) / n * 2 - 1
                    y = (j * ss + sj + 0.5) / n * 2 - 1
                    r = math.hypot(x, y)
                    if r > 0.96:
                        continue
                    # background: navy to violet radial gradient
                    t = r / 0.96
                    col = [0.05 + 0.10 * (1 - t), 0.04 + 0.05 * (1 - t), 0.14 + 0.22 * (1 - t)]
                    # nebula glow
                    g = math.exp(-((x + 0.25) ** 2 + (y - 0.3) ** 2) / 0.18) * 0.35
                    col = [col[0] + g * 0.9, col[1] + g * 0.35, col[2] + g * 0.6]
                    for sx, sy, sr in stars:
                        d = math.hypot(x - (sx * 1.6 - 0.8), y - (sy * 1.6 - 0.8))
                        b = math.exp(-(d / sr) ** 2 / 2) * 0.9
                        col = [c + b for c in col]
                    # main star with 4 spikes (and 2 faint ones), slightly up-right
                    cx, cy = x - 0.12, y + 0.1
                    core = math.exp(-(cx * cx + cy * cy) / 0.006)
                    halo = math.exp(-(cx * cx + cy * cy) / 0.05) * 0.5
                    spike = math.exp(-abs(cx) / 0.018) * math.exp(-abs(cy) / 0.55) + \
                            math.exp(-abs(cy) / 0.018) * math.exp(-abs(cx) / 0.55)
                    u, v = (cx + cy) / 1.414, (cx - cy) / 1.414
                    spike2 = (math.exp(-abs(u) / 0.012) * math.exp(-abs(v) / 0.25) +
                              math.exp(-abs(v) / 0.012) * math.exp(-abs(u) / 0.25)) * 0.35
                    w = core + halo + spike * 0.9 + spike2
                    col = [col[0] + w * 1.0, col[1] + w * 0.95, col[2] + w * 0.85]
                    # rim
                    rim = math.exp(-((r - 0.93) / 0.02) ** 2) * 0.5
                    col = [col[0] + rim * 0.45, col[1] + rim * 0.55, col[2] + rim * 0.9]
                    acc[0] += min(col[0], 1); acc[1] += min(col[1], 1); acc[2] += min(col[2], 1); acc[3] += 1
            k = ss * ss
            a = acc[3] / k
            if acc[3]:
                row.append((int(acc[0] / acc[3] * 255), int(acc[1] / acc[3] * 255), int(acc[2] / acc[3] * 255), int(a * 255)))
            else:
                row.append((0, 0, 0, 0))
        px.append(row)
    return px

def png(px):
    h = len(px); w = len(px[0])
    raw = b''.join(b'\x00' + bytes(c for p in row for c in p) for row in px)
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) + \
        chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b'')

sizes = [16, 24, 32, 48, 64, 256]
imgs = [png(render(s)) for s in sizes]
out = os.path.join(os.path.dirname(__file__), '..', 'src', 'app.ico')
with open(out, 'wb') as f:
    f.write(struct.pack('<HHH', 0, 1, len(sizes)))
    off = 6 + 16 * len(sizes)
    for s, d in zip(sizes, imgs):
        f.write(struct.pack('<BBBBHHII', s % 256, s % 256, 0, 0, 1, 32, len(d), off)); off += len(d)
    for d in imgs: f.write(d)
open(os.path.join(os.path.dirname(__file__), '..', 'build_icon_preview.png'), 'wb').write(imgs[-1]) if '--preview' in sys.argv else None
print('wrote', os.path.abspath(out))
