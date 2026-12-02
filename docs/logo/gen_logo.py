#!/usr/bin/env python3
"""Generate the dm-rtier logo (v3a) as PNG sizes, variants and favicon."""
import os
from PIL import Image, ImageDraw

S = 4
W = 512 * S
OUT = "docs/logo"
os.makedirs(OUT, exist_ok=True)


def r(v):
    return int(v * S)


def canvas():
    return Image.new("RGBA", (W, W), (0, 0, 0, 0))


def save(img, name, size=512):
    img.resize((size, size), Image.LANCZOS).save(os.path.join(OUT, name))
    print(name)


def arrow(d, x, y0, y1, color, w=10, head=20):
    down = y1 > y0
    base = y1 - head if down else y1 + head
    d.line([r(x), r(y0), r(x), r(base)], fill=color, width=r(w))
    d.polygon([(r(x), r(y1)), (r(x - head), r(base)),
               (r(x + head), r(base))], fill=color)


def draw_logo(d, dark=False, mono=False):
    if dark:
        d.rounded_rectangle([r(0), r(0), r(512), r(512)], radius=r(100),
                            fill=(11, 18, 32, 255))
    if mono:
        ssd = (255, 255, 255, 255)
        ssd_deep = (255, 255, 255, 90)
        smr = (255, 255, 255, 255)
        smr_hi = (255, 255, 255, 110)
        rail = (255, 255, 255, 110)
        amber = (255, 255, 255, 255)
        white = (255, 255, 255, 255)
    else:
        ssd = (34, 211, 238, 255)
        ssd_deep = (8, 145, 178, 255)
        smr = (71, 85, 105, 255) if dark else (51, 65, 85, 255)
        smr_hi = (148, 163, 184, 255) if dark else (100, 116, 139, 255)
        rail = (148, 163, 184, 120)
        amber = (251, 191, 36, 255)
        white = (226, 232, 240, 255)

    # SSD cache tier with NAND hint lines
    d.rounded_rectangle([r(72), r(88), r(440), r(208)], radius=r(28), fill=ssd)
    for i in range(3):
        d.line([r(100), r(120 + i * 26), r(412), r(120 + i * 26)],
               fill=ssd_deep, width=r(6))

    # SMR tier with shingled zones
    d.rounded_rectangle([r(72), r(304), r(440), r(424)], radius=r(28), fill=smr)
    span = (440 - 28) - 104
    step = span / 5.0
    for i in range(5):
        x0 = 104 + i * step
        d.line([(r(x0), r(410)), (r(x0 + step), r(334))], fill=smr_hi,
               width=r(5))

    # migration rails and arrows
    d.line([r(214), r(208), r(214), r(304)], fill=rail, width=r(8))
    d.line([r(298), r(208), r(298), r(304)], fill=rail, width=r(8))
    arrow(d, 214, 300, 216, amber, 10, 20)
    arrow(d, 298, 216, 300, white, 10, 20)


for name, kw in (("dm-rtier-logo.png", {}),
                 ("dm-rtier-logo-dark.png", {"dark": True}),
                 ("dm-rtier-logo-mono.png", {"mono": True})):
    img = canvas()
    draw_logo(ImageDraw.Draw(img), **kw)
    save(img, name, 512)

img = canvas()
draw_logo(ImageDraw.Draw(img))
for size in (128, 64, 32):
    save(img, "dm-rtier-logo-%d.png" % size, size)


def draw_fav(d):
    d.rounded_rectangle([r(64), r(96), r(448), r(240)], radius=r(24),
                        fill=(34, 211, 238, 255))
    d.rounded_rectangle([r(64), r(272), r(448), r(416)], radius=r(24),
                        fill=(51, 65, 85, 255))
    arrow(d, 256, 300, 200, (251, 191, 36, 255), 18, 36)


fav = canvas()
draw_fav(ImageDraw.Draw(fav))
fav512 = fav.resize((512, 512), Image.LANCZOS)
fav512.save(os.path.join(OUT, "dm-rtier-favicon-512.png"))
fav512.save(os.path.join(OUT, "dm-rtier-favicon.ico"),
            sizes=[(16, 16), (32, 32), (48, 48), (64, 64)])
print("dm-rtier-favicon.ico")
