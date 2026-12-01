"""Pure-Python model used by the walk tests.
* setup_triangle: bit-exact port of the geometry words of ZZ9000OS/src/rix_setup.c rix_setup_triangle().
* ref_cycles: per-clock port of Rasterizer.v RASTERIZER_TEST (tready=1, LINE_MODE=0, 11-bit x/y, 32-bit W
  with wrap).  shortcut=True models ENABLE_OUTSIDE_WALK_SHORTCUT=1 (rightClear/leftClear).
"""
import math, struct
M32 = 0xFFFFFFFF
XM = 0x7FF
CMD_INIT, CMD_XINC, CMD_XDEC, CMD_YINC, CMD_PUSH, CMD_POP = 1, 2, 4, 8, 16, 32
WX_SMALL = 1 << 19      # 2^(30 - X_BIT_WIDTH) for X_BIT_WIDTH = 11

def s32(v):
    v &= M32
    return v - (1 << 32) if v & 0x80000000 else v

def f32(v):
    return struct.unpack('<f', struct.pack('<f', v))[0]    # round to the nearest float32

def fixed(v):
    # float32 arithmetic: a product of two float32 fits a double exactly and a sum of float32 values is rounded
    # once from the double, which for these magnitudes is the float32 result
    r = f32(f32(f32(v) * 32.0) + 0.5)
    return math.trunc(r)                          # C cast truncates toward zero

def edge_i(a, b, c):
    return s32(((c[0] - a[0]) & M32) * ((b[1] - a[1]) & M32) - ((c[1] - a[1]) & M32) * ((b[0] - a[0]) & M32))

def setup_triangle(v0, v1, v2, scissor=(0, 0, 640, 480)):
    p = [(fixed(v[0]), fixed(v[1])) for v in (v0, v1, v2)]
    area = edge_i(p[0], p[1], p[2]); sign = -1 if area <= 0 else 1
    if s32(area * sign) <= 0: return None
    sx = min(q[0] for q in p) + 16; sy = min(q[1] for q in p) + 16
    ex = max(q[0] for q in p) + 48; ey = max(q[1] for q in p) + 48
    if scissor is not None:
        a, b, c, d = [q << 5 for q in scissor]
        sx, sy, ex, ey = max(sx, a), max(sy, b), min(ex, c), min(ey, d)
        if sx >= ex or sy >= ey: return None
    bbs = ((sx >> 5) & 0xFFFF, (sy >> 5) & 0xFFFF); bbe = ((ex >> 5) & 0xFFFF, (ey >> 5) & 0xFFFF)
    o = (bbs[0] << 5, bbs[1] << 5)
    wi = [s32(edge_i(p[1], p[2], o) * sign), s32(edge_i(p[2], p[0], o) * sign), s32(edge_i(p[0], p[1], o) * sign)]
    wx = [s32((p[2][1] - p[1][1]) * 32 * sign), s32((p[0][1] - p[2][1]) * 32 * sign), s32((p[1][1] - p[0][1]) * 32 * sign)]
    wy = [s32((p[1][0] - p[2][0]) * 32 * sign), s32((p[2][0] - p[0][0]) * 32 * sign), s32((p[0][0] - p[1][0]) * 32 * sign)]
    return dict(bbs=bbs, bbe=bbe, wi=wi, wx=wx, wy=wy)

def to_line(t):
    w = [(t['bbs'][1] << 16) | t['bbs'][0], (t['bbe'][1] << 16) | t['bbe'][0]] + \
        [x & M32 for x in t['wi'] + t['wx'] + t['wy']]
    return ' '.join('%08x' % x for x in w)

def from_line(line):
    w = [int(x, 16) for x in line.split()]
    return dict(bbs=(w[0] & 0xFFFF, w[0] >> 16), bbe=(w[1] & 0xFFFF, w[1] >> 16),
                wi=[s32(x) for x in w[2:5]], wx=[s32(x) for x in w[5:8]], wy=[s32(x) for x in w[8:11]])

def inclusive(t):
    return [(t['wx'][i] > 0) or (t['wx'][i] == 0 and t['wy'][i] > 0) for i in range(3)]

def ref_cycles(t, yres=480, shortcut=False, states=None, xdrop=False, xres=640):
    """Per-clock (valid,last,pixel,spx,spy,cmd,keep), from the clock that accepts startRendering to tlast."""
    bbsx, bbsy = t['bbs'][0] & XM, t['bbs'][1] & XM
    bbex, bbey = t['bbe'][0] & XM, t['bbe'][1] & XM
    wx, wy = t['wx'], t['wy']; incl = inclusive(t)
    ok_static = shortcut and all(-WX_SMALL <= v < WX_SMALL for v in wx) and bbex > bbsx
    W = [w & M32 for w in t['wi']]; stack = [0, 0, 0]; xstack = 0
    r = dict(valid=0, last=0, pixel=0, spx=0, spy=0, cmd=CMD_INIT, keep=1)
    snap = lambda: (r['valid'], r['last'], r['pixel'], r['spx'], r['spy'], r['cmd'], r['keep'])
    out = [snap()]
    x = bbsx; y = ys = bbsy; yse = bbey
    r['valid'] = 1; out.append(snap())
    state = 'INIT'
    while True:
        if ys < yse and y < yres:
            I = all(((not (W[i] >> 31 & 1)) and (W[i] != 0 or incl[i])) for i in range(3)) and bbsx <= x < bbex
            rc = lc = False
            if ok_static and all(((W[i] >> 31) & 1) == ((W[i] >> 30) & 1) for i in range(3)):
                for i in range(3):
                    if bool((W[i] >> 31) & 1) or (W[i] == 0 and not incl[i]):
                        rc |= wx[i] <= 0; lc |= wx[i] >= 0
            def sr_action():
                if lc: return CMD_YINC, 'WO'
                if x == bbsx: return CMD_PUSH, 'YI'
                return CMD_XDEC, 'SR'
            cmd = 0; ns = state; pix = None
            if states is not None: states.append(state)
            if state == 'INIT': cmd = CMD_PUSH; ns = 'SL'
            elif state == 'SL':
                if I: cmd = CMD_PUSH | CMD_XINC; pix = 1; ns = 'WK'
                elif x == bbex: cmd = CMD_XDEC; ns = 'SR'
                elif rc: cmd, ns = sr_action()
                else: cmd = CMD_XINC
            elif state == 'SR':
                if I: cmd = CMD_XDEC; ns = 'WO'
                elif lc: cmd = CMD_YINC; ns = 'WO'
                elif x == bbsx: cmd = CMD_PUSH; ns = 'YI'
                else: cmd = CMD_XDEC
            elif state == 'WO':
                if I: cmd = CMD_XDEC
                elif rc: cmd, ns = sr_action()
                else: cmd = CMD_XINC; ns = 'SL'
            elif state == 'YI': cmd = CMD_YINC; ns = 'WO'
            elif state == 'WK':
                cmd = CMD_XINC if I else CMD_POP
                if not I: ns = 'YI'
                pix = 1 if I else 0
            if pix and xdrop and x >= xres: pix = 0      # pixel beat beyond the framebuffer width is not a pixel
            if pix is not None: r['pixel'] = pix
            r['spx'] = x; r['spy'] = ys; r['cmd'] = cmd if cmd else 0
            if cmd: r['valid'] = 1
            oldx, oldW = x, list(W)
            if cmd & CMD_XINC: x = (x + 1) & XM; W = [(W[i] + wx[i]) & M32 for i in range(3)]
            if cmd & CMD_XDEC: x = (x - 1) & XM; W = [(W[i] - wx[i]) & M32 for i in range(3)]
            if cmd & CMD_YINC: y = (y + 1) & XM; ys = (ys + 1) & XM; W = [(W[i] + wy[i]) & M32 for i in range(3)]
            if cmd & CMD_PUSH: xstack = oldx; stack = oldW
            if cmd & CMD_POP: x = xstack; W = list(stack)
            state = ns
            out.append(snap())
        else:
            r.update(pixel=1, keep=0, last=1, valid=1, cmd=0)
            out.append(snap()); return out
