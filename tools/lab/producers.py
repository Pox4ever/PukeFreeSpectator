"""Passive, per published frame: its texture generation (which source), header pid, pose; reports switches and jumps."""
import mmap, struct, sys, time, math
m = mmap.mmap(-1, 64 + 128*4, tagname="Local\\PoxVrTools.Capture.v2", access=mmap.ACCESS_READ)
secs = float(sys.argv[1]); out = []
last = struct.unpack_from('<q', m, 56)[0]; t0 = time.perf_counter()
while time.perf_counter() - t0 < secs:
    seq = struct.unpack_from('<q', m, 56)[0]
    if seq != last:
        for s in range(max(last + 1, seq - 2), seq + 1):
            o = 64 + 128*(s % 4)
            out.append((time.perf_counter()-t0, s, struct.unpack_from('<I', m, 32)[0], struct.unpack_from('<i', m, o+52)[0], struct.unpack_from('<4f', m, o)))
        last = seq
def ang(a, b):
    ax, ay, az, aw = a; bx, by, bz, bw = b
    x = aw*bx - ax*bw - ay*bz + az*by; y = aw*by + ax*bz - ay*bw - az*bx; z = aw*bz - ax*by + ay*bx - az*bw; w = aw*bw + ax*bx + ay*by + az*bz
    return 2*math.degrees(math.atan2(math.sqrt(x*x+y*y+z*z), abs(w)))
if len(out) < 2:
    sys.exit('No frames in %.0f s: start the viewer and a game first.' % secs)
gens = {}
for r in out: gens[r[3]] = gens.get(r[3], 0) + 1
print('frames %d in %.0f s; by generation %s; header pids %s' % (len(out), secs, gens, sorted(set(r[2] for r in out))))
sw = [(out[i][0], out[i-1][3], out[i][3]) for i in range(1, len(out)) if out[i][3] != out[i-1][3]]
print('generation switches: %d' % len(sw), ' '.join('t=%.2f %d->%d' % s for s in sw[:20]))
jumps = [(out[i][0], ang(out[i-1][4], out[i][4]), out[i][3], out[i][1]-out[i-1][1]) for i in range(1, len(out))]
big = [j for j in jumps if j[1] > 8]
print('pose jumps > 8 deg between consecutive frames: %d' % len(big), ' '.join('t=%.2f %.0fdeg gen%d step%d' % j for j in big[:20]))
seqgaps = {}
for i in range(1, len(out)): g = out[i][1]-out[i-1][1]; seqgaps[g] = seqgaps.get(g, 0) + 1
times = [out[i][0]-out[i-1][0] for i in range(1, len(out))]
print('seq steps', seqgaps, '; longest gap between frames %.0f ms' % (1000*max(times)))
