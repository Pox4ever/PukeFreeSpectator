"""How much of the picture's motion do the poses explain? Works in pixels, per region, so no conversion to angles can
bias it. For each region of the picture, the recorded poses predict where its content moves (rotation only, or rotation
plus the eye's travel for a scene at distance D); the leftover is what a perfect stabilizer of that kind couldn't remove.
Usage: python -I analyze_tiles.py <capture_probe csv> ..."""
import csv, math, sys

GW, GH, TX, TY, SEARCH = 320, 180, 4, 3, 12


def conj(q): return (-q[0], -q[1], -q[2], q[3])
def mul(a, b):
    return (a[3]*b[0]+a[0]*b[3]+a[1]*b[2]-a[2]*b[1], a[3]*b[1]-a[0]*b[2]+a[1]*b[3]+a[2]*b[0],
            a[3]*b[2]+a[0]*b[1]-a[1]*b[0]+a[2]*b[3], a[3]*b[3]-a[0]*b[0]-a[1]*b[1]-a[2]*b[2])
def rot(q, v): return mul(mul(q, (v[0], v[1], v[2], 0.0)), conj(q))[:3]  # camera axes to world
def unrot(q, v): return mul(mul(conj(q), (v[0], v[1], v[2], 0.0)), q)[:3]  # world to camera axes
def median(v):
    v = sorted(v); n = len(v)
    return v[n//2] if n % 2 else 0.5*(v[n//2-1]+v[n//2])
def shake(s, t, window=0.3):  # motion left after removing the slow part (centred moving average)
    res, j0, j1 = [], 0, 0
    for i in range(len(s)):
        while t[j0] < t[i]-window/2: j0 += 1
        while j1 < len(s)-1 and t[j1+1] <= t[i]+window/2: j1 += 1
        res.append(s[i] - sum(s[j0:j1+1])/(j1-j0+1))
    return math.sqrt(sum(x*x for x in res)/len(res))


def tile_centres():
    out = []
    for ty in range(TY):
        for tx in range(TX):
            x0 = max(SEARCH+2, tx*GW//TX); x1 = min(GW-SEARCH-2, (tx+1)*GW//TX)
            y0 = max(SEARCH+2, ty*GH//TY); y1 = min(GH-SEARCH-2, (ty+1)*GH//TY)
            out.append(((x0+x1)/2, (y0+y1)/2))
    return out


for path in sys.argv[1:]:
    rows = list(csv.DictReader(open(path)))
    name = path.replace('\\', '/').split('/')[-1]
    n = len(rows)
    t = [float(r['t']) for r in rows]
    tl, tr, tu, td = [float(rows[0][k]) for k in ('tl', 'tr', 'tu', 'td')]
    Q = [tuple(float(r[k]) for k in ('qx', 'qy', 'qz', 'qw')) for r in rows]
    P = [tuple(float(r[k]) for k in ('px', 'py', 'pz')) for r in rows]
    centres = tile_centres()

    def to_tan(px, py): return (tl + (px+0.5)/GW*(tr-tl), tu - (py+0.5)/GH*(tu-td))
    def to_px(x, y): return ((x-tl)/(tr-tl)*GW-0.5, (tu-y)/(tu-td)*GH-0.5)

    def predict(i, c, inv):  # where the content at region centre c in frame i-1 is in frame i
        tx, ty = to_tan(*c)
        d = (tx, ty, -1.0)
        if inv <= 0:  # infinitely far: rotation only
            w = rot(Q[i-1], d); e = unrot(Q[i], w)
        else:  # a point at depth 1/inv along the view
            pc = tuple(v/inv for v in d)
            pw = tuple(a+b for a, b in zip(P[i-1], rot(Q[i-1], pc)))
            e = unrot(Q[i], tuple(a-b for a, b in zip(pw, P[i])))
        if e[2] > -1e-6: return None
        return to_px(e[0]/-e[2], e[1]/-e[2])

    def leftover(inv):  # per-frame median over regions of (measured - predicted), in pixels
        lx, ly = [0.0], [0.0]
        for i in range(1, n):
            ex, ey = [], []
            for k, c in enumerate(centres):
                mx, my = rows[i].get('r%dx' % k, ''), rows[i].get('r%dy' % k, '')
                if mx == '' or my == '': continue
                p = predict(i, c, inv)
                if p is None: continue
                ex.append(float(mx) - (p[0]-c[0])); ey.append(float(my) - (p[1]-c[1]))
            lx.append(median(ex) if ex else 0.0); ly.append(median(ey) if ey else 0.0)
        return lx, ly

    def path(v):
        out, s = [], 0.0
        for x in v: s += x; out.append(s)
        return out

    # The picture's own motion: median over regions of measured shifts.
    mx = [0.0] + [float(rows[i]['mdx']) for i in range(1, n)]; my = [0.0] + [float(rows[i]['mdy']) for i in range(1, n)]
    degX = math.degrees((tr-tl)/GW/(1+((tl+tr)/2)**2))  # per pixel, near the middle of the picture
    degY = math.degrees((tu-td)/GH/(1+((tu+td)/2)**2))
    base = (shake(path(mx), t), shake(path(my), t))
    print('\n=====', name, '%d frames, %.1f s; tiles usable on average %.1f of 12' % (n, t[-1]-t[0], sum(int(r['tiles']) for r in rows[1:])/(n-1)))
    print('  %-34s shake x %.2f px y %.2f px  (%.3f / %.3f deg)' % ('picture motion', base[0], base[1], base[0]*degX, base[1]*degY))
    results = {}
    for label, inv in [('rotation only', 0.0)] + [('rotation + position, %.2f m' % d, 1/d) for d in (5.0, 2.0, 1.5, 1.0, 0.75, 0.5, 0.35, 0.25)]:
        lx, ly = leftover(inv)
        sx, sy = shake(path(lx), t), shake(path(ly), t)
        results[label] = sx + sy
        print('  %-34s left x %.2f px y %.2f px  (%.3f / %.3f deg)  removable %.0f%%' % (
            label, sx, sy, sx*degX, sy*degY, 100*(1-(sx+sy)/(base[0]+base[1]))))
    best = min((v, k) for k, v in results.items() if k != 'rotation only')
    print('  => rotation only can remove %.0f%%; with position, best %s, %.0f%%' % (
        100*(1-results['rotation only']/sum(base)), best[1].split(', ')[1], 100*(1-best[0]/sum(base))))
