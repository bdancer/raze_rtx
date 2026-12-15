# Builds the engine's sky.pfm from an ordinary 360-degree photo panorama.
#
# There is no CC0 HDRI of New York or Los Angeles at night. Poly Haven and
# ambientCG - the two libraries that matter - between them hold night cities in
# Shanghai, Amsterdam, Paris, Cologne, Berlin and a dozen German towns, and
# nothing at all in the United States. Searching harder does not produce one.
#
# What does exist is freely licensed 360-degree PHOTOGRAPHY of those cities.
# A photo is not an HDRI: it is 8 bits, tone mapped, and its bright signs sit
# at 1.0 alongside the pavement instead of thousands of times above it. Used
# directly as a dome light it lights nothing, because nothing in it is bright.
#
# So the range is reconstructed. Pixels above a luminance threshold are pushed
# back up a curve - the assumption being that anything that survived the
# photographer's tone mapping at near-white was originally a light source, which
# for a night city is neon, windows and billboards, exactly the things that
# should illuminate the scene. It is an estimate, not a measurement, and it is
# the difference between a backdrop and a light.
#
# Usage:
#   uv run --with pillow,numpy tools/sky_from_panorama.py <image> [options]
#     --level E1L1 / --episode E1   write sky_<NAME>.pfm instead of sky.pfm
#     --top 45 --bottom -25         elevation the strip's edges map to
#     --rotate 90                   turn the panorama about the vertical axis
#     --boost 60                    how hard to push the bright pixels
#     --exposure 1.0                overall scale

import argparse
import sys
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
RTX_DIR = ROOT / "build" / "Release" / "rtx"
OUT_W, OUT_H = 4096, 2048
ZENITH_FACTOR = 0.06        # how dark straight up goes, relative to the skyline


def srgb_to_linear(c):
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def crop_borders(a, thresh=0.02):
    """Trims the black frame stitched panoramas carry.

    The edges are ragged rather than straight - the stitch leaves a torn
    boundary - so a row or column counts as border only when nearly all of it
    is black, and trimming stops at the first one that is not.
    """
    lum = a @ [0.2126, 0.7152, 0.0722]
    rows = (lum > thresh).mean(axis=1)
    cols = (lum > thresh).mean(axis=0)
    top = int(np.argmax(rows > 0.5))
    bot = len(rows) - int(np.argmax(rows[::-1] > 0.5))
    left = int(np.argmax(cols > 0.5))
    right = len(cols) - int(np.argmax(cols[::-1] > 0.5))
    return a[top:bot, left:right]


def reconstruct_hdr(lin, threshold, boost):
    """Pushes the brightest pixels back into a light-emitting range.

    Smooth, not a step: a hard threshold puts a visible edge around every sign
    and makes the emitters a different colour from their own glow. Everything
    below the threshold is left exactly alone, so the pavement and the sky stay
    where the photograph put them.
    """
    lum = lin @ [0.2126, 0.7152, 0.0722]
    t = np.clip((lum - threshold) / max(1e-6, 1.0 - threshold), 0.0, 1.0)
    gain = 1.0 + (boost - 1.0) * (t ** 3)          # cubic: only the very top lifts far
    return lin * gain[:, :, None]


def write_pfm(path, img):
    h, w, _ = img.shape
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as f:
        f.write(b"PF\n")
        f.write(b"%d %d\n" % (w, h))
        f.write(b"-1.0\n")                          # negative scale = little-endian
        f.write(np.ascontiguousarray(img[::-1], dtype="<f4").tobytes())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--level")
    ap.add_argument("--episode")
    ap.add_argument("--top", type=float, default=45.0)
    ap.add_argument("--bottom", type=float, default=-25.0)
    ap.add_argument("--rotate", type=float, default=0.0)
    ap.add_argument("--repeat", type=int, default=1,
                    help="tile the strip this many times around the horizon "
                         "(a skyline shot covers ~90 degrees, not 360)")
    ap.add_argument("--mirror", action="store_true",
                    help="flip alternate copies so the tiling has no seam")
    ap.add_argument("--boost", type=float, default=20.0)
    ap.add_argument("--threshold", type=float, default=0.25)
    ap.add_argument("--exposure", type=float, default=1.0)
    ap.add_argument("--preview")
    args = ap.parse_args()

    im = Image.open(args.image).convert("RGB")
    strip = np.asarray(im, dtype=np.float32) / 255.0
    print("panorama %dx%d" % (im.width, im.height))
    strip = crop_borders(strip)
    print("after border crop: %dx%d" % (strip.shape[1], strip.shape[0]))
    strip = srgb_to_linear(strip)
    strip = reconstruct_hdr(strip, args.threshold, args.boost)
    if args.exposure != 1.0:
        strip = strip * args.exposure
    sh, sw, _ = strip.shape

    if args.rotate:
        strip = np.roll(strip, int(round(args.rotate / 360.0 * sw)), axis=1)

    # Equirect: row 0 is the zenith, row H-1 the nadir.
    out = np.zeros((OUT_H, OUT_W, 3), dtype=np.float32)
    v = (np.arange(OUT_H) + 0.5) / OUT_H
    elevation = 90.0 - v * 180.0
    t = (args.top - elevation) / (args.top - args.bottom)      # 0 at strip top

    # A photograph of a skyline is not a 360-degree panorama - this one spans
    # about 90 degrees - so it is tiled around the horizon, which is exactly
    # what Build does with its own sky. Mirroring alternate copies makes the
    # joins invisible: the left edge of a flipped copy is the same pixels as
    # the right edge of the one before it, so there is no seam to find.
    if args.repeat > 1 and args.mirror:
        pair = np.concatenate([strip, strip[:, ::-1]], axis=1)
        reps = (args.repeat + 1) // 2
        strip = np.concatenate([pair] * reps, axis=1)[:, :sw * args.repeat]
        sw = strip.shape[1]
    elif args.repeat > 1:
        strip = np.concatenate([strip] * args.repeat, axis=1)
        sw = strip.shape[1]

    u = (np.arange(OUT_W) + 0.5) / OUT_W
    sx = u * sw - 0.5
    x0 = np.floor(sx).astype(np.int32)
    fx = (sx - x0)[:, None].astype(np.float32)
    x0 %= sw
    x1 = (x0 + 1) % sw

    inside = (t >= 0) & (t < 1)
    sy = np.clip((t * sh).astype(np.int32), 0, sh - 1)
    for y in np.nonzero(inside)[0]:
        row = strip[sy[y]]
        out[y] = row[x0] * (1.0 - fx) + row[x1] * fx

    # Above and below the strip there is no photograph, so it is extended.
    #
    # Each column carries its own colour outward, blurred by an amount that
    # grows with distance - carrying it straight up is wrong on a sphere, where
    # every column meets at the pole, and turns a row of lit windows into
    # bright lines radiating from the point overhead.
    # The extension is built from CLAMPED pixels, and from a band of rows
    # rather than the single edge row.
    #
    # Carrying the boosted image upward put the billboards into the sky: they
    # had just been multiplied by up to 60x, so smearing that row overhead
    # produced a brilliant white band across the top of the dome, far brighter
    # than the city under it. A light source belongs where it is, not spread
    # across the sky, so the values are clipped back to 1.0 first. Averaging a
    # band of rows also avoids the ragged stitched edge, where the outermost
    # row is partly black and leaves dark wedges.
    edge = max(1, strip.shape[0] // 20)
    top_src = np.clip(strip[:edge].mean(axis=0), 0.0, 1.0)
    bot_src = np.clip(strip[-edge:].mean(axis=0), 0.0, 1.0)
    top_row = top_src[x0] * (1.0 - fx) + top_src[x1] * fx
    bot_row = bot_src[x0] * (1.0 - fx) + bot_src[x1] * fx
    top_avg, bot_avg = top_src.mean(axis=0), bot_src.mean(axis=0)

    def blurred(row, frac, flat):
        if frac <= 0.0:
            return row
        width = int(max(1, round(frac * OUT_W)))
        if width >= OUT_W:
            return np.broadcast_to(flat, row.shape)
        # The window is CENTRED on each column, not started at it.
        #
        # A forward window [i, i+width) shifts the result left by half its
        # width, and the width grows with height - so every row was displaced a
        # little further than the one below it and the extension came out as
        # diagonal streaks fanning across the sky. Offsetting the start by half
        # the width keeps each column over itself.
        idx = (np.arange(OUT_W) - width // 2) % OUT_W
        for _ in range(3):                          # three box passes ~ a Gaussian
            pad = np.concatenate([row, row], axis=0)
            c = np.cumsum(pad, axis=0)
            c = np.concatenate([np.zeros((1, 3), dtype=c.dtype), c], axis=0)
            row = (c[idx + width] - c[idx]) / width
        return row

    above = np.nonzero(t < 0)[0]
    for y in above:
        frac = float(-t[y]) / max(1e-6, float(-t[above].min()))   # 0 at strip, 1 at zenith
        # Falls off fast: a night sky is dark a little way above the roofline.
        fade = ZENITH_FACTOR + (1.0 - ZENITH_FACTOR) * (1.0 - frac) ** 4
        out[y] = blurred(top_row, frac * 0.6, top_avg) * fade

    below = np.nonzero(t >= 1)[0]
    for y in below:
        frac = (float(t[y]) - 1.0) / max(1e-6, float(t[below].max()) - 1.0)
        out[y] = blurred(bot_row, frac * 0.6, bot_avg) * (1.0 - frac) ** 3

    if args.level:
        dst = RTX_DIR / ("sky_%s.pfm" % args.level)
    elif args.episode:
        dst = RTX_DIR / ("sky_%s.pfm" % args.episode)
    else:
        dst = RTX_DIR / "sky.pfm"
    write_pfm(dst, out)
    print("wrote %s (%.1f MB), range %.4f .. %.1f, mean %.3f"
          % (dst, dst.stat().st_size / 1e6, out.min(), out.max(), out.mean()))

    if args.preview:
        tm = (out / (1.0 + out)) ** (1 / 2.2)
        Image.fromarray((np.clip(tm, 0, 1) * 255).astype(np.uint8)).resize((1400, 700)).save(args.preview)
        print("preview -> %s" % args.preview)
    return 0


if __name__ == "__main__":
    sys.exit(main())
