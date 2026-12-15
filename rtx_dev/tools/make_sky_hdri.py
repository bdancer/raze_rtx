# Bakes an equirect HDRI environment map from a Raze RTX sky dump.
#
# Input:  build/Release/rtx/sky_dump.ppm   (dump with: raze +d3d12_rt_dumpsky 1)
# Output: build/Release/rtx/sky.pfm        (equirect float RGB, loaded by the engine)
#         build/Release/rtx/sky_preview.png
#
# Pipeline: upscale (lanczos + unsharp) -> linearize -> place the 360-degree
# sky strip into an equirect band -> extend zenith/nadir -> boost bright
# emitters (city windows) into HDR range.
#
# Run: uv run --with pillow,numpy tools/make_sky_hdri.py

import struct
import subprocess
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageFilter

ROOT = Path(__file__).resolve().parents[2]  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
RTX_DIR = ROOT / "build" / "Release" / "rtx"
SRC = RTX_DIR / "sky_dump.ppm"
OUT_PFM = RTX_DIR / "sky.pfm"
OUT_PREVIEW = RTX_DIR / "sky_preview.png"

OUT_W, OUT_H = 4096, 2048
UPSCALE = 4
STRIP_TOP_ELEVATION = 55.0      # degrees above horizon covered by the strip's top edge
STRIP_BOTTOM_ELEVATION = -25.0  # degrees below horizon covered by the strip's bottom edge
EMISSIVE_THRESHOLD = 0.30       # linear luminance above which pixels count as emitters
EMISSIVE_BOOST = 12.0           # HDR multiplier for the brightest emitters

# Build's parallax sky is ONE tile repeated around the horizon - it is not a
# 360-degree panorama. Mapping a single tile across the full circle stretches
# it horizontally (windows come out as wide smears). Repeating it the same
# way the engine does keeps pixels angularly square:
#   vertical   : tile_h px over (TOP - BOTTOM) degrees
#   horizontal : tile_w px over 360/REPEATS degrees
SKY_REPEATS = 4

# How dark the zenith goes relative to the top of the sky strip. This is a
# night city: overhead should be close to black, not the average colour of the
# lit clouds at the horizon.
ZENITH_FACTOR = 0.06


def srgb_to_linear(c):
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def main():
    if not SRC.exists():
        print(f"missing {SRC} - run: raze +d3d12_rt_dumpsky 1 first")
        return 1

    img = Image.open(SRC).convert("RGB")
    print(f"sky strip: {img.width}x{img.height}")

    # AI upscale via Real-ESRGAN when available; lanczos otherwise.
    esrgan = ROOT / "rtx_dev" / "tools" / "realesrgan" / "realesrgan-ncnn-vulkan.exe"
    if esrgan.exists():
        src_png = RTX_DIR / "sky_dump_in.png"
        dst_png = RTX_DIR / "sky_dump_4x.png"
        img.save(src_png)
        print("upscaling with Real-ESRGAN (x4)...")
        subprocess.run([str(esrgan), "-i", str(src_png), "-o", str(dst_png), "-n", "realesrgan-x4plus"],
                       check=True, cwd=esrgan.parent, capture_output=True)
        img = Image.open(dst_png).convert("RGB")
        print(f"upscaled: {img.width}x{img.height}")
    else:
        img = img.resize((img.width * UPSCALE, img.height * UPSCALE), Image.LANCZOS)
        img = img.filter(ImageFilter.UnsharpMask(radius=2, percent=60, threshold=2))

    strip = np.asarray(img, dtype=np.float32) / 255.0
    strip = srgb_to_linear(strip)
    sh, sw, _ = strip.shape

    px_per_deg_v = sh / (STRIP_TOP_ELEVATION - STRIP_BOTTOM_ELEVATION)
    px_per_deg_h = sw / (360.0 / SKY_REPEATS)
    print(f"angular resolution: {px_per_deg_h:.1f} px/deg horizontal, "
          f"{px_per_deg_v:.1f} px/deg vertical  (aspect {px_per_deg_h/px_per_deg_v:.2f}, "
          f"1.00 = undistorted)")

    # equirect: row 0 = zenith (v=0), row H-1 = nadir (v=1)
    out = np.zeros((OUT_H, OUT_W, 3), dtype=np.float32)

    v = (np.arange(OUT_H) + 0.5) / OUT_H
    elevation = 90.0 - v * 180.0                      # +90 zenith .. -90 nadir
    strip_t = (STRIP_TOP_ELEVATION - elevation) / (STRIP_TOP_ELEVATION - STRIP_BOTTOM_ELEVATION)

    # horizontal source coordinate, tiled and bilinearly filtered (nearest
    # sampling here shows up as blocky column banding on the windows)
    u = (np.arange(OUT_W) + 0.5) / OUT_W
    sx = u * SKY_REPEATS * sw - 0.5
    x0 = np.floor(sx).astype(np.int32)
    fx = (sx - x0)[:, None].astype(np.float32)
    x0 %= sw
    x1 = (x0 + 1) % sw

    top_color = strip[0].mean(axis=0)                 # average of the strip's top row
    bottom_color = strip[-1].mean(axis=0)

    # Above the strip, carry the strip's own top row upward per column and fade
    # it smoothly into a dark night zenith. Filling with one averaged colour
    # instead produces a flat disc overhead with a hard rim where the strip
    # starts - very obvious when looking straight up.
    zenith_color = top_color * ZENITH_FACTOR
    top_row = strip[0, x0, :] * (1.0 - fx) + strip[0, x1, :] * fx

    # Blurring the row before carrying it up, by an amount that grows with
    # height, is what stops the sky above the skyline turning into streaks.
    #
    # Carrying each column's own colour straight up looks reasonable on a flat
    # map and is wrong on a sphere: every column meets at the zenith, so a row
    # that still varies across u becomes a set of lines radiating out of the
    # point overhead. The top of this strip is a row of lit windows, so the
    # lines were bright yellow and very obvious when looking up. Widening the
    # blur with elevation lets the horizon glow survive near the skyline and
    # converge to one flat colour at the pole, which is what a real sky does.
    def blurred_row(frac):
        """top_row smoothed circularly; frac 0 = untouched, 1 = flat."""
        if frac <= 0.0:
            return top_row
        width = int(max(1, round(frac * OUT_W)))
        if width >= OUT_W:
            return top_color
        # Three circular box passes, which is a close enough Gaussian. One box
        # pass has a hard-edged kernel, and at intermediate widths that showed
        # up as scalloped lobes around the edge of the smoothed region - traded
        # one artifact for another.
        row = top_row
        idx = np.arange(OUT_W)
        for _ in range(3):
            pad = np.concatenate([row, row], axis=0)
            c = np.cumsum(pad, axis=0)
            c = np.concatenate([np.zeros((1, 3), dtype=c.dtype), c], axis=0)
            row = (c[idx + width] - c[idx]) / width
        return row

    for y in range(OUT_H):
        t = strip_t[y]
        if t < 0.0:
            # 0 at the top of the strip, 1 at the zenith.
            #
            # The span is the angular gap between them, expressed in the same
            # units as t - which the strip's own elevation range defines. It
            # used to be TOP/(90-TOP), which is that ratio upside down: the
            # fade then reached only 0.19 at the pole, so 81% of each column's
            # own colour survived all the way up. Every column converges on the
            # same point at the zenith, so that showed up as bright lines
            # radiating out of a single spot overhead.
            span = (90.0 - STRIP_TOP_ELEVATION) / (STRIP_TOP_ELEVATION - STRIP_BOTTOM_ELEVATION)
            fade = min(1.0, -t / max(span, 1e-3))
            # Rises fast, rather than smoothstep's slow start. A smoothstep
            # over this range leaves the sky still at 94% of the skyline's own
            # brightness five degrees above it, which reads as a lit dome
            # hanging over the level instead of a night sky. Real sky falls off
            # quickly above the horizon glow.
            fade = fade ** 0.45
            # Blur well ahead of the fade: the columns have to have merged
            # before they reach the point where they all meet.
            row = blurred_row(min(1.0, fade * 1.15))
            out[y, :, :] = row * (1.0 - fade) + zenith_color * fade
        elif t > 1.0:
            # below the strip: fade the bottom edge toward black ground
            fade = min(1.0, (t - 1.0) * 2.0)
            out[y, :, :] = bottom_color * (1.0 - fade) * 0.5
        else:
            sy = t * sh - 0.5
            y0 = int(np.floor(sy))
            fy = np.float32(sy - y0)
            y0 = min(max(y0, 0), sh - 1)
            y1 = min(y0 + 1, sh - 1)
            row0 = strip[y0, x0, :] * (1.0 - fx) + strip[y0, x1, :] * fx
            row1 = strip[y1, x0, :] * (1.0 - fx) + strip[y1, x1, :] * fx
            out[y, :, :] = row0 * (1.0 - fy) + row1 * fy

    # HDR enhancement: push bright emitters (lit windows, signs) well above 1.
    lum = out @ np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
    t = np.clip((lum - EMISSIVE_THRESHOLD) / (1.0 - EMISSIVE_THRESHOLD), 0.0, 1.0)
    t = t * t * (3.0 - 2.0 * t)                       # smoothstep
    gain = 1.0 + t * (EMISSIVE_BOOST - 1.0)
    out *= gain[..., None]

    # PFM (color, little-endian, rows bottom-to-top)
    RTX_DIR.mkdir(parents=True, exist_ok=True)
    with open(OUT_PFM, "wb") as f:
        f.write(f"PF\n{OUT_W} {OUT_H}\n-1.0\n".encode("ascii"))
        f.write(np.flipud(out).astype("<f4").tobytes())
    print(f"wrote {OUT_PFM} ({OUT_W}x{OUT_H})")

    preview = out / (1.0 + out)                       # reinhard for the preview
    preview = (np.clip(preview, 0, 1) ** (1 / 2.2) * 255).astype(np.uint8)
    Image.fromarray(preview).resize((1536, 768), Image.LANCZOS).save(OUT_PREVIEW)
    print(f"wrote {OUT_PREVIEW}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
