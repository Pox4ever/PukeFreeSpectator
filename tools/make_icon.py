"""Builds src/viewer/pukefreespectator.ico from docs/images/PS_Logo.jpeg.

Run with `python -I tools/make_icon.py` from the repository root after the logo changes; needs Pillow.
Large sizes show the whole logo. Small ones (taskbar, title bar) show only the P and its ring: the name under it
would be a grey smear at 32 px. The logo's rounded corners become transparent.
"""
import sys
from pathlib import Path
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
LOGO = ROOT / "docs" / "images" / "PS_Logo.jpeg"
OUT = ROOT / "src" / "viewer" / "pukefreespectator.ico"

LARGE = [256, 128, 64]
SMALL = [48, 40, 32, 24, 20, 16]
CORNER = 0.19             # corner radius of the logo's rounded square, as a fraction of its side
P_BOX = (235, 406, 1835, 2006)  # square around the P and its ring, in the 2048 px logo
NAME_TOP = 1720            # the name under the P starts below this row


def rounded(img: Image.Image, radius_fraction: float) -> Image.Image:
    size = img.size[0]
    scale = 4  # draw the mask larger, then shrink it, for smooth edges
    mask = Image.new("L", (size * scale, size * scale), 0)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, size * scale - 1, size * scale - 1),
                                           radius=int(size * scale * radius_fraction), fill=255)
    out = img.convert("RGBA")
    out.putalpha(mask.resize((size, size), Image.LANCZOS))
    return out


def main() -> int:
    logo = Image.open(LOGO).convert("RGB")
    if logo.size != (2048, 2048):
        print(f"expected a 2048x2048 logo, got {logo.size}: check P_BOX", file=sys.stderr)
        return 1
    background = logo.getpixel((1024, 60))
    # The P alone: cover the name under it with the logo's own background, then crop.
    covered = logo.copy()
    ImageDraw.Draw(covered).rectangle((0, NAME_TOP, 2048, 2048), fill=background)
    p_only = covered.crop(P_BOX)

    images = [rounded(logo.resize((s, s), Image.LANCZOS), CORNER) for s in LARGE]
    images += [rounded(p_only.resize((s, s), Image.LANCZOS), CORNER) for s in SMALL]
    images[0].save(OUT, format="ICO", sizes=[im.size for im in images], append_images=images[1:])
    print(f"wrote {OUT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
