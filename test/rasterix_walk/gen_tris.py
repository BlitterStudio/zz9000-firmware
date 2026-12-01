"""Writes the descriptor list for tb.sv: hand-built corners, malformed bounding boxes, random geometric
triangles (slivers, off-screen, grid ties), fuzzed non-geometric descriptors that stress the wrap gates,
and synthetic meshes (random convex polygons fanned into triangles that share edges, with T-junction slivers),
which have the walk shape of a projected level. Every descriptor comes from a seeded generator; no data files.
usage: python gen_tris.py OUT [--quick] [--xres]"""
import math, random, sys
from walk_model import *

def corner_cases():
    P = lambda *a: [(a[i], a[i + 1]) for i in range(0, 6, 2)]
    out = []
    for p in [P(0, 0, 10, 0, 0, 10), P(0, 0, 639, 0, 0, 479), P(-0.5, -0.5, 100, 0, 0, 100),
              P(10.0, 10.0, 600.0, 10.01, 300, 10.02), P(5, 5, 5.4, 5, 5, 5.4), P(100, 20, 500, 21, 300, 20.5),
              P(0, 0, 1, 0, 0, 1), P(638.6, 470, 639.4, 470.5, 639, 479), P(20, 20, 20, 300, 21, 300),
              P(0, 100, 639, 101, 320, 102.4), P(-40, 10, -0.2, 14, -20, 20), P(630, 10, 700, 14, 660, 20)]:
        t = setup_triangle(*p)
        if t: out.append(t)
    return out

def malformed():
    """Bounding boxes the walker must fall back on (or that make no sense): zero width, inverted, x wrap."""
    base = setup_triangle((100, 100), (300, 120), (150, 200))
    out = []
    def with_bb(bbs, bbe):
        t = dict(base); t['bbs'] = bbs; t['bbe'] = bbe; return t
    out.append(with_bb((100, 100), (100, 110)))       # zero width
    out.append(with_bb((0, 100), (0, 104)))           # zero width at 0
    out.append(with_bb((300, 100), (100, 104)))       # inverted
    out.append(with_bb((0, 100), (2047, 103)))        # widest
    out.append(with_bb((2040, 100), (7, 103)))        # x wraps through 2047 -> 0
    out.append(with_bb((100, 100), (101, 104)))       # one column
    return out

def rand_tri(rng):
    s = rng.choice([8, 40, 200, 700])
    cx, cy = rng.uniform(-20, 660), rng.uniform(-20, 500)
    pts = [(cx + rng.uniform(-s, s), cy + rng.uniform(-s, s)) for _ in range(3)]
    if rng.random() < 0.3:
        a, b = pts[0], pts[1]; t = rng.uniform(0.2, 0.8)
        pts[2] = (a[0] + (b[0] - a[0]) * t + rng.uniform(-0.6, 0.6), a[1] + (b[1] - a[1]) * t + rng.uniform(-0.6, 0.6))
    if rng.random() < 0.15: pts = [(round(x), round(y)) for x, y in pts]
    return pts

def fuzz_tris(n, seed):
    rng = random.Random(seed); out = []
    for _ in range(n):
        x0 = rng.choice([0, 0, rng.randrange(0, 600), rng.randrange(0, 2000)])
        w = rng.choice([0, 1, 2, rng.randrange(1, 700), rng.randrange(1, 700)])
        y0 = rng.randrange(0, 400); h = rng.randrange(1, 7); ws = []
        for e in range(3):
            wx = rng.choice([0, 2**19, -2**19, 2**19 - 1, -(2**19) + 1, 2**19 + 1, -(2**19) - 1, 2**18, -2**18,
                             rng.randrange(-2**12, 2**12), rng.randrange(-2**21, 2**21), rng.randrange(-2**31, 2**31)])
            wy = rng.choice([0, rng.randrange(-2**20, 2**20), rng.randrange(-2**31, 2**31)])
            base = rng.choice([0, 2**30, -2**30, 2**30 - 1, -2**30 - 1, 2**31 - 1, -2**31, rng.randrange(-2**31, 2**31)])
            cross = -wx * rng.randrange(-20, max(w, 1) + 20)
            wi = s32(rng.choice([cross, cross + rng.randrange(-3, 4), base, base + cross]))
            ws.append((wi, s32(wx), s32(wy)))
        out.append(dict(bbs=(x0 & XM, y0), bbe=((x0 + w) & XM, y0 + h),
                        wi=[a for a, _, _ in ws], wx=[b for _, b, _ in ws], wy=[c for _, _, c in ws]))
    return out

def mesh(n, seed):
    """Edge-sharing fans of random convex polygons (log-uniform size 4..500 px, partly off screen), each with a
    chance of a T-junction: an edge is split at a vertex that sits up to 0.5 px beside it, which yields slivers."""
    rng = random.Random(seed); out = []
    while len(out) < n:
        r = 2 ** rng.uniform(2, 9); cx, cy = rng.uniform(-30, 670), rng.uniform(-30, 510)
        k = rng.randrange(3, 8)
        angs = sorted(rng.uniform(0, 6.2832) for _ in range(k))
        pts = [(cx + r * rng.uniform(0.6, 1.0) * math.cos(a), cy + r * rng.uniform(0.6, 1.0) * math.sin(a) * rng.choice([1, 1, 0.3]))
               for a in angs]
        if rng.random() < 0.4:
            i = rng.randrange(k); a, b = pts[i], pts[(i + 1) % k]; t = rng.uniform(0.2, 0.8)
            pts.insert(i + 1, (a[0] + (b[0] - a[0]) * t + rng.uniform(-0.5, 0.5), a[1] + (b[1] - a[1]) * t + rng.uniform(-0.5, 0.5)))
        for i in range(1, len(pts) - 1):
            t = setup_triangle(pts[0], pts[i], pts[i + 1])
            if t: out.append(t)
    return out[:n]

def unscissored(rng, n):
    """Raw descriptors a caller could send with the scissor feature off: triangles that straddle or lie right of
    x = 640 (setup_triangle without scissor clipping), incl. x >= 1024 and the 11-bit wrap region."""
    out = []
    while len(out) < n:
        s = rng.choice([8, 40, 200, 700]); cx = rng.uniform(500, 1500); cy = rng.uniform(20, 460)
        pts = [(cx + rng.uniform(-s, s), cy + rng.uniform(-s / 3, s / 3)) for _ in range(3)]
        if rng.random() < 0.3:
            a, b = pts[0], pts[1]; t = rng.uniform(0.2, 0.8)
            pts[2] = (a[0] + (b[0] - a[0]) * t + rng.uniform(-0.6, 0.6), a[1] + (b[1] - a[1]) * t + rng.uniform(-0.6, 0.6))
        t = setup_triangle(*pts, scissor=None)
        if t and (t['bbe'][1] - t['bbs'][1]) < 120: out.append(t)
    return out

def straddle_fuzz(n, seed):
    """fuzz_tris restricted to boxes that cross x = 640."""
    rng = random.Random(seed); out = []
    for t in fuzz_tris(n * 6, seed):
        if (t['bbs'][0] & XM) < 640 < (t['bbe'][0] & XM): out.append(t)
        if len(out) >= n: break
    return out

def main():
    out = sys.argv[1]; quick = '--quick' in sys.argv
    if '--xres' in sys.argv:       # focused set for the out-of-width drop
        rng = random.Random(11)
        ts = corner_cases() + malformed() + unscissored(rng, 80 if quick else 400) + straddle_fuzz(100 if quick else 700, 5) + fuzz_tris(80 if quick else 500, 3)
        ts += mesh(60 if quick else 400, 22)
        open(out, 'w').write('\n'.join(to_line(t) for t in ts) + '\n')
        print('wrote', len(ts), 'descriptors (xres focus set) to', out); return
    rng = random.Random(7)
    ts = corner_cases() + malformed()
    n_random = 40 if quick else 400
    while len(ts) < n_random + 18:
        t = setup_triangle(*rand_tri(rng))
        if t: ts.append(t)
    ts += fuzz_tris(120 if quick else 3000, 3) + fuzz_tris(120 if quick else 3000, 99)
    ts += mesh(80 if quick else 1600, 21)
    open(out, 'w').write('\n'.join(to_line(t) for t in ts) + '\n')
    print('wrote', len(ts), 'descriptors to', out)

if __name__ == '__main__':
    main()
