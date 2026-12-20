"""Rotation-only leftover per region (as analyze_tiles.py), with the pose shifted against the picture by a fraction of a
frame, and with the yaw direction flipped as a sanity check. Usage: python -I analyze_tiles_offset.py <csv>"""
import csv, math, sys

GW, GH, TX, TY, SEARCH = 320, 180, 4, 3, 12


def conj(q): return (-q[0], -q[1], -q[2], q[3])
def mul(a, b):
    return (a[3]*b[0]+a[0]*b[3]+a[1]*b[2]-a[2]*b[1], a[3]*b[1]-a[0]*b[2]+a[1]*b[3]+a[2]*b[0],
            a[3]*b[2]+a[0]*b[1]-a[1]*b[0]+a[2]*b[3], a[3]*b[3]-a[0]*b[0]-a[1]*b[1]-a[2]*b[2])
def rot(q, v): return mul(mul(q, (v[0], v[1], v[2], 0.0)), conj(q))[:3]
def unrot(q, v): return mul(mul(conj(q), (v[0], v[1], v[2], 0.0)), q)[:3]
def slerp(a, b, f):
    if sum(x*y for x, y in zip(a, b)) < 0: b = tuple(-x for x in b)
    d = mul(b, conj(a))
    vl = math.sqrt(d[0]**2 + d[1]**2 + d[2]**2)
    if vl < 1e-9: return b
    h = math.atan2(vl, d[3]) * f; s = math.sin(h) / vl
    r = mul((d[0]*s, d[1]*s, d[2]*s, math.cos(h)), a)
    n = math.sqrt(sum(x*x for x in r)); return tuple(x/n for x in r)
def median(v):
    v = sorted(v); n = len(v)
    return v[n//2] if n % 2 else 0.5*(v[n//2-1]+v[n//2])
def shake(s, t, window=0.3):
    res, j0, j1 = [], 0, 0
    for i in range(len(s)):
        while t[j0] < t[i]-window/2: j0 += 1
        while j1 < len(s)-1 and t[j1+1] <= t[i]+window/2: j1 += 1
        res.append(s[i] - sum(s[j0:j1+1])/(j1-j0+1))
    return math.sqrt(sum(x*x for x in res)/len(res))


rows = list(csv.DictReader(open(sys.argv[1])))
n = len(rows)
t = [float(r['t']) for r in rows]
tl, tr, tu, td = [float(rows[0][k]) for k in ('tl', 'tr', 'tu', 'td')]
Q = [tuple(float(r[k]) for k in ('qx', 'qy', 'qz', 'qw')) for r in rows]
seq = [int(r['seq']) for r in rows]
centres = []
for ty in range(TY):
    for tx in range(TX):
        x0 = max(SEARCH+2, tx*GW//TX); x1 = min(GW-SEARCH-2, (tx+1)*GW//TX)
        y0 = max(SEARCH+2, ty*GH//TY); y1 = min(GH-SEARCH-2, (ty+1)*GH//TY)
        centres.append(((x0+x1)/2, (y0+y1)/2))
def to_tan(px, py): return (tl + (px+0.5)/GW*(tr-tl), tu - (py+0.5)/GH*(tu-td))
def to_px(x, y): return ((x-tl)/(tr-tl)*GW-0.5, (tu-y)/(tu-td)*GH-0.5)
def pose(i, off):
    x = min(max(i + off, 0), n - 1.000001); k = int(math.floor(x))
    return slerp(Q[k], Q[min(k+1, n-1)], x-k)
def path(v):
    out, s = [], 0.0
    for x in v: s += x; out.append(s)
    return out

mx = [0.0] + [float(rows[i]['mdx']) for i in range(1, n)]; my = [0.0] + [float(rows[i]['mdy']) for i in range(1, n)]
base = (shake(path(mx), t), shake(path(my), t))
gaps = sorted(seq[i]-seq[i-1] for i in range(1, n))
print('picture motion shake x %.2f px, y %.2f px; published frames between samples: median %d' % (base[0], base[1], gaps[len(gaps)//2]))
print('per-frame median shift rms: x %.2f px, y %.2f px; regions usable %.1f of 12' % (
    math.sqrt(sum(v*v for v in mx)/n), math.sqrt(sum(v*v for v in my)/n), sum(int(r['tiles']) for r in rows[1:])/(n-1)))

def leftover(off, flip=1.0):
    P = [pose(i, off) for i in range(n)]
    if flip < 0:  # mirror the yaw: negate the y and w? no - negate rotation about the vertical axis
        P = [(-q[0], q[1], -q[2], q[3]) for q in P]  # mirrors left-right
    lx, ly = [0.0], [0.0]
    for i in range(1, n):
        ex, ey = [], []
        for k, c in enumerate(centres):
            vx, vy = rows[i].get('r%dx' % k, ''), rows[i].get('r%dy' % k, '')
            if vx == '' or vy == '': continue
            tx, ty = to_tan(*c)
            e = unrot(P[i], rot(P[i-1], (tx, ty, -1.0)))
            if e[2] > -1e-6: continue
            p = to_px(e[0]/-e[2], e[1]/-e[2])
            ex.append(float(vx) - (p[0]-c[0])); ey.append(float(vy) - (p[1]-c[1]))
        lx.append(median(ex) if ex else 0.0); ly.append(median(ey) if ey else 0.0)
    return shake(path(lx), t), shake(path(ly), t)

print(' offset   left x px   left y px   removable x  y')
for off in [x/4 for x in range(-12, 13)]:
    sx, sy = leftover(off)
    print('  %+5.2f    %.2f        %.2f        %3.0f%%  %3.0f%%' % (off, sx, sy, 100*(1-sx/base[0]), 100*(1-sy/base[1])))
sx, sy = leftover(0, -1)
print(' mirrored left-right at offset 0: left x %.2f, y %.2f' % (sx, sy))
