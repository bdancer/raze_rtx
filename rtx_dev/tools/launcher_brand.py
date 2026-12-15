"""Raze RTX launcher icon and banner, B&B Lab style (design A).

    uv run --no-project --with pillow,numpy,fonttools,brotli tools/launcher_brand.py <out dir> [--install]

Writes icon.png (256), icon_sizes.png (it at every size Windows uses, on light and dark)
and banner.png (1120x157 at 3x, for high-DPI screens: the launcher scales it to the
display and shows the middle 700, version bottom right).
--install also writes them into the game: game_icon.ico and widgets/banner.png.
"""
import io
import os
import re
import sys

import numpy as np
from fontTools.ttLib import TTFont
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))  # the workspace: raze/, build/, gamedata/
OUT = sys.argv[1]
INK, PAPER, GRAPHITE, MUTED, SIGNAL = (21, 21, 26), (251, 249, 245), (58, 58, 64), (150, 146, 138), (232, 85, 43)
SS = 8  # supersampling
BW, BH, BSCALE = 1120, 157, 3  # BSCALE: the number in launcherbanner.cpp's LoadResource
SIZES = [256, 64, 48, 32, 24, 16]


def font(name, size):
    """The site's woff2 fonts (Sora, IBM Plex), read directly."""
    f = TTFont(os.path.join(ROOT, "raze", "rtx_dev", "site", "fonts", name + ".woff2"))
    f.flavor = None
    buf = io.BytesIO()
    f.save(buf)
    buf.seek(0)
    return ImageFont.truetype(buf, size)


def glow(layer, radius, gain=1.0):
    """The light layer plus a soft bloom of it."""
    b = layer.filter(ImageFilter.GaussianBlur(radius))
    return ImageChops.add(layer, b.point(lambda v: min(255, int(v * gain))))


def scaled(color, k):
    return tuple(int(v * k) for v in color)


def icon():
    """256 px: the R on a floor line; an orange ray comes down from the top-right corner to the
    floor and bounces back up, fainter after the bounce."""
    S = 256 * SS
    k = SS / 4  # its line widths were set at 4x supersampling
    bg = Image.new("RGB", (S, S), INK)
    d = ImageDraw.Draw(bg)
    fy = int(S * 0.80)
    d.line([(int(S * 0.10), fy), (int(S * 0.90), fy)], fill=GRAPHITE, width=round(12 * k))
    d.text((int(S * 0.08), int(S * 0.80)), "R", font=font("sora-700", int(S * 0.78)), fill=PAPER, anchor="ls")
    hit = (int(S * 0.74), fy)
    ray = Image.new("RGB", (S, S))
    ImageDraw.Draw(ray).line([(int(S * 0.97), int(S * 0.03)), hit], fill=SIGNAL, width=round(32 * k))
    out_ray = Image.new("RGB", (S, S))
    ImageDraw.Draw(out_ray).line([hit, (int(S * 0.97), int(S * 0.50))], fill=scaled(SIGNAL, 0.55), width=round(20 * k))
    bg = ImageChops.add(bg, glow(ImageChops.add(ray, out_ray), 24 * k, 0.8))
    mask = Image.new("L", (S, S))
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, S - 1, S - 1), int(S * 0.14), fill=255)
    out = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    out.paste(bg, (0, 0), mask)
    return out.resize((256, 256), Image.LANCZOS)


def icon_sizes(icons):
    """The icon at the sizes Windows shows, on light and dark."""
    out = Image.new("RGB", (sum(SIZES) + 22 * len(SIZES) + 10, 2 * 270), (243, 243, 243))
    ImageDraw.Draw(out).rectangle((0, 270, out.width, out.height), fill=(32, 32, 32))
    for row in range(2):
        x = 10
        for s in SIZES:
            im = icons.resize((s, s), Image.LANCZOS)
            out.paste(im, (x, row * 270 + 7 + (256 - s) // 2), im)
            x += s + 22
    return out


def backdrop(W, H):
    """E4L1, the site's poster as it was when the banner was approved: the light beam standing in the wet floor, put right of the words."""
    im = Image.open(os.path.join(ROOT, "raze", "rtx_dev", "tools", "launcher_backdrop.jpg")).convert("RGB")
    k = W * 1.30 / im.width
    im = im.resize((round(im.width * k), round(im.height * k)), Image.LANCZOS)
    beam_x, floor_y = 0.315 * im.width, 0.58 * im.height  # where the beam meets the floor
    left = round(beam_x - W * 0.70)
    top = round(floor_y - H * 0.78)
    im = im.crop((left, top, left + W, top + H))
    arr = np.asarray(im).astype(np.float32) * 0.62
    x = np.linspace(0, 1, W)[None, :, None]
    t = np.clip((x - 0.44) / 0.24, 0, 1) ** 1.5  # ink under the words, the render beyond
    return arr * t + np.array(INK, np.float32) * (1 - t)


def banner():
    """The site's wordmark (assets/raze-rtx.svg: the ray between Raze and RTX) over E4L1."""
    W, H = BW * SS, BH * SS
    bg = Image.fromarray(backdrop(W, H).astype(np.uint8))
    d = ImageDraw.Draw(bg)
    size, x0, base = 66 * SS, 236 * SS, 92 * SS
    svg = open(os.path.join(ROOT, "raze", "rtx_dev", "site", "assets", "raze-rtx.svg")).read()
    at = [int(x) for x in re.findall(r'translate\((\d+)\)" fill="[^"]*" d="M', svg)]
    assert len(at) == 7, at
    k, left = size / 1000, x0 - 82 * size / 1000  # 82: the R's side bearing
    f = font("sora-700", size)
    for ch, x in zip("RazeRTX", at):
        d.text((left + x * k, base), ch, font=f, fill=PAPER, anchor="ls")
    rays = re.findall(r'<path fill="#E8552B" opacity="([\d.]+)" d="M([^Z]+)Z', svg)
    assert len(rays) == 2, rays
    for dim, pts in rays:
        d.polygon([(left + float(x) * k, base - float(y) * k) for x, y in (p.split() for p in pts.split("L"))],
                  fill=tuple(round(a * float(dim) + b * (1 - float(dim))) for a, b in zip(SIGNAL, INK)))
    d.text((x0, 124 * SS), "PATH-TRACED BUILD ENGINE", font=font("plex-mono-500", 15 * SS), fill=MUTED, anchor="ls")
    return bg.resize((BW * BSCALE, BH * BSCALE), Image.LANCZOS)


os.makedirs(OUT, exist_ok=True)
ic, bn = icon(), banner()
ic.save(os.path.join(OUT, "icon.png"))
icon_sizes(ic).save(os.path.join(OUT, "icon_sizes.png"))
bn.save(os.path.join(OUT, "banner.png"), optimize=True)
if "--install" in sys.argv:
    # the exe's icon (taskbar, window, shortcut) and the launcher's banner
    ic.save(os.path.join(ROOT, "raze", "source", "platform", "win32", "game_icon.ico"), sizes=[(s, s) for s in SIZES])
    bn.save(os.path.join(ROOT, "raze", "wadsrc", "static", "widgets", "banner.png"), optimize=True)
print("wrote", OUT)
