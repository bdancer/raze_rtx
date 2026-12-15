"""Scans every High Resolution Pack texture and proposes an emission texture for
each one that looks like it has lights on it: which pixels give off light, and
in what colour.

    uv run --no-project --with pillow,numpy,scipy tools/emission_scan.py [--limit N]

Writes, without touching anything the game already uses:
  build/Release/rtx/emission_proposals/<name>.png   full-size proposed emission textures
  build/Release/rtx/emission_proposals/proposals.json
  selftest_out/emission_scan/index.html              a page to review them (thumbnails)

A proposal becomes live when its PNG is copied to build/Release/rtx/emission/
(same file name; the renderer loads that folder). File names follow the
renderer's canonical material names: tile 4300 is "#04300", stored as 04300.png.

How a texture is judged:
  - the pack's own glow map, when it has one, is the answer (the artist drew it);
  - otherwise a light is a BRIGHT PATCH ON A DARKER TEXTURE: pixels well above
    the texture's own median brightness, or strongly coloured and bright
    (a blue strip, a red sign), covering only a small part of it. A texture
    that is bright all over is a pale wall, not a light, and is skipped.
"""
import argparse
import concurrent.futures as cf
import html
import io
import json
import os
import re
import sys
import zipfile

import numpy as np
from PIL import Image
from scipy import ndimage

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
HRP = os.path.join(ROOT, "gamedata", "hrp", "duke3d_hrp-r750.zip")
RTX = os.path.join(ROOT, "build", "Release", "rtx")
PROPOSALS = os.path.join(RTX, "emission_proposals")
LIVE = os.path.join(RTX, "emission")
PAGE = os.path.join(ROOT, "selftest_out", "emission_scan")

# The def files the game reads for the polymer edition (duke3d_hrp.def includes
# the polymer chain); the polymost/megaton variants are alternatives to these.
DEFS = r"highres/textures\.def|highres/sprites/[a-z_]+\.def"
SKIP_DEFS = ("_polymost", "_megaton")


def file_name(material):
    """The renderer's file name for a canonical material name."""
    return re.sub(r"[^A-Za-z0-9_.-]", "_", material.lstrip("#")) + ".png"


def parse_defs(z):
    """tile -> {"file": diffuse, "glow": glow map or None, "def": which file}."""
    out = {}
    for name in z.namelist():
        if not re.fullmatch(DEFS, name) or any(s in name for s in SKIP_DEFS):
            continue
        text = z.read(name).decode("latin1")
        text = re.sub(r"//[^\n]*", "", text)
        for m in re.finditer(r"\btexture\s+(\d+)\s*\{", text):
            # the block: matching braces from here
            i, depth = m.end(), 1
            while depth and i < len(text):
                depth += {"{": 1, "}": -1}.get(text[i], 0)
                i += 1
            block = text[m.end():i]
            pal0 = re.search(r"\bpal\s+0\s*\{[^}]*?\bfile\s+\"([^\"]+)\"", block)
            if not pal0:
                continue
            glow = re.search(r"\bglow\s*\{[^}]*?\bfile\s+\"([^\"]+)\"", block)
            out[int(m.group(1))] = {"file": pal0.group(1), "glow": glow.group(1) if glow else None, "def": name}
    return out


def overrides():
    """Texture-wide emissive settings already in rtx/materials.txt: name -> scale."""
    res = {}
    path = os.path.join(RTX, "materials.txt")
    if os.path.exists(path):
        for line in open(path, encoding="utf-8", errors="replace"):
            m = re.match(r'emissive "(#\d+)" ([0-9.eE+-]+)', line)
            if m:
                res[m.group(1)] = float(m.group(2))
    return res


def used_in_maps():
    """Tiles the exported level geometry uses (rtx/map.json is the last level played)."""
    used = {}
    for path in [os.path.join(RTX, "map.json"), os.path.join(ROOT, "selftest_out", "showcase", "E4L1_map.json")]:
        if not os.path.exists(path):
            continue
        d = json.load(open(path))
        names = set()
        for w in d.get("walls", []):
            names.update([w.get("tex"), w.get("overtex")])
        for s in d.get("sectors", []):
            names.update([s.get("floortex"), s.get("ceiltex")])
        for n in names:
            if n:
                used.setdefault(n, set()).add(d.get("map", "?"))
    return used


def detect(rgb, alpha):
    """Proposed emission (float RGB, 0..1) and the facts behind it, or None."""
    lum = rgb @ np.array([0.2126, 0.7152, 0.0722])
    mx, mn = rgb.max(axis=2), rgb.min(axis=2)
    sat = np.where(mx > 1e-4, (mx - mn) / np.maximum(mx, 1e-4), 0)
    solid = alpha > 0.5
    if solid.sum() < 64:
        return None
    med = float(np.median(lum[solid]))
    # bright against its own texture, or a saturated bright colour (lamps are coloured)
    t_lum = max(0.72, med + 0.30)
    strength = np.clip((lum - t_lum) / max(0.98 - t_lum, 0.02), 0, 1)
    coloured = np.clip((mx - max(0.80, med + 0.35)) / 0.15, 0, 1) * np.clip((sat - 0.45) / 0.25, 0, 1)
    m = np.maximum(strength, coloured) * solid
    m = m * m * (3 - 2 * m)
    strong = m > 0.5
    frac = float(strong.sum()) / float(solid.sum())
    if strong.sum() < 6 or frac < 0.0003:
        return None
    if frac > 0.30:
        return {"reject": "bright all over (%.0f%%): a pale surface, not a light" % (frac * 100)}
    labels, nblobs = ndimage.label(strong)
    sizes = np.bincount(labels.ravel())[1:]
    big = int((sizes >= 4).sum())
    contrast = float(lum[strong].mean() - med)
    colour = float(sat[strong].mean())
    # confidence: high contrast, a few distinct patches, some colour
    conf = np.clip(contrast / 0.6, 0, 1) * 0.6 + np.clip(colour, 0, 1) * 0.25 + (0.15 if 1 <= big <= 24 else 0.0)
    if frac > 0.15:
        conf *= 0.6
    emission = rgb * m[..., None]
    return {"emission": emission, "coverage": frac, "patches": big, "contrast": contrast,
            "colour": colour, "confidence": float(conf), "median": med}


def load(z, path):
    with z.open(path) as f:
        im = Image.open(io.BytesIO(f.read()))
        im.load()
    return im.convert("RGBA")


def analyse(args):
    tile, entry = args
    z = zipfile.ZipFile(HRP)
    material = "#%05d" % tile
    name = file_name(material)
    try:
        diffuse = load(z, entry["file"])
    except Exception as e:
        return {"material": material, "tile": tile, "error": str(e)}
    w, h = diffuse.size
    rec = {"material": material, "tile": tile, "file": name, "diffuse": entry["file"], "size": [w, h],
           "def": entry["def"]}
    small = diffuse.copy()
    small.thumbnail((512, 512))
    arr = np.asarray(small, dtype=np.float32) / 255.0
    if entry["glow"]:
        try:
            glow = load(z, entry["glow"])
        except Exception:
            glow = None
        if glow is not None:
            # The pack's glow maps keep their mask in alpha: white everywhere,
            # transparent except where it glows. Emission = colour x alpha.
            g = np.asarray(glow, dtype=np.float32) / 255.0
            em = g[..., :3] * g[..., 3:4]
            lit = em.max(axis=2) > 0.1
            rec.update(source="pack glow map", glow=entry["glow"], confidence=1.0,
                       coverage=float(lit.mean()), patches=int(ndimage.label(lit)[1]))
            full = Image.fromarray((em * 255).astype(np.uint8), "RGB")
            if full.size != (w, h):
                full = full.resize((w, h), Image.LANCZOS)
            full.save(os.path.join(PROPOSALS, name))
            rec["proposed"] = True
            thumbs(rec, small, np.asarray(full.resize(small.size), dtype=np.float32) / 255.0)
            return rec
    d = detect(arr[..., :3], arr[..., 3])
    if d is None:
        rec.update(proposed=False, reason="nothing stands out")
        return rec
    if "reject" in d:
        rec.update(proposed=False, reason=d["reject"])
        return rec
    rec.update(source="detected", proposed=True, coverage=d["coverage"], patches=d["patches"],
               contrast=round(d["contrast"], 3), colour=round(d["colour"], 3), confidence=round(d["confidence"], 3))
    # full-size emission: the same test on the full texture
    full = np.asarray(diffuse, dtype=np.float32) / 255.0
    dfull = detect(full[..., :3], full[..., 3])
    em = dfull["emission"] if dfull and "emission" in dfull else None
    if em is None:
        em = np.asarray(Image.fromarray((d["emission"] * 255).astype(np.uint8)).resize((w, h)), dtype=np.float32) / 255.0
    Image.fromarray((np.clip(em, 0, 1) * 255).astype(np.uint8), "RGB").save(os.path.join(PROPOSALS, name))
    thumbs(rec, small, d["emission"])
    return rec


def thumbs(rec, small, emission):
    t = Image.new("RGB", small.size)
    t.paste(small, mask=small.getchannel("A"))	# transparent parts on black, as the game shows them
    t.thumbnail((160, 160))
    t.save(os.path.join(PAGE, "t", rec["file"].replace(".png", "_d.jpg")), quality=82)
    e = Image.fromarray((np.clip(emission, 0, 1) * 255).astype(np.uint8), "RGB")
    e.thumbnail((160, 160))
    e.save(os.path.join(PAGE, "t", rec["file"].replace(".png", "_e.jpg")), quality=82)


def page(recs, ovr, used):
    def row(r):
        live = os.path.exists(os.path.join(LIVE, r["file"]))
        tags = []
        if r["material"] in ovr:
            tags.append("emissive in materials.txt (%g)" % ovr[r["material"]])
        if r["material"] in used:
            tags.append("in " + ", ".join(sorted(used[r["material"]])))
        if live:
            tags.append("LIVE")
        facts = "%s · %.2f%% of the texture · %d patch%s · confidence %.2f" % (
            r.get("source"), r.get("coverage", 0) * 100, r.get("patches", 0), "" if r.get("patches") == 1 else "es",
            r.get("confidence", 0))
        return ('<div class="card"><div class="imgs"><img src="t/%s"><img src="t/%s"></div>'
                '<b>%s</b> <span class="dim">%s</span><div class="dim">%s</div><div class="tags">%s</div></div>') % (
            r["file"].replace(".png", "_d.jpg"), r["file"].replace(".png", "_e.jpg"), html.escape(r["material"]),
            html.escape(r["diffuse"].split("/")[-1]), facts, " ".join('<span class="tag">%s</span>' % html.escape(t) for t in tags))

    prop = [r for r in recs if r.get("proposed")]
    key = lambda r: (r["material"] not in ovr, r["material"] not in used, -r.get("confidence", 0))
    prop.sort(key=key)
    rejected = [r for r in recs if r.get("proposed") is False and r.get("reason", "").startswith("bright all over")]
    out = ['<!doctype html><meta charset="utf-8"><title>Emission proposals</title><style>',
           'body{margin:0;background:#15151A;color:#FBF9F5;font:14px/1.45 system-ui;padding:24px}h1{font-size:20px;margin:0}h2{font-size:16px;margin:28px 0 8px}',
           '.dim{color:#9a968e}.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(340px,1fr));gap:12px}',
           '.card{background:#1E1E24;padding:10px;border:1px solid #333}.imgs{display:flex;gap:6px;margin-bottom:6px}.imgs img{width:160px;height:160px;object-fit:contain;background:#000}',
           '.tag{display:inline-block;background:#E8552B;color:#15151A;padding:1px 6px;margin:4px 4px 0 0;font-size:12px}</style>',
           '<h1>Emission proposals</h1><p class="dim">%d High Resolution Pack textures scanned. %d proposed (left: the texture, right: the proposed emission). '
           'First the ones already set to emit in materials.txt, then the ones used in the levels played, then the rest by confidence. '
           'A proposal goes live by copying build/Release/rtx/emission_proposals/&lt;file&gt; to build/Release/rtx/emission/.</p>' % (len(recs), len(prop)),
           '<h2>Proposed (%d)</h2><div class="grid">' % len(prop), *[row(r) for r in prop], '</div>',
           '<h2>Skipped as bright all over (%d)</h2><p class="dim">%s</p>' % (
               len(rejected), ", ".join(html.escape(r["material"]) for r in rejected))]
    open(os.path.join(PAGE, "index.html"), "w", encoding="utf-8").write("\n".join(out))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--limit", type=int, default=0)
    a = ap.parse_args()
    os.makedirs(PROPOSALS, exist_ok=True)
    os.makedirs(os.path.join(PAGE, "t"), exist_ok=True)
    z = zipfile.ZipFile(HRP)
    tiles = parse_defs(z)
    items = sorted(tiles.items())
    if a.limit:
        items = items[:a.limit]
    print("textures in the pack's defs:", len(items), flush=True)
    recs = []
    with cf.ProcessPoolExecutor(max_workers=4) as ex:
        for i, rec in enumerate(ex.map(analyse, items, chunksize=8)):
            recs.append(rec)
            if i % 100 == 0:
                print(i, flush=True)
    ovr, used = overrides(), used_in_maps()
    json.dump(recs, open(os.path.join(PROPOSALS, "proposals.json"), "w"), indent=1)
    page(recs, ovr, used)
    n = sum(1 for r in recs if r.get("proposed"))
    print("proposed %d of %d; page: %s" % (n, len(recs), os.path.join(PAGE, "index.html")))


if __name__ == "__main__":
    main()
