import csv, math, os, sys
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'analyze_tiles_offset.py')).read()
exec(src.split("rows = list(csv.DictReader")[0])
for p in sys.argv[1:]:
    rows = list(csv.DictReader(open(p))); n = len(rows)
    tl, tr, tu, td = [float(rows[0][k]) for k in ('tl', 'tr', 'tu', 'td')]
    Q = [tuple(float(r[k]) for k in ('qx', 'qy', 'qz', 'qw')) for r in rows]
    P = [tuple(float(r[k]) for k in ('px', 'py', 'pz')) for r in rows]
    def to_px(x, y): return ((x-tl)/(tr-tl)*GW-0.5, (tu-y)/(tu-td)*GH-0.5)
    cx, cy = GW/2, GH/2
    d0 = (tl + (cx+0.5)/GW*(tr-tl), tu - (cy+0.5)/GH*(tu-td), -1.0)
    pred = [(0.0, 0.0)]
    for i in range(1, n):
        e = unrot(Q[i], rot(Q[i-1], d0)); q = to_px(e[0]/-e[2], e[1]/-e[2]); pred.append((q[0]-cx, q[1]-cy))
    meas = [(0.0, 0.0)] + [(float(r['mdx']), float(r['mdy'])) for r in rows[1:]]
    # residual per frame (picture - pose), for frames one publish apart
    res = []
    for i in range(1, n):
        if int(rows[i]['seq']) - int(rows[i-1]['seq']) != 1 or rows[i]['ok'] != '1': continue
        res.append((abs(meas[i][0]-pred[i][0]), i))
    res.sort(reverse=True)
    vals = sorted(r for r, _ in res)
    print('=====', p.split('\\')[-1], 'per-frame |picture - pose| x: median %.2f, p95 %.2f, p99 %.2f, max %.2f px; frames > 3 px: %d of %d' % (
        vals[len(vals)//2], vals[int(.95*len(vals))], vals[int(.99*len(vals))], vals[-1], sum(1 for v in vals if v > 3), len(vals)))
    for r, i in res[:6]:
        print('  frame %d t=%.3f: ' % (i, float(rows[i]['t'])) + ' | '.join('%d: seq+%d pose %.1f pic %.1f pos.x %.4f' % (
            j, int(rows[j]['seq'])-int(rows[j-1]['seq']), pred[j][0], meas[j][0], P[j][0]) for j in range(i-2, min(i+3, n))))
