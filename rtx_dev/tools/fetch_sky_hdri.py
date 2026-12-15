# Fetches a real HDRI sky from Poly Haven and writes it as the engine's sky.pfm.
#
# The sky shipped before this was Duke's own parallax tile, upscaled: one small
# low-resolution texture repeated around the horizon. It reads as a smear of
# windows because that is all it ever was - there is no more detail in it to
# recover, whatever the upscaler does.
#
# Poly Haven's HDRIs are CC0, genuinely high dynamic range (the bright windows
# carry values well above 1.0, which is what makes them light the scene rather
# than just look bright), and already equirectangular.
#
# Usage:
#   uv run --with numpy tools/fetch_sky_hdri.py --list
#   uv run --with numpy tools/fetch_sky_hdri.py shanghai_bund
#   uv run --with numpy tools/fetch_sky_hdri.py shanghai_bund --level E1L1
#   uv run --with numpy tools/fetch_sky_hdri.py rooftop_night --episode E2 --rotate 90
#
# --level/--episode write sky_<NAME>.pfm, which the engine prefers over the
# shared sky.pfm - the point being that a rooftop in LA and a level in space do
# not want the same sky. The engine looks for, in order:
#   rtx/sky_E1L1.pfm  ->  rtx/sky_E1.pfm  ->  rtx/sky.pfm

import argparse
import json
import struct
import sys
import urllib.request
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
RTX_DIR = ROOT / "build" / "Release" / "rtx"
API = "https://api.polyhaven.com"
ACG = "https://ambientcg.com"


def get(url, binary=False):
    req = urllib.request.Request(url, headers={"User-Agent": "raze-rtx/1.0"})
    with urllib.request.urlopen(req, timeout=120) as r:
        data = r.read()
    return data if binary else json.loads(data)


def fetch_ambientcg(asset, res):
    """ambientCG ships a zip; the Radiance file inside it is what we want.

    Their library is the one with pure star fields and galaxies - sky and
    nothing else - which is what a level set in space needs. Poly Haven's night
    skies are all photographed from the ground and come with a horizon, trees
    and a farmhouse in them.
    """
    import csv, io as _io, zipfile
    url = "%s/api/v2/downloads_csv?id=%s&type=HDRI" % (ACG, asset)
    rows = list(csv.DictReader(_io.StringIO(get(url, binary=True).decode("utf-8"))))
    want = [r for r in rows if r["downloadAttribute"] == res]
    if not want:
        have = sorted({r["downloadAttribute"] for r in rows})
        raise SystemExit("no %s for %s; have: %s" % (res, asset, ", ".join(have)))
    print("downloading %s %s (%.1f MB)" % (asset, res, int(want[0]["size"]) / 1e6))
    zf = zipfile.ZipFile(_io.BytesIO(get(want[0]["downloadLink"], binary=True)))
    names = [n for n in zf.namelist() if n.lower().endswith(".hdr")]
    if not names:
        raise SystemExit("no Radiance .hdr inside %s (has: %s)"
                         % (asset, ", ".join(zf.namelist()[:6])))
    return zf.read(names[0])


def list_night_skies():
    assets = get(API + "/assets?t=hdris")
    rows = []
    for name, a in assets.items():
        cats = a.get("categories", [])
        if "night" not in cats:
            continue
        if not ({"urban", "skies"} & set(cats)):
            continue
        rows.append((name, ",".join(a.get("tags", [])[:6])))
    for name, tags in sorted(rows):
        print("  %-28s %s" % (name, tags))


def read_radiance(data):
    """Decodes a Radiance .hdr (RGBE) into a float32 HxWx3 array, top row first.

    Written out rather than pulled from a library: the readers that handle this
    format want FreeImage or OpenEXR binaries alongside them, and the format is
    a header, a resolution line and run-length encoded scanlines.
    """
    pos = data.index(b"\n\n") + 2 if b"\n\n" in data else 0
    # The resolution line follows the blank line that ends the header.
    end = data.index(b"\n", pos)
    res = data[pos:end].decode("ascii").split()
    pos = end + 1
    if len(res) != 4 or res[0] != "-Y" or res[2] != "+X":
        raise ValueError("unsupported Radiance orientation %r" % (res,))
    h, w = int(res[1]), int(res[3])

    rgbe = np.zeros((h, w, 4), dtype=np.uint8)
    buf = memoryview(data)
    for y in range(h):
        if w < 8 or w > 0x7FFF or not (buf[pos] == 2 and buf[pos + 1] == 2
                                       and (buf[pos + 2] << 8 | buf[pos + 3]) == w):
            # Flat scanline: four bytes a pixel, no runs.
            flat = np.frombuffer(data, dtype=np.uint8, count=w * 4, offset=pos)
            rgbe[y] = flat.reshape(w, 4)
            pos += w * 4
            continue
        pos += 4
        for c in range(4):
            x = 0
            while x < w:
                n = buf[pos]
                pos += 1
                if n > 128:                      # a run of one repeated byte
                    rgbe[y, x:x + (n - 128), c] = buf[pos]
                    pos += 1
                    x += n - 128
                else:                            # n literal bytes
                    rgbe[y, x:x + n, c] = np.frombuffer(data, dtype=np.uint8,
                                                        count=n, offset=pos)
                    pos += n
                    x += n

    e = rgbe[:, :, 3].astype(np.int32)
    scale = np.where(e == 0, 0.0, np.ldexp(1.0, e - 136)).astype(np.float32)
    out = rgbe[:, :, :3].astype(np.float32) + 0.5
    return out * scale[:, :, None]


def write_pfm(path, img):
    """Writes float RGB as a little-endian PFM, rows bottom-to-top.

    That row order is the format's, and the engine's loader flips it back on
    read - so the array handed in here is top row first, like every other image.
    """
    h, w, _ = img.shape
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as f:
        f.write(b"PF\n")
        f.write(b"%d %d\n" % (w, h))
        f.write(b"-1.0\n")                       # negative scale = little-endian
        f.write(np.ascontiguousarray(img[::-1], dtype="<f4").tobytes())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("asset", nargs="?", help="Poly Haven HDRI name, e.g. shanghai_bund")
    ap.add_argument("--list", action="store_true", help="list night skies and exit")
    ap.add_argument("--res", default="4k", help="4k (default), 8k, 2k, 1k")
    ap.add_argument("--source", default="polyhaven", choices=("polyhaven", "ambientcg"),
                    help="ambientcg has the pure star fields; polyhaven the photographed skies")
    ap.add_argument("--level", help="write sky_<LEVEL>.pfm (e.g. E1L1)")
    ap.add_argument("--episode", help="write sky_<EPISODE>.pfm (e.g. E1)")
    ap.add_argument("--rotate", type=float, default=0.0,
                    help="turn the sky this many degrees about the vertical axis")
    ap.add_argument("--exposure", type=float, default=1.0,
                    help="multiply the whole map; the engine's d3d12_rt_sky also scales it")
    args = ap.parse_args()

    if args.list or not args.asset:
        list_night_skies()
        return 0

    if args.source == "ambientcg":
        img = read_radiance(fetch_ambientcg(args.asset, args.res.upper()))
        print("decoded %dx%d, luminance mean %.4f max %.1f"
              % (img.shape[1], img.shape[0], img.mean(), img.max()))
        if args.rotate:
            img = np.roll(img, int(round(args.rotate / 360.0 * img.shape[1])), axis=1)
        if args.exposure != 1.0:
            img = img * args.exposure
        if args.level:
            out = RTX_DIR / ("sky_%s.pfm" % args.level)
        elif args.episode:
            out = RTX_DIR / ("sky_%s.pfm" % args.episode)
        else:
            out = RTX_DIR / "sky.pfm"
        write_pfm(out, img)
        print("wrote %s (%.1f MB)" % (out, out.stat().st_size / 1e6))
        print("credit: %s, ambientCG, CC0" % args.asset)
        return 0

    files = get("%s/files/%s" % (API, args.asset))
    hdri = files.get("hdri", {})
    if args.res not in hdri:
        print("no %s for %s; have: %s" % (args.res, args.asset, ", ".join(sorted(hdri))))
        return 1
    entry = hdri[args.res].get("hdr") or hdri[args.res].get("exr")
    if not entry or not entry.get("url", "").endswith(".hdr"):
        print("no Radiance .hdr at %s for %s" % (args.res, args.asset))
        return 1

    print("downloading %s %s (%.1f MB)" % (args.asset, args.res, entry["size"] / 1e6))
    img = read_radiance(get(entry["url"], binary=True))
    print("decoded %dx%d, luminance mean %.3f max %.1f"
          % (img.shape[1], img.shape[0], img.mean(), img.max()))

    if args.rotate:
        img = np.roll(img, int(round(args.rotate / 360.0 * img.shape[1])), axis=1)
    if args.exposure != 1.0:
        img = img * args.exposure

    if args.level:
        out = RTX_DIR / ("sky_%s.pfm" % args.level)
    elif args.episode:
        out = RTX_DIR / ("sky_%s.pfm" % args.episode)
    else:
        out = RTX_DIR / "sky.pfm"
    write_pfm(out, img)
    print("wrote %s (%.1f MB)" % (out, out.stat().st_size / 1e6))
    print("credit: %s, Poly Haven, CC0" % args.asset)
    return 0


if __name__ == "__main__":
    sys.exit(main())
