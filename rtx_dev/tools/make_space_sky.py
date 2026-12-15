# Generates a starfield sky for the levels set in space.
#
# Episode 2 is Lunar Apocalypse, and every photographed HDRI is wrong for it:
# they are all taken standing on the Earth, so they come with a horizon, a
# ground, and an atmosphere lit by a sun that is somewhere below it. Poly
# Haven's night skies are a desert with the Milky Way over it; ambientCG's are
# closer but ship as EXR. Looking up on the moon gives black sky and stars.
#
# So this is generated rather than sourced. It is also the physically honest
# answer: a starfield emits almost nothing, so a level in space ends up lit by
# its own lamps, which is correct. A city dome light was quietly filling those
# rooms with light that has no business being there.
#
# Usage:
#   uv run --with numpy,pillow tools/make_space_sky.py --episode E2
#     --stars 9000     how many
#     --milkyway 0.35  brightness of the galactic band (0 = none)
#     --seed 7         same seed, same sky

import argparse
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
RTX_DIR = ROOT / "build" / "Release" / "rtx"
OUT_W, OUT_H = 4096, 2048


def write_pfm(path, img):
    h, w, _ = img.shape
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as f:
        f.write(b"PF\n")
        f.write(b"%d %d\n" % (w, h))
        f.write(b"-1.0\n")
        f.write(np.ascontiguousarray(img[::-1], dtype="<f4").tobytes())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--level")
    ap.add_argument("--episode")
    ap.add_argument("--stars", type=int, default=9000)
    ap.add_argument("--milkyway", type=float, default=0.06)
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--ambient", type=float, default=0.0015,
                    help="faint floor so surfaces facing 'up' are not absolutely black")
    ap.add_argument("--preview")
    args = ap.parse_args()

    rng = np.random.default_rng(args.seed)
    out = np.full((OUT_H, OUT_W, 3), args.ambient, dtype=np.float32)

    # Latitude for every row, and the sin that goes with it. Stars have to be
    # placed with density proportional to cos(latitude), or the equirect
    # projection - which stretches the poles across the full width - piles them
    # up overhead and leaves the horizon empty.
    v = (np.arange(OUT_H) + 0.5) / OUT_H
    lat = (0.5 - v) * np.pi                        # +pi/2 zenith .. -pi/2 nadir

    if args.milkyway > 0:
        # A broad band of unresolved light on a great circle, tilted off the
        # horizon. Two overlaid gaussians of different widths: the galaxy has a
        # bright narrow core inside a much wider faint halo, and one gaussian
        # alone reads as a painted stripe.
        u = (np.arange(OUT_W) + 0.5) / OUT_W
        tilt = np.radians(32.0)
        phase = np.sin(u * 2 * np.pi) * tilt       # the band's latitude at each longitude
        d = lat[:, None] - phase[None, :]
        band = (np.exp(-(d / 0.055) ** 2) * 0.7 + np.exp(-(d / 0.20) ** 2) * 0.3)
        # Mottled, not smooth: real structure is clumpy dust and star clouds.
        # Smoothed, not nearest-repeated: blowing up a small random grid by
        # pixel repetition leaves visible 8x8 blocks all through the band.
        small = rng.random((OUT_H // 32, OUT_W // 32)).astype(np.float32)
        k = np.array([0.25, 0.5, 0.25], dtype=np.float32)
        for _ in range(2):                          # separable blur on the small grid
            small = np.apply_along_axis(lambda m: np.convolve(m, k, "same"), 0, small)
            small = np.apply_along_axis(lambda m: np.convolve(m, k, "same"), 1, small)
        ys = np.linspace(0, small.shape[0] - 1, OUT_H)
        xs = np.linspace(0, small.shape[1] - 1, OUT_W)
        noise = small[np.round(ys).astype(int)[:, None], np.round(xs).astype(int)[None, :]]
        noise = 0.55 + 0.9 * (noise / max(noise.max(), 1e-6))
        tint = np.array([0.85, 0.88, 1.0], dtype=np.float32)
        out += (band * noise * args.milkyway)[:, :, None] * tint

    # Stars. Brightness follows a steep power law - a few bright ones, very
    # many faint - which is what makes a sky read as a sky rather than as
    # scattered dots of equal size.
    n = args.stars
    star_v = np.arccos(rng.uniform(-1.0, 1.0, n)) / np.pi      # uniform on the sphere
    y = np.clip((star_v * OUT_H).astype(np.int32), 0, OUT_H - 1)
    x = (rng.random(n) * OUT_W).astype(np.int32)
    mag = rng.random(n) ** 6                                    # steep: mostly faint
    bright = 0.02 + mag * 60.0
    # Colour by temperature, loosely: most stars white, some blue, some orange.
    t = rng.random(n)
    col = np.stack([
        np.where(t < 0.25, 1.0, np.where(t < 0.75, 1.0, 0.75)),
        np.where(t < 0.25, 0.80, np.where(t < 0.75, 0.97, 0.85)),
        np.where(t < 0.25, 0.65, np.where(t < 0.75, 1.0, 1.0)),
    ], axis=1).astype(np.float32)
    np.add.at(out, (y, x), col * bright[:, None])

    # The brightest few get a one-pixel halo so they survive the denoiser and
    # do not scintillate as isolated single pixels under a moving camera.
    big = np.nonzero(bright > 20.0)[0]
    for i in big:
        yy, xx = y[i], x[i]
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                if dy == 0 and dx == 0:
                    continue
                out[(yy + dy) % OUT_H, (xx + dx) % OUT_W] += col[i] * bright[i] * 0.12

    if args.level:
        dst = RTX_DIR / ("sky_%s.pfm" % args.level)
    elif args.episode:
        dst = RTX_DIR / ("sky_%s.pfm" % args.episode)
    else:
        dst = RTX_DIR / "sky.pfm"
    write_pfm(dst, out)
    print("wrote %s (%.1f MB): %d stars, milky way %.2f, mean %.5f, max %.1f"
          % (dst, dst.stat().st_size / 1e6, args.stars, args.milkyway, out.mean(), out.max()))

    if args.preview:
        from PIL import Image
        tm = (out * 6.0 / (1.0 + out * 6.0)) ** (1 / 2.2)
        Image.fromarray((np.clip(tm, 0, 1) * 255).astype(np.uint8)).resize((1400, 700)).save(args.preview)
        print("preview -> %s" % args.preview)
    return 0


if __name__ == "__main__":
    sys.exit(main())
