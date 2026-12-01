"""Result comparison for run.sh.
  compare.py diff A OUT B OUT        accepted interpolator beats (all outputs, incl. tlast flush beat) identical?
  compare.py xdrop A OUT B OUT TRIS  B == A with the pixel beats at x >= xResolution of out-of-width descriptors removed
  compare.py raw RAW TRIS shortcut|base [--sample N]
                                     per-clock Rasterizer outputs of the RTL vs the Python port of Rasterizer.v
  compare.py perf CLK_A CLK_B        clocks start->drained, summed over the triangles both runs share
  compare.py stats TRIS [--sample N] where the shortcut first diverges from the original walk (entry vs late)
"""
import os, sys
from walk_model import *

def parse_out(path):
    d = {}; cur = None
    for ln in open(path):
        if ln.startswith('T '):
            cur = d.setdefault(int(ln.split()[1]), [])
        elif cur is not None:
            cur.append(ln.rstrip())
    return d

XRES = 640
RELAXED = [0]

def canon(line, strict=False):
    """A beat with tkeep == 0 is the pipeline flush beat (Rasterizer.v tail): it writes nothing, and its
    position / index / attribute values are whatever the walker's last position was, which the shortcut is
    allowed to change.  Only (tlast, tkeep) are architectural there.  Every tkeep == 1 beat is compared in
    all 20 fields (tlast tkeep tspx tspy tindex n depth_w depth_z tex0 t/s mip0 t/s tex1 t/s mip1 t/s a b g r)."""
    f = line.split()
    if f[1] == '0': return ' '.join(f[:2])
    if not strict and int(f[2]) >= XRES:
        # Baseline quirk: m_rr_tindex is only updated while x < xResolution, so a pixel beyond the framebuffer
        # width (descriptor bbEnd.x > xResolution, i.e. no scissor) carries the previous in-range index.  Which
        # index that is depends on the walk and on the previous triangle.  Such pixels are never legitimate
        # output (MiniGL scissors every bounding box to the framebuffer).  --strict compares them too.
        RELAXED[0] += 1
        f[4] = '*'
        return ' '.join(f)
    return line

def cmd_diff(a, b, strict=False):
    A, B = parse_out(a), parse_out(b)
    RELAXED[0] = 0
    A = {k: [canon(l, strict) for l in v] for k, v in A.items()}
    B = {k: [canon(l, strict) for l in v] for k, v in B.items()}
    relaxed = RELAXED[0] // 2
    bad = 0; beats = 0
    for k in sorted(set(A) | set(B)):
        la, lb = A.get(k), B.get(k)
        if la != lb:
            bad += 1
            if bad <= 5:
                n = next((i for i, (x, y) in enumerate(zip(la or [], lb or [])) if x != y), None)
                print('DIFF triangle', k, 'beats', len(la or []), len(lb or []), 'first differing beat', n)
        beats += len(la or [])
    print('diff %s vs %s: %d triangles, %d accepted beats, %d triangles differ, %s%s' % (
        os.path.basename(a), os.path.basename(b), len(A), beats, bad, 'IDENTICAL' if bad == 0 and set(A) == set(B) else 'MISMATCH',
        '' if strict else ' (tindex ignored on %d beats with x >= %d; flush beat = tlast/tkeep only)' % (relaxed, XRES)))
    return bad == 0 and set(A) == set(B)

def cmd_xdrop(a, b, trisp):
    """Candidate (b) must equal the original (a) with its pixel beats at x >= xResolution removed.
      legal descriptors (bbEnd.x <= xResolution): beat lists identical in all 20 fields, no exceptions;
      out-of-width descriptors: identical in tlast/tkeep/spx/spy/index and every attribute after dropping the
      original's x >= xResolution pixel beats (the beat counter field n is ignored), and the candidate accepts
      NO keep=1 beat with spx >= xResolution, i.e. none can reach a texture, depth/colour read or write."""
    A, B = parse_out(a), parse_out(b); ts = tris_of(trisp)
    bad = leaked = 0; legal = wide = dropped = pix_legal = pix_wide = 0; stale_idx_orig = 0
    for k in sorted(set(A) | set(B)):
        t = ts[k]; la = A.get(k, []); lb = B.get(k, [])
        is_legal = (t['bbe'][0] & XM) <= XRES
        if is_legal:
            legal += 1; pix_legal += len(la)
            ok = [canon(l, True) for l in la] == [canon(l, True) for l in lb]
        else:
            wide += 1
            keep = lambda l: not (l.split()[1] == '1' and int(l.split()[2]) >= XRES)
            fa = [l for l in la if keep(l)]; dropped += len(la) - len(fa); pix_wide += len(fa)
            strip = lambda l: l.split()[:5] + l.split()[6:] if l.split()[1] == '1' else l.split()[:2]
            ok = [strip(l) for l in fa] == [strip(l) for l in lb]
            # beats the original emitted beyond the width carry the previous in-range index
            stale_idx_orig += sum(1 for l in la if not keep(l))
        l_leak = sum(1 for l in lb if l.split()[1] == '1' and int(l.split()[2]) >= XRES)
        leaked += l_leak
        if not ok or l_leak:
            bad += 1
            if bad <= 5: print('XDROP DIFF triangle', k, 'legal' if is_legal else 'out-of-width', 'leaked', l_leak)
    print('xdrop %s vs %s: %d legal triangles (%d beats) strictly identical-checked, %d out-of-width triangles '
          '(%d in-range beats kept, %d original beats at x >= %d dropped), candidate leaked %d beats, %d failures -> %s' % (
          os.path.basename(a), os.path.basename(b), legal, pix_legal, wide, pix_wide, dropped, XRES, leaked, bad,
          'PASS' if bad == 0 else 'FAIL'))
    return bad == 0

def parse_raw(path):
    d = {}; cur = None
    for ln in open(path):
        if ln.startswith('T '):
            cur = d.setdefault(int(ln.split()[1]), [])
        else:
            cur.append(tuple(int(v) for v in ln.split()))
    return d

def norm(seq):
    return [(a[:3] if (not a[6] or j < 2) else a) for j, a in enumerate(seq)]

def tris_of(path):
    return [from_line(l) for l in open(path) if l.strip()]

def cmd_raw(rawp, trisp, mode, sample):
    raw = parse_raw(rawp); ts = tris_of(trisp)
    bad = chk = clocks = 0
    for k, seq in raw.items():
        if k % sample: continue
        ref = ref_cycles(ts[k], shortcut=(mode != 'base'), xdrop=(mode == 'xdrop'))
        chk += 1; clocks += len(seq)
        if norm(ref) != norm(seq):
            bad += 1
            if bad <= 5:
                n = next((i for i, (x, y) in enumerate(zip(norm(ref), norm(seq))) if x != y), None)
                print('RAW MISMATCH triangle', k, 'len rtl/ref', len(seq), len(ref), 'first diff', n)
    print('raw %s vs port(%s): %d triangles (%d clocks) checked, %d mismatches' % (rawp, mode, chk, clocks, bad))
    return bad == 0

def cmd_perf(a, b):
    A = dict(tuple(map(int, l.split())) for l in open(a)); B = dict(tuple(map(int, l.split())) for l in open(b))
    ks = sorted(set(A) & set(B)); ta = sum(A[k] for k in ks); tb = sum(B[k] for k in ks)
    print('perf %d triangles: %d -> %d clocks (%.1f%% fewer)' % (len(ks), ta, tb, 100.0 * (ta - tb) / max(ta, 1)))

def cmd_stats(trisp, sample):
    ts = tris_of(trisp); fired = entry = late = fallback = wrap_off = 0
    for k, t in enumerate(ts):
        if k % sample: continue
        if not (t['bbe'][0] & XM) > (t['bbs'][0] & XM): fallback += 1
        elif not all(-WX_SMALL <= v < WX_SMALL for v in t['wx']): wrap_off += 1
        sb, ss = [], []
        a = ref_cycles(t, states=sb); b = ref_cycles(t, shortcut=True, states=ss)
        i = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), None)
        if i is None: continue
        fired += 1
        # state at the diverging clock (index i-2 in the TEST-cycle list; two header clocks precede it)
        st = sb[i - 2] if i >= 2 else '?'
        if st == 'SL': late += 1          # shortcut proof became true part-way through a SEARCH_LEFT sweep
        else: entry += 1                  # WALK_OUT entry / SEARCH_RIGHT
    print('stats: %d triangles sampled; shortcut fired in %d (diverges in WALK_OUT/SEARCH_RIGHT: %d, '
          'late, mid SEARCH_LEFT sweep: %d); static fallback: bad/zero-width bbox %d, |wIncX|>=2^19 %d' % (
          len(ts[::sample]), fired, entry, late, fallback, wrap_off))

if __name__ == '__main__':
    a = sys.argv
    sample = int(a[a.index('--sample') + 1]) if '--sample' in a else 1
    if a[1] == 'diff': sys.exit(0 if cmd_diff(a[2], a[3], '--strict' in a) else 1)
    elif a[1] == 'xdrop': sys.exit(0 if cmd_xdrop(a[2], a[3], a[4]) else 1)
    elif a[1] == 'raw': sys.exit(0 if cmd_raw(a[2], a[3], a[4], sample) else 1)
    elif a[1] == 'perf': cmd_perf(a[2], a[3])
    elif a[1] == 'stats': cmd_stats(a[2], sample)
