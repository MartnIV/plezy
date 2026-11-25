#!/usr/bin/env python3
"""Generates the Meta Horizon Store listing art from store/icon-1024.png.

A release-channel install shows the art uploaded in the Developer Dashboard,
not the APK's launcher icon: with none uploaded the Library tile and store
page are blank, however good the adaptive icon is.

The cover art must carry the app's title exactly as it is listed (review
rejects anything else), so pass it if it differs from the default:

  python3 scripts/meta-store-art.py "Plezy for Quest"

Writes store/cover-landscape-2560x1440.png, cover-square-1440x1440.png,
cover-portrait-1008x1440.png and icon-512.png (square corners; the store
rounds them).
"""
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / "store" / "icon-1024.png"
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
TITLE = sys.argv[1] if len(sys.argv) > 1 else "Plezy for Quest"


def gradient(size, top, bottom):
    """The icon's own ground, so the logo sits in it with no visible seam."""
    w, h = size
    column = Image.new("RGB", (1, h))
    for y in range(h):
        t = y / max(h - 1, 1)
        column.putpixel((0, y), tuple(round(a + (b - a) * t) for a, b in zip(top, bottom)))
    return column.resize((w, h))


def render(path, size, logo_frac, title_frac):
    icon = Image.open(SOURCE).convert("RGB")
    top, bottom = icon.getpixel((icon.width // 2, 0)), icon.getpixel((icon.width // 2, icon.height - 1))
    w, h = size
    canvas = gradient(size, top, bottom)

    # The icon's square is a gradient too, so the headset is keyed out of it
    # row by row: each pixel's alpha is how far it stands from the ground at
    # its own height. A round feathered mask left a visible disc wherever the
    # icon's bloom met the extended gradient.
    side = int(min(w, h) * logo_frac)
    logo = icon.resize((side, side), Image.LANCZOS)
    px = logo.load()
    mask = Image.new("L", (side, side), 0)
    mp = mask.load()
    for y in range(side):
        ground = px[2, y]
        for x in range(side):
            d = sum(abs(a - b) for a, b in zip(px[x, y], ground))
            mp[x, y] = min(255, d * 6)

    font = ImageFont.truetype(FONT, int(h * title_frac))
    draw = ImageDraw.Draw(canvas)
    tb = draw.textbbox((0, 0), TITLE, font=font)
    tw, th = tb[2] - tb[0], tb[3] - tb[1]
    # The headset's visible body occupies roughly its middle half, so the
    # block is centred on that rather than on the padded square.
    gap = int(h * 0.02)
    block = int(side * 0.55) + gap + th
    y0 = (h - block) // 2 - int(side * 0.225)
    canvas.paste(logo, ((w - side) // 2, y0), mask)
    ty = y0 + int(side * 0.775) + gap
    draw.text(((w - tw) // 2 - tb[0], ty - tb[1]), TITLE, font=font, fill=(245, 246, 250))
    canvas.save(path)
    print(f"wrote {path.relative_to(ROOT)} {w}x{h}")


def main():
    out = ROOT / "store"
    render(out / "cover-landscape-2560x1440.png", (2560, 1440), 0.80, 0.085)
    render(out / "cover-square-1440x1440.png", (1440, 1440), 0.80, 0.075)
    render(out / "cover-portrait-1008x1440.png", (1008, 1440), 0.95, 0.055)
    Image.open(SOURCE).convert("RGB").resize((512, 512), Image.LANCZOS).save(out / "icon-512.png")
    print("wrote store/icon-512.png 512x512")


if __name__ == "__main__":
    main()
