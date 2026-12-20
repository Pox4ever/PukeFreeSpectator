"""Frame by frame: does each published image move as its own pose says? ratio = picture shift / pose-predicted shift
for frames where the head turned enough to tell. 1 = right image, 0 = same image as before, 2 = an image skipped."""
import csv, math, os, sys
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'analyze_tiles_offset.py')).read()
exec(src.split("rows = list(csv.DictReader")[0])
for p in sys.argv[1:]:
    rows = list(csv.DictReader(open(p)))
    n = len(rows)
    tl, tr, tu, td = [float(rows[0][k]) for k in ('tl', 'tr', 'tu', 'td')]
    Q = [tuple(float(r[k]) for k in ('qx', 'qy', 'qz', 'qw')) for r in rows]
    seq = [int(r['seq']) for r in rows]
    def to_px(x, y): return ((x-tl)/(tr-tl)*GW-0.5, (tu-y)/(tu-td)*GH-0.5)
    cx, cy = GW/2, GH/2
    d0 = (tl + (cx+0.5)/GW*(tr-tl), tu - (cy+0.5)/GH*(tu-td), -1.0)
    pred = [0.0]
    for i in range(1, n):
        e = unrot(Q[i], rot(Q[i-1], d0)); pred.append(to_px(e[0]/-e[2], e[1]/-e[2])[0]-cx)
    meas = [0.0] + [float(r['mdx']) for r in rows[1:]]
    gaps = [seq[i]-seq[i-1] for i in range(1, n)]
    samepose = sum(1 for i in range(1, n) if Q[i] == Q[i-1])
    print('=====', p.split('\\')[-1], n, 'frames')
    print('  seq steps:', {g: gaps.count(g) for g in sorted(set(gaps))}, '| pose identical to previous frame:', samepose)
    bins = {'~0 (repeat)': 0, '~0.5': 0, '~1 (right)': 0, '~1.5': 0, '~2 (skip)': 0, 'other': 0}
    odd = []
    for i in range(1, n):
        if gaps[i-1] != 1 or abs(pred[i]) < 3 or rows[i]['ok'] != '1': continue
        r = meas[i]/pred[i]
        k = '~0 (repeat)' if r < 0.25 else '~0.5' if r < 0.75 else '~1 (right)' if r < 1.25 else '~1.5' if r < 1.75 else '~2 (skip)' if r < 2.4 else 'other'
        bins[k] += 1
        if k != '~1 (right)': odd.append((i, round(pred[i], 1), round(meas[i], 1), round(pred[i-1], 1), round(pred[i+1] if i+1 < n else 0, 1)))
    tot = sum(bins.values())
    print('  frames with >3 px turn:', tot, ' '.join('%s %d%%' % (k, round(100*v/max(tot, 1))) for k, v in bins.items()))
    for o in odd[:12]: print('   frame %d: pose says %.1f px, picture moved %.1f px (pose neighbours %.1f, %.1f)' % o)
