import math, sys
from PIL import Image, ImageDraw, ImageFilter
N = 1024
def rot(pts, cx, cy, a):
    c, s = math.cos(a), math.sin(a)
    return [(cx + (x - cx) * c - (y - cy) * s, cy + (x - cx) * s + (y - cy) * c) for x, y in pts]
def rrect(d, box, r, fill): d.rounded_rectangle(box, r, fill=fill)

def strip_piece(x0, x1, frames, hole=44, step=82):
    """A film strip piece drawn flat on its own layer, x0..x1, height 360 centred."""
    L = Image.new("RGBA", (N, N), 0); d = ImageDraw.Draw(L)
    y0, y1 = N/2 - 190, N/2 + 190
    rrect(d, (x0, y0, x1, y1), 44, (30, 34, 48, 255))
    # sprocket holes
    x = x0 + 34
    while x + hole < x1 - 20:
        rrect(d, (x, y0 + 26, x + hole, y0 + 26 + hole), 10, (245, 246, 250, 255))
        rrect(d, (x, y1 - 26 - hole, x + hole, y1 - 26), 10, (245, 246, 250, 255))
        x += step
    # picture frames
    fw = (x1 - x0 - 40 - 24 * (len(frames) - 1)) / len(frames)
    fx = x0 + 20
    for c1, c2 in frames:
        fh = 200 if hole == 44 else 150
        g = Image.new("RGBA", (int(fw), fh)); gd = ImageDraw.Draw(g)
        for i in range(fh):
            t = i / (fh - 1)
            gd.line([(0, i), (fw, i)], fill=tuple(int(c1[k] + (c2[k] - c1[k]) * t) for k in range(3)) + (255,))
        m = Image.new("L", g.size, 0); ImageDraw.Draw(m).rounded_rectangle((0, 0, g.size[0]-1, fh - 1), 22, fill=255)
        L.paste(g, (int(fx), int(N/2 - fh / 2)), m)
        fx += fw + 24
    return L

def blade(cx, cy, a, mirror, k=1.0):
    # one scissor half: blade from pivot towards +x, handle ring towards -x
    L = Image.new("RGBA", (N, N), 0); d = ImageDraw.Draw(L)
    sgn = -1 if mirror else 1
    bl = [(cx - 40, cy - 30 * k * sgn), (cx + 360, cy - 6 * k * sgn), (cx + 380, cy + 4 * sgn), (cx - 40, cy + 34 * k * sgn)]
    d.polygon(rot(bl, cx, cy, a), fill=(214, 220, 230, 255))
    if k == 1.0:
        edge = [(cx - 40, cy + 4 * sgn), (cx + 370, cy + 0 * sgn), (cx + 380, cy + 4 * sgn), (cx - 40, cy + 34 * sgn)]
        d.polygon(rot(edge, cx, cy, a), fill=(160, 168, 184, 255))
    # arm to ring
    arm = [(cx - 40, cy + 30 * sgn), (cx - 180, cy - 10 * sgn), (cx - 160, cy - 80 * sgn), (cx - 40, cy - 30 * sgn)]
    d.polygon(rot(arm, cx, cy, a), fill=(244, 63, 94, 255))
    rx, ry = rot([(cx - 215, cy - 70 * sgn)], cx, cy, a)[0]
    d.ellipse((rx - 100, ry - 100, rx + 100, ry + 100), fill=(244, 63, 94, 255))
    ri = 52 if k == 1.0 else 40
    d.ellipse((rx - ri, ry - ri, rx + ri, ry + ri), fill=(0, 0, 0, 0))
    return L

def sparkle(d, x, y, r, col):
    k = r * 0.22
    d.polygon([(x, y - r), (x + k, y - k), (x + r, y), (x + k, y + k), (x, y + r), (x - k, y + k), (x - r, y), (x - k, y - k)], fill=col)

def build(simple=False):
    img = Image.new("RGBA", (N, N), 0)
    # two strip pieces with a snip gap, tilted
    if simple:
        a = Image.alpha_composite(strip_piece(190, 470, [((52,211,153),(5,150,105))], 70, 120),
                                  strip_piece(540, 830, [((192,132,252),(147,51,234))], 70, 120))
    else:
        a = Image.alpha_composite(strip_piece(40, 470, [((52,211,153),(5,150,105)), ((96,165,250),(37,99,235))]),
                                  strip_piece(530, 990, [((251,191,36),(249,115,22)), ((192,132,252),(147,51,234))]))
    a = a.rotate(18, resample=Image.BICUBIC, center=(N/2, N/2 + 60))
    # drop the right piece a touch so the cut looks snipped
    edge = a.split()[3].filter(ImageFilter.MaxFilter(25))
    rim = Image.new("RGBA", (N, N), (255, 255, 255, 255)); rim.putalpha(edge)
    img = Image.alpha_composite(img, rim)
    img = Image.alpha_composite(img, a)
    # scissors, opened, crossing at the gap
    cx, cy = 560, 420
    k = 1.8 if simple else 1.0
    sc = Image.alpha_composite(blade(cx, cy, math.radians(-62), False, k), blade(cx, cy, math.radians(-118), True, k))
    sc = Image.alpha_composite(blade(cx, cy, math.radians(-75), False), blade(cx, cy, math.radians(-105 + 180), True)) if False else sc
    # shadow
    sh = sc.split()[3].filter(ImageFilter.GaussianBlur(14)).point(lambda v: v * 0.45)
    shadow = Image.new("RGBA", (N, N), (0, 0, 0, 255)); shadow.putalpha(sh)
    img = Image.alpha_composite(img, Image.new("RGBA", (N, N), 0)); img.alpha_composite(shadow, (10, 16))
    img = Image.alpha_composite(img, sc)
    d = ImageDraw.Draw(img)
    d.ellipse((cx - 30, cy - 30, cx + 30, cy + 30), fill=(71, 85, 105, 255))
    d.ellipse((cx - 13, cy - 13, cx + 13, cy + 13), fill=(226, 232, 240, 255))
    if not simple:
        sparkle(d, 880, 150, 95, (253, 224, 71, 255))
        sparkle(d, 770, 70, 45, (253, 224, 71, 255))
        sparkle(d, 950, 300, 38, (255, 255, 255, 255))
    else:
        sparkle(d, 870, 160, 130, (253, 224, 71, 255))
    bb = img.getbbox()
    c = img.crop(bb); side = int(max(c.size) * 1.04)
    out = Image.new("RGBA", (side, side), 0); out.alpha_composite(c, ((side - c.size[0]) // 2, (side - c.size[1]) // 2))
    return out.resize((N, N), Image.LANCZOS)

big, small = build(), build(True)
big.resize((512, 512), Image.LANCZOS).save("preview.png")
sizes = [16, 20, 24, 32, 40, 48, 64, 128, 256]
imgs = [(small if s <= 32 else big).resize((s, s), Image.LANCZOS) for s in sizes]
row = Image.new("RGBA", (sum(sizes) + 10 * len(sizes), 256), (240, 240, 240, 255))
x = 0
for im in imgs: row.alpha_composite(im, (x, 0)); x += im.size[0] + 10
dark = Image.new("RGBA", row.size, (32, 32, 32, 255)); x = 0
for im in imgs: dark.alpha_composite(im, (x, 0)); x += im.size[0] + 10
sheet = Image.new("RGBA", (row.size[0], 512)); sheet.paste(row, (0, 0)); sheet.paste(dark, (0, 256)); sheet.save("sizes.png")
if len(sys.argv) > 1:
    imgs[-1].save(sys.argv[1], sizes=[(s, s) for s in sizes], append_images=imgs[:-1])
