"""Is the viewer's window steadier than the head? Grabs the window from the screen while reading the head pose from the
shared memory, then compares how far the picture moved between grabs with how far the head turned.
Usage: python -I viewer_motion.py 15 [wait]   (move the head, no thumbsticks; beeps at the start and the end)
Without stabilization the picture follows the head: big shifts, correlation near 1. With it, small head motions
leave the picture still. Plain Python and Pillow, no numpy."""
import ctypes, ctypes.wintypes as wt, math, mmap, struct, sys, time, winsound
from PIL import Image, ImageGrab

user32 = ctypes.windll.user32
ctypes.windll.shcore.SetProcessDpiAwareness(2)  # real pixels, like the screen grab
hwnd = user32.FindWindowW("PoxVrViewer.Mozilla", None)
if not hwnd:
    sys.exit("No viewer window.")
r = wt.RECT(); user32.GetClientRect(hwnd, ctypes.byref(r))
p = wt.POINT(0, 0); user32.ClientToScreen(hwnd, ctypes.byref(p))
# The middle third only: grabbing the whole window is slow (3 per second at 2600 x 1500).
box = (p.x + r.right // 3, p.y + r.bottom // 3, p.x + 2 * r.right // 3, p.y + 2 * r.bottom // 3)
m = mmap.mmap(-1, 64 + 128 * 4, tagname="Local\\PoxVrTools.Capture.v2", access=mmap.ACCESS_READ)

def pose():
    seq = struct.unpack_from('<q', m, 56)[0]
    return struct.unpack_from('<4f', m, 64 + 128 * (seq % 4))

W = 240
samples = []
secs = float(sys.argv[1]) if len(sys.argv) > 1 else 15
time.sleep(float(sys.argv[2]) if len(sys.argv) > 2 else 0)
winsound.Beep(880, 300)
t0 = time.perf_counter()
while time.perf_counter() - t0 < secs:
    q = pose()
    img = ImageGrab.grab(bbox=box)  # all_screens=True is 7 times slower.convert('L')
    h = max(1, round(img.height * W / img.width))
    cols = list(img.resize((W, 1), Image.BOX).tobytes())
    rows = list(img.resize((1, h), Image.BOX).tobytes())
    samples.append((time.perf_counter() - t0, q, cols, rows))
winsound.Beep(440, 600)

def shift(a, b, reach):
    """The offset s (pixels of the small grab) at which b[i] best matches a[i + s], by mean absolute difference."""
    best, at = None, 0
    n = len(a)
    for s in range(-reach, reach + 1):
        lo, hi = max(0, -s), min(n, n - s)
        if hi - lo < n // 2:
            continue
        d = sum(abs(a[i + s] - b[i]) for i in range(lo, hi)) / (hi - lo)
        if best is None or d < best:
            best, at = d, s
    return at

def turn(a, b):
    """Head turn from a to b in the head's own frame: (yaw, pitch) in degrees."""
    ax, ay, az, aw = a; bx, by, bz, bw = b
    # conj(a) * b
    x = aw * bx - ax * bw - ay * bz + az * by
    y = aw * by + ax * bz - ay * bw - az * bx
    z = aw * bz - ax * by + ay * bx - az * bw
    w = aw * bw + ax * bx + ay * by + az * bz
    if w < 0: x, y, z, w = -x, -y, -z, -w
    return 2 * math.degrees(y), 2 * math.degrees(x)

dx, dy, yaw, pitch = [], [], [], []
for i in range(1, len(samples)):
    _, qa, ca, ra = samples[i - 1]
    _, qb, cb, rb = samples[i]
    dx.append(shift(ca, cb, 40)); dy.append(shift(ra, rb, 30))
    t = turn(qa, qb); yaw.append(t[0]); pitch.append(t[1])

def corr(a, b):
    n = len(a); ma = sum(a) / n; mb = sum(b) / n
    sa = math.sqrt(sum((v - ma) ** 2 for v in a)); sb = math.sqrt(sum((v - mb) ** 2 for v in b))
    return sum((a[i] - ma) * (b[i] - mb) for i in range(n)) / (sa * sb) if sa > 0 and sb > 0 else 0.0

def slope(a, b):  # b = k a
    d = sum(v * v for v in a)
    return sum(a[i] * b[i] for i in range(len(a))) / d if d else 0.0

n = len(samples)
print('grabs %d in %.0f s (%.0f per second), window %dx%d' % (n, secs, n / secs, box[2] - box[0], box[3] - box[1]))
print('head: yaw moved %.1f deg in all, pitch %.1f' % (sum(abs(v) for v in yaw), sum(abs(v) for v in pitch)))
print('picture: moved %d px sideways, %d px up/down in all (of %d px wide)' % (sum(abs(v) for v in dx), sum(abs(v) for v in dy), W))
print('sideways: correlation with yaw %.2f, %.2f px per degree' % (corr(yaw, dx), slope(yaw, dx)))
print('up/down: correlation with pitch %.2f, %.2f px per degree' % (corr(pitch, dy), slope(pitch, dy)))
