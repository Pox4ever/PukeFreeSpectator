import csv, math, os, sys
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'analyze_tiles_offset.py')).read()
# reuse the helpers without running the report
helpers = src.split("rows = list(csv.DictReader")[0]
exec(helpers)
for p in sys.argv[1:]:
    rows = list(csv.DictReader(open(p)))
    n = len(rows); t = [float(r['t']) for r in rows]
    tl, tr, tu, td = [float(rows[0][k]) for k in ('tl', 'tr', 'tu', 'td')]
    Q = [tuple(float(r[k]) for k in ('qx', 'qy', 'qz', 'qw')) for r in rows]
    def to_px(x, y): return ((x-tl)/(tr-tl)*GW-0.5, (tu-y)/(tu-td)*GH-0.5)
    cx, cy = GW/2, GH/2
    tx0, ty0 = tl + (cx+0.5)/GW*(tr-tl), tu - (cy+0.5)/GH*(tu-td)
    px, py = [0.0], [0.0]
    for i in range(1, n):
        e = unrot(Q[i], rot(Q[i-1], (tx0, ty0, -1.0)))
        q = to_px(e[0]/-e[2], e[1]/-e[2]); px.append(q[0]-cx); py.append(q[1]-cy)
    mx = [0.0] + [float(r['mdx']) for r in rows[1:]]; my = [0.0] + [float(r['mdy']) for r in rows[1:]]
    def path(v):
        out, s = [], 0.0
        for x in v: s += x; out.append(s)
        return out
    def corr(a, b):
        ma, mb = sum(a)/len(a), sum(b)/len(b)
        ab = sum((x-ma)*(y-mb) for x, y in zip(a, b)); aa = sum((x-ma)**2 for x in a); bb = sum((y-mb)**2 for y in b)
        return ab/math.sqrt(aa*bb) if aa > 0 and bb > 0 else 0
    print('=====', p.split('\\')[-1])
    print('  shake from the head pose alone: x %.2f px, y %.2f px | in the picture: x %.2f px, y %.2f px' % (
        shake(path(px), t), shake(path(py), t), shake(path(mx), t), shake(path(my), t)))
    print('  per-frame correlation picture vs head: x %+.3f, y %+.3f' % (corr(mx[1:], px[1:]), corr(my[1:], py[1:])))
    big = sum(1 for v in mx if abs(v) > 8)
    print('  frames with picture moving > 8 px sideways: %d of %d (largest %.1f px)' % (big, n, max(abs(v) for v in mx)))
    # regions disagreeing: spread of region x shifts per frame
    spreads = []
    for r in rows[1:]:
        xs = [float(r['r%dx' % k]) for k in range(12) if r.get('r%dx' % k, '') != '']
        if len(xs) >= 4: spreads.append(max(xs) - min(xs))
    spreads.sort()
    print('  spread between regions per frame (x): median %.2f px, p90 %.2f px' % (spreads[len(spreads)//2], spreads[int(len(spreads)*.9)]))
