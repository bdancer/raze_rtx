"""Emission review: decide, texture by texture, which pixels give off light.

    uv run --no-project --with pillow,numpy,scipy tools/emission_service.py [--port 8796] [--rescan]

Then open http://127.0.0.1:8796/ in Chrome.

Two sources, reviewed separately:
  - High Resolution Pack: the pack's textures (what you see with the pack
    loaded). Where the pack ships a glow map, that is the first proposal.
  - Classic art: the game's own 8-bit tiles that the pack does not replace.
    Their lights are the palette's fullbright colours, exact by construction.

Each texture gets a method and settings, and a decision:
  pending   (not reviewed; grouped by how sure the scan is)
  accepted  the emission texture is written to rtx/emission/<name>.png
  full      the whole surface emits (materials.txt `emissive ... full=1`)
  rejected  nothing emits (materials.txt `emissive ... 0`, no emission file)
plus the light it throws ("intensity", materials.txt emissive scale) and how
bright it looks ("glow", materials.txt glow).

Decisions live in build/Release/rtx/emission/review.json. Applying writes the
emission PNG and the texture's emissive/glow lines in rtx/materials.txt (other
lines are left exactly as they were, a backup is kept), and, when the game is
running, tells it to reload both.
"""
import argparse
import hashlib
import http.server
import io
import json
import os
import re
import shutil
import socketserver
import struct
import sys
import threading
import time
import urllib.parse
import urllib.request
import zipfile

import numpy as np
from PIL import Image, ImageDraw
from scipy import ndimage

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
HRP = os.path.join(ROOT, "gamedata", "hrp", "duke3d_hrp-r750.zip")
GRP = os.path.join(ROOT, "gamedata", "DUKE3D.GRP")
RTX = os.path.join(ROOT, "build", "Release", "rtx")
LIVE = os.path.join(RTX, "emission")
REVIEW = os.path.join(LIVE, "review.json")
MATERIALS = os.path.join(RTX, "materials.txt")
CACHE = os.path.join(ROOT, "selftest_out", "emission_service")
PAGE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "emission_service.html")
PREVIEW = "http://127.0.0.1:8785"		# emission_preview.py: the game, off-screen, showing a draft

lock = threading.RLock()


def file_name(material):
    return re.sub(r"[^A-Za-z0-9_.-]", "_", material.lstrip("#")) + ".png"


# ---------------------------------------------------------------- sources

class HrpSource:
    key = "hrp"

    def __init__(self):
        self.z = zipfile.ZipFile(HRP)
        self.tiles = {}
        for name in self.z.namelist():
            if not re.fullmatch(r"highres/textures\.def|highres/sprites/[a-z_]+\.def", name):
                continue
            if "_polymost" in name or "_megaton" in name:
                continue
            text = re.sub(r"//[^\n]*", "", self.z.read(name).decode("latin1"))
            for m in re.finditer(r"\btexture\s+(\d+)\s*\{", text):
                i, depth = m.end(), 1
                while depth and i < len(text):
                    depth += {"{": 1, "}": -1}.get(text[i], 0)
                    i += 1
                block = text[m.end():i]
                pal0 = re.search(r"\bpal\s+0\s*\{[^}]*?\bfile\s+\"([^\"]+)\"", block)
                if pal0:
                    glow = re.search(r"\bglow\s*\{[^}]*?\bfile\s+\"([^\"]+)\"", block)
                    self.tiles[int(m.group(1))] = (pal0.group(1), glow.group(1) if glow else None)
        self._zl = threading.Lock()

    def _img(self, path):
        with self._zl:
            data = self.z.read(path)
        im = Image.open(io.BytesIO(data))
        im.load()
        return im.convert("RGBA")

    def diffuse(self, tile):
        return self._img(self.tiles[tile][0])

    def glow(self, tile):
        g = self.tiles[tile][1]
        if not g:
            return None
        a = np.asarray(self._img(g), dtype=np.float32) / 255.0
        return a[..., :3] * a[..., 3:4]		# the pack keeps the glow map's mask in alpha

    def label(self, tile):
        return self.tiles[tile][0].split("/")[-1]


class ClassicSource:
    key = "classic"

    def __init__(self, exclude):
        f = open(GRP, "rb")
        f.read(12)
        n = struct.unpack("<I", f.read(4))[0]
        entries, off = [], 16 + 16 * n
        for _ in range(n):
            nm, sz = struct.unpack("<12sI", f.read(16))
            entries.append((nm.split(b"\0")[0].decode("latin1").upper(), off, sz))
            off += sz
        data = {}
        for nm, o, sz in entries:
            if nm.endswith(".ART") or nm == "PALETTE.DAT":
                f.seek(o)
                data[nm] = f.read(sz)
        pal = data["PALETTE.DAT"]
        self.palette = (np.frombuffer(pal[:768], np.uint8).reshape(256, 3).astype(np.float32) * 4.0 / 255.0).clip(0, 1)
        numshades = struct.unpack("<H", pal[768:770])[0]
        shades = np.frombuffer(pal[770:770 + numshades * 256], np.uint8).reshape(numshades, 256)
        # Fullbright: a colour the shade tables never darken - it glows.
        self.fullbright = np.all(shades == np.arange(256)[None, :], axis=0)
        self.fullbright[255] = False		# transparent
        self.tiles = {}
        for nm in sorted(k for k in data if k.endswith(".ART")):
            d = data[nm]
            _, _, start, end = struct.unpack("<4i", d[:16])
            count = end - start + 1
            sx = np.frombuffer(d, np.int16, count, 16)
            sy = np.frombuffer(d, np.int16, count, 16 + 2 * count)
            p = 16 + 8 * count
            for i in range(count):
                w, h = int(sx[i]), int(sy[i])
                if w > 0 and h > 0:
                    t = start + i
                    if t not in exclude and w * h >= 64:
                        self.tiles[t] = (w, h, p, nm)
                    p += w * h
        self.data = data

    def indexed(self, tile):
        w, h, p, nm = self.tiles[tile]
        return np.frombuffer(self.data[nm], np.uint8, w * h, p).reshape(w, h).T	# stored column by column

    def diffuse(self, tile):
        idx = self.indexed(tile)
        rgb = self.palette[idx]
        a = (idx != 255).astype(np.float32)[..., None]
        return Image.fromarray((np.concatenate([rgb, a], axis=2) * 255).astype(np.uint8), "RGBA")

    def glow(self, tile):
        idx = self.indexed(tile)
        return self.palette[idx] * self.fullbright[idx][..., None]

    def label(self, tile):
        w, h, _, nm = self.tiles[tile]
        return "%s %dx%d" % (nm, w, h)


# ---------------------------------------------------------------- detection

DEFAULTS = {"threshold": 0.30, "colour": 0.45, "min_patch": 4, "grow": 0, "hue": None, "hue_width": 30,
            "removed": [], "kept_only": []}


def detect(rgba, p):
    """Emission (H x W x 3) from the texture by the settings, and the patch labels."""
    rgb, alpha = rgba[..., :3], rgba[..., 3]
    lum = rgb @ np.array([0.2126, 0.7152, 0.0722], np.float32)
    mx, mn = rgb.max(axis=2), rgb.min(axis=2)
    sat = np.where(mx > 1e-4, (mx - mn) / np.maximum(mx, 1e-4), 0)
    solid = alpha > 0.5
    med = float(np.median(lum[solid])) if solid.any() else 0.0
    t_lum = min(0.97, max(0.05, med + p["threshold"]))
    strength = np.clip((lum - t_lum) / max(0.98 - t_lum, 0.02), 0, 1)
    if p["colour"] < 1.0:
        coloured = np.clip((mx - min(0.97, med + p["threshold"] + 0.05)) / 0.15, 0, 1) * np.clip((sat - p["colour"]) / 0.25, 0, 1)
        m = np.maximum(strength, coloured)
    else:
        m = strength
    if p.get("hue") is not None:
        h = hue_of(rgb)
        d = np.abs((h - p["hue"] + 180) % 360 - 180)
        m = m * np.clip(1 - (d - p["hue_width"]) / 15.0, 0, 1) * (sat > 0.15)
    m = m * solid
    m = m * m * (3 - 2 * m)
    return finish(rgb, m, p)


def hue_of(rgb):
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    mx, mn = rgb.max(axis=2), rgb.min(axis=2)
    d = np.maximum(mx - mn, 1e-6)
    h = np.where(mx == r, ((g - b) / d) % 6, np.where(mx == g, (b - r) / d + 2, (r - g) / d + 4))
    return h * 60.0


def finish(rgb, m, p):
    box = p.get("box")		# [x0, y0, x1, y1], 0..1 of the texture: nothing emits outside it
    if box:
        H, W = m.shape
        inside = np.zeros_like(m)
        inside[int(box[1] * H):int(np.ceil(box[3] * H)), int(box[0] * W):int(np.ceil(box[2] * W))] = 1
        m = m * inside
    strong = m > 0.5
    g = int(p.get("grow", 0))
    if g > 0:
        strong = ndimage.binary_dilation(strong, iterations=g)
        m = np.maximum(m, ndimage.grey_dilation(m, size=2 * g + 1))
    elif g < 0:
        strong = ndimage.binary_erosion(strong, iterations=-g)
        m = m * ndimage.binary_erosion(m > 0.05, iterations=-g)
    labels, n = ndimage.label(strong)
    sizes = np.bincount(labels.ravel(), minlength=n + 1)
    # Each pixel of the soft mask belongs to the nearest patch, so a patch can be removed whole.
    if n:
        _, (iy, ix) = ndimage.distance_transform_edt(labels == 0, return_indices=True)
        owner = labels[iy, ix] * (m > 0.02)
    else:
        owner = labels
    keep = np.ones(n + 1, bool)
    keep[0] = False
    keep[sizes < max(1, int(p.get("min_patch", 4)))] = False
    for pid in p.get("removed", []):
        if 0 < pid <= n:
            keep[pid] = False
    if p.get("kept_only"):
        only = np.zeros(n + 1, bool)
        for pid in p["kept_only"]:
            if 0 < pid <= n:
                only[pid] = True
        keep &= only
    m = m * keep[owner]
    finish.mask = m		# the last mask, for writing the file (see decide)
    return rgb * m[..., None], labels * keep[labels], n


def stats(em, solid):
    lit = em.max(axis=2) > 0.1
    total = max(1, int(solid.sum()))
    return float(lit.sum()) / total, int(ndimage.label(lit)[1])


def confidence(rgba, em, coverage, patches):
    rgb = rgba[..., :3]
    lum = rgb @ np.array([0.2126, 0.7152, 0.0722], np.float32)
    lit = em.max(axis=2) > 0.1
    if not lit.any():
        return 0.0
    solid = rgba[..., 3] > 0.5
    med = float(np.median(lum[solid])) if solid.any() else 0
    contrast = float(lum[lit].mean()) - med
    mx, mn = rgb.max(axis=2), rgb.min(axis=2)
    sat = float(((mx - mn) / np.maximum(mx, 1e-4))[lit].mean())
    c = np.clip(contrast / 0.6, 0, 1) * 0.6 + np.clip(sat, 0, 1) * 0.25 + (0.15 if 1 <= patches <= 24 else 0)
    return float(c * (0.6 if coverage > 0.15 else 1.0))


# ---------------------------------------------------------------- review store

class Store:
    def __init__(self, rescan):
        os.makedirs(LIVE, exist_ok=True)
        os.makedirs(os.path.join(CACHE, "img"), exist_ok=True)
        self.hrp = HrpSource()
        self.classic = ClassicSource(set(self.hrp.tiles))
        self.sources = {"hrp": self.hrp, "classic": self.classic}
        self.review = json.load(open(REVIEW)) if os.path.exists(REVIEW) else {}
        self.used = used_in_maps()
        scan_path = os.path.join(CACHE, "scan.json")
        if os.path.exists(scan_path) and not rescan:
            self.scan = json.load(open(scan_path))
        else:
            self.scan = self.full_scan()
            json.dump(self.scan, open(scan_path, "w"))

    def key(self, src, tile):
        return "%s:%d" % (src, tile)

    def full_scan(self):
        """First proposal for every texture of both sources."""
        out = {}
        from concurrent.futures import ThreadPoolExecutor
        jobs = [("hrp", t) for t in sorted(self.hrp.tiles)] + [("classic", t) for t in sorted(self.classic.tiles)]

        def one(job):
            src, tile = job
            try:
                return self.key(src, tile), self.scan_one(src, tile)
            except Exception as e:
                return self.key(src, tile), {"error": str(e)}
        with ThreadPoolExecutor(6) as ex:
            for i, (k, v) in enumerate(ex.map(one, jobs)):
                out[k] = v
                if i % 500 == 0:
                    print("scanned", i, "of", len(jobs), flush=True)
        return out

    def scan_one(self, src, tile):
        s = self.sources[src]
        im = s.diffuse(tile)
        small = im.copy()
        small.thumbnail((384, 384))
        rgba = np.asarray(small, np.float32) / 255.0
        solid = rgba[..., 3] > 0.5
        glow = s.glow(tile)
        if glow is not None and glow.max() > 0.1:
            g = np.asarray(Image.fromarray((glow * 255).astype(np.uint8)).resize(small.size), np.float32) / 255.0
            cov, patches = stats(g, solid)
            return {"method": "glow", "coverage": cov, "patches": patches, "confidence": 1.0 if src == "hrp" else 0.95,
                    "size": list(im.size)}
        em, _, _ = detect(rgba, dict(DEFAULTS))
        cov, patches = stats(em, solid)
        if patches == 0:
            return {"method": "none", "coverage": 0, "patches": 0, "confidence": 0, "skip": "nothing stands out",
                    "size": list(im.size)}
        if cov > 0.30:
            return {"method": "none", "coverage": cov, "patches": patches, "confidence": 0,
                    "skip": "bright all over: a pale surface", "size": list(im.size)}
        return {"method": "detect", "coverage": cov, "patches": patches, "size": list(im.size),
                "confidence": confidence(rgba, em, cov, patches)}

    # -- one texture's current state
    def entry(self, src, tile):
        k = self.key(src, tile)
        sc = self.scan.get(k, {})
        r = self.review.get(k, {})
        material = "#%05d" % tile
        ovr = materials_lines().get(material, {})
        method = r.get("method") or sc.get("method", "none")
        e = {"key": k, "src": src, "tile": tile, "material": material, "file": file_name(material),
             "label": self.sources[src].label(tile), "status": r.get("status", "pending"),
             "method": method, "params": {**DEFAULTS, **r.get("params", {})},
             "scan": sc, "intensity": r.get("intensity", ovr.get("emissive")), "glow": r.get("glow", ovr.get("glow")),
             "materials": ovr, "used": sorted(self.used.get(material, [])), "note": r.get("note", ""),
             "live": os.path.exists(os.path.join(LIVE, file_name(material))),
             "has_glow": (self.sources[src].tiles[tile][1] is not None) if src == "hrp" else True}
        return e

    def group(self, e):
        st = e["status"]
        if st != "pending":
            return st
        sc = e["scan"]
        if sc.get("skip") or e["method"] == "none":
            return "skipped"
        c = sc.get("confidence", 0)
        return "high" if c >= 0.7 else ("medium" if c >= 0.45 else "low")

    def emits(self, e):
        """How this texture lights the game right now, or "" if it does not."""
        m = e["materials"]
        if m.get("emissive") == 0:
            return ""
        how = []
        if e["live"]:
            how.append("emission texture")
        elif e["src"] == "hrp" and e["has_glow"]:
            how.append("pack glow map")
        if m.get("emissive"):
            how.append("whole surface x%g" % m["emissive"] if m.get("full") else "x%g" % m["emissive"])
        if m.get("emissive") and not e["live"] and not (e["src"] == "hrp" and e["has_glow"]) and not m.get("full"):
            how.insert(0, "bright pixels")	# a texture-wide emissive with no mask of its own: the auto mask
        return ", ".join(how)

    def listing(self, src):
        out = []
        for tile in sorted(self.sources[src].tiles):
            e = self.entry(src, tile)
            out.append({"key": e["key"], "tile": tile, "material": e["material"], "label": e["label"],
                        "status": e["status"], "group": self.group(e), "method": e["method"],
                        "confidence": e["scan"].get("confidence", 0), "coverage": e["scan"].get("coverage", 0),
                        "patches": e["scan"].get("patches", 0), "used": e["used"], "skip": e["scan"].get("skip"),
                        "emits_now": bool(self.emits(e)), "emits_how": self.emits(e), "live": e["live"], "note": e["note"]})
        return out

    # -- images
    def emission(self, src, tile, method, params, size=None):
        s = self.sources[src]
        im = s.diffuse(tile)
        if size:
            im = im.copy()
            im.thumbnail((size, size))
        rgba = np.asarray(im, np.float32) / 255.0
        labels, n = None, 0
        if method == "glow":
            g = s.glow(tile)
            if g is None:
                em = np.zeros(rgba.shape[:2] + (3,), np.float32)
            else:
                em = np.asarray(Image.fromarray((g * 255).astype(np.uint8)).resize(im.size, Image.LANCZOS), np.float32) / 255.0
                # The glow map's colour, and how much each pixel glows; patches
                # can be removed from it like from a detected mask.
                m = em.max(axis=2)
                colour = em / np.maximum(m[..., None], 1e-4)
                em, labels, n = finish(colour, m, {**params, "min_patch": 1})
        elif method == "full":
            em = rgba[..., :3] * (rgba[..., 3:4] > 0.5)
        elif method == "none":
            em = np.zeros(rgba.shape[:2] + (3,), np.float32)
        else:
            em, labels, n = detect(rgba, params)
        return im, rgba, em, labels, n


def used_in_maps():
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


def materials_lines():
    """Texture-wide emissive/glow settings in materials.txt: name -> {emissive, rgb, full, glow}."""
    res = {}
    if not os.path.exists(MATERIALS):
        return res
    for line in open(MATERIALS, encoding="utf-8", errors="replace"):
        m = re.match(r'emissive "(#\d+)" ([0-9.eE+-]+) ([0-9.eE+-]+) ([0-9.eE+-]+) ([0-9.eE+-]+) (\d)', line)
        if m:
            res.setdefault(m.group(1), {}).update(emissive=float(m.group(2)), full=int(m.group(6)),
                                                  rgb=[float(m.group(3)), float(m.group(4)), float(m.group(5))])
        m = re.match(r'glow "(#\d+)" ([0-9.eE+-]+)', line)
        if m:
            res.setdefault(m.group(1), {})["glow"] = float(m.group(2))
    return res


def write_materials(material, emissive, full, glow):
    """Replaces this texture's emissive and glow lines; every other line stays as it was."""
    text = open(MATERIALS, encoding="utf-8", newline="").read() if os.path.exists(MATERIALS) else ""
    nl = "\r\n" if "\r\n" in text else "\n"
    lines = text.split(nl)
    if lines and lines[-1] == "":
        lines.pop()
    shutil.copyfile(MATERIALS, MATERIALS + ".before-review")
    q = '"%s"' % material
    rgb = "1 1 1"
    for ln in lines:
        m = re.match(r'emissive %s [0-9.eE+-]+ ([0-9.eE+-]+ [0-9.eE+-]+ [0-9.eE+-]+) \d' % re.escape(q), ln)
        if m:
            rgb = m.group(1)
    lines = [ln for ln in lines if not (ln.startswith("emissive %s " % q) or ln.startswith("glow %s " % q))]
    if emissive is not None:
        lines.append('emissive %s %g %s %d' % (q, emissive, rgb, 1 if full else 0))
    if glow is not None and emissive is not None:
        lines.append('glow %s %g' % (q, glow))
    open(MATERIALS, "w", encoding="utf-8", newline="").write(nl.join(lines) + nl)


def game_running():
    try:
        import rtxlink
        rtxlink.state(max_age=5)
        return True
    except Exception:
        return False


def tell_game():
    if not game_running():
        return "game not running: it reads the changes when it starts"
    import rtxlink
    try:
        rtxlink.send("rtx_load", "rtx_emission_reload", timeout=5)
        return "game reloaded materials and emission textures"
    except Exception as e:
        return "game did not take the reload: %s" % e


# ---------------------------------------------------------------- HTTP

store = None


def png_bytes(im, fmt="PNG"):
    b = io.BytesIO()
    im.save(b, fmt, quality=85) if fmt == "JPEG" else im.save(b, fmt)
    return b.getvalue()


def to_rgb_on_black(im):
    out = Image.new("RGB", im.size)
    out.paste(im, mask=im.getchannel("A"))
    return out


def render(kind, src, tile, method, params, size):
    im, rgba, em, labels, n = store.emission(src, tile, method, params, size)
    if kind == "d":
        return png_bytes(to_rgb_on_black(im), "JPEG")
    if kind == "e":
        return png_bytes(Image.fromarray((np.clip(em, 0, 1) * 255).astype(np.uint8), "RGB"), "JPEG")
    # overlay: the texture dimmed, the emission on top, each patch outlined and numbered
    base = np.asarray(to_rgb_on_black(im), np.float32) / 255.0 * 0.35
    out = np.clip(base + em * 1.2, 0, 1)
    o = Image.fromarray((out * 255).astype(np.uint8), "RGB")
    if labels is not None and n:
        d = ImageDraw.Draw(o)
        edge = labels != ndimage.grey_erosion(labels, size=3)
        ys, xs = np.nonzero(edge & (labels > 0))
        px = o.load()
        for y, x in zip(ys, xs):
            px[x, y] = (232, 85, 43)
        for pid, sl in enumerate(ndimage.find_objects(labels), start=1):
            if sl is not None:
                d.text((sl[1].start + 1, sl[0].start), str(pid), fill=(255, 255, 255))
    return png_bytes(o, "PNG")


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, code, body, ctype):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def json(self, obj, code=200):
        self.send(code, json.dumps(obj).encode(), "application/json")

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = {k: v[0] for k, v in urllib.parse.parse_qs(u.query).items()}
        try:
            if u.path == "/":
                return self.send(200, open(PAGE, "rb").read(), "text/html; charset=utf-8")
            if u.path == "/api/list":
                with lock:
                    return self.json(store.listing(q.get("src", "hrp")))
            if u.path == "/api/item":
                with lock:
                    return self.json(store.entry(q["src"], int(q["tile"])))
            if u.path == "/api/patch":		# which patch is at this pixel of the preview
                src, tile = q["src"], int(q["tile"])
                params = json.loads(q["params"])
                _, _, _, labels, _ = store.emission(src, tile, q["method"], {**params, "removed": [], "kept_only": []},
                                                   int(q.get("size", 512)))
                x, y = int(float(q["x"])), int(float(q["y"]))
                pid = int(labels[min(y, labels.shape[0] - 1), min(x, labels.shape[1] - 1)]) if labels is not None else 0
                if pid == 0 and labels is not None:	# a click near a patch counts
                    d, (iy, ix) = ndimage.distance_transform_edt(labels == 0, return_indices=True)
                    yy, xx = min(y, labels.shape[0] - 1), min(x, labels.shape[1] - 1)
                    if d[yy, xx] < 6:
                        pid = int(labels[iy[yy, xx], ix[yy, xx]])
                return self.json({"patch": pid})
            if u.path == "/api/pick":		# the colour under the cursor, for "keep this colour"
                im = store.sources[q["src"]].diffuse(int(q["tile"])).copy()
                im.thumbnail((int(q.get("size", 512)),) * 2)
                rgb = np.asarray(im.convert("RGB"), np.float32)[None, int(float(q["y"])), int(float(q["x"]))] / 255.0
                return self.json({"hue": float(hue_of(rgb[None])[0, 0]), "rgb": [int(v * 255) for v in rgb[0]]})
            if u.path == "/api/status":
                return self.json({"game": game_running()})
            m = re.fullmatch(r"/img/(hrp|classic)/(\d+)_(d|e|o)\.(?:jpg|png)", u.path)
            if m:
                src, tile, kind = m.group(1), int(m.group(2)), m.group(3)
                with lock:
                    e = store.entry(src, tile)
                method = q.get("method", e["method"])
                params = json.loads(q["params"]) if "params" in q else e["params"]
                size = int(q.get("size", 160))
                cache = None
                if kind != "o" and "params" not in q and "method" not in q:
                    h = hashlib.md5(json.dumps([method, params, size, e["status"]]).encode()).hexdigest()[:10]
                    cache = os.path.join(CACHE, "img", "%s_%d_%s_%s.bin" % (src, tile, kind, h))
                    if os.path.exists(cache):
                        return self.send(200, open(cache, "rb").read(), "image/jpeg")
                with lock:		# finish.mask is shared with decide
                    body = render(kind, src, tile, method, params, size)
                if cache:
                    open(cache, "wb").write(body)
                return self.send(200, body, "image/png" if kind == "o" else "image/jpeg")
            self.send(404, b"not found", "text/plain")
        except Exception as ex:
            import traceback
            traceback.print_exc()
            self.send(500, str(ex).encode(), "text/plain")

    def do_POST(self):
        u = urllib.parse.urlparse(self.path)
        body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0)) or 0) or b"{}")
        try:
            if u.path == "/api/goto":
                try:
                    return self.json(to_game("/goto", {"material": body["material"], "step": body.get("step", 0)}))
                except Exception as ex:
                    return self.json({"ok": False, "message": "the review game is not running (tools/emission_preview.py): %s" % ex})
            if u.path == "/api/apply":
                try:
                    return self.json(apply_draft(body))
                except Exception as ex:
                    return self.json({"ok": False, "message": str(ex)})
            if u.path == "/api/decide":
                results = []
                with lock:
                    for k in body["keys"]:
                        src, tile = k.split(":")
                        results.append(decide(src, int(tile), body))
                    json.dump(store.review, open(REVIEW, "w"), indent=1)
                msg = tell_game()
                return self.json({"ok": True, "results": results, "game": msg})
            self.send(404, b"not found", "text/plain")
        except Exception as ex:
            import traceback
            traceback.print_exc()
            self.json({"ok": False, "error": str(ex)}, 500)


def draft_png(src, tile, method, params):
    """The emission file a decision would write, as PNG bytes (None: no file)."""
    if method not in ("glow", "detect"):
        return None
    with lock:
        _, _, em, _, _ = store.emission(src, tile, method, params)
        if method == "detect":
            m = np.clip(finish.mask, 0, 1)
            em = np.repeat(m[..., None], 3, axis=2)
    return png_bytes(Image.fromarray((np.clip(em, 0, 1) * 255).astype(np.uint8), "RGB"))


def to_game(path, req):
    r = urllib.request.Request(PREVIEW + path, data=json.dumps(req).encode(), headers={"Content-Type": "application/json"})
    return json.load(urllib.request.urlopen(r, timeout=180))


def apply_draft(body):
    """Shows the draft settings in the review game at once (nothing saved)."""
    import base64
    src, tile = body["src"], int(body["tile"])
    e = store.entry(src, tile)
    method = body.get("method", e["method"])
    intensity = body.get("intensity")
    if intensity is None:
        intensity = e["materials"].get("emissive") or 1.0
    png = draft_png(src, tile, method, body.get("params", e["params"]))
    return to_game("/apply", {"material": e["material"], "png": base64.b64encode(png).decode() if png else None,
                              "no_texture": png is None, "emissive": 0.0 if method == "none" else intensity,
                              "full": 1 if method == "full" else 0, "glow": body.get("glow")})


def decide(src, tile, body):
    """Records a decision for one texture and writes what the game reads."""
    k = store.key(src, tile)
    r = store.review.setdefault(k, {})
    for f in ("status", "method", "intensity", "glow", "note"):
        if f in body:
            r[f] = body[f]
    if "params" in body:
        r["params"] = body["params"]
    # batch edits: change some settings of every texture, keep the rest of each one's own
    if "params_patch" in body:
        r["params"] = {**DEFAULTS, **r.get("params", {}), **body["params_patch"]}
    if "intensity_mul" in body or "glow_mul" in body:
        cur = store.entry(src, tile)
        if "intensity_mul" in body:
            r["intensity"] = float("%.4g" % ((cur["intensity"] if cur["intensity"] is not None else 1.0) * body["intensity_mul"]))
        if "glow_mul" in body and cur["glow"] is not None:
            r["glow"] = float("%.4g" % (cur["glow"] * body["glow_mul"]))
    r["time"] = time.strftime("%Y-%m-%d %H:%M:%S")
    material = "#%05d" % tile
    if "orig" not in r:		# how materials.txt had it before review touched it, for Reset
        r["orig"] = materials_lines().get(material)
    e = store.entry(src, tile)
    if e["method"] == "glow" and not e["has_glow"]:
        r["method"] = "detect"
        e = store.entry(src, tile)
    material, path = e["material"], os.path.join(LIVE, e["file"])
    status = e["status"]
    intensity = e["intensity"]
    if status == "accepted":
        _, _, em, _, _ = store.emission(src, tile, e["method"], e["params"])
        if e["method"] == "detect":
            # The renderer multiplies an emission texture by the surface's own
            # colour, as it does a glow map, so a detected one is written as a
            # plain mask; the colour is the texture's.
            m = np.clip(finish.mask, 0, 1)
            em = np.repeat(m[..., None], 3, axis=2)
        Image.fromarray((np.clip(em, 0, 1) * 255).astype(np.uint8), "RGB").save(path)
        write_materials(material, intensity if intensity is not None else 1.0, False, e["glow"])
    elif status == "full":
        if os.path.exists(path):
            os.remove(path)
        write_materials(material, intensity if intensity is not None else 1.0, True, e["glow"])
    elif status == "rejected":
        if os.path.exists(path):
            os.remove(path)
        write_materials(material, 0.0, False, None)
    elif body.get("status") is None and e["materials"].get("emissive") and             any(f in body for f in ("intensity", "glow", "intensity_mul", "glow_mul")):
        # Not decided, but already lighting the game: a new strength applies now.
        write_materials(material, e["intensity"], e["materials"].get("full", 0), e["glow"])
    elif body.get("status") == "pending":		# Reset: back to how it was before review touched it
        if os.path.exists(path):
            os.remove(path)
        o = r.get("orig") or {}
        write_materials(material, o.get("emissive"), o.get("full", 0), o.get("glow"))
        for f in ("intensity", "glow"):
            r.pop(f, None)
    return {"key": k, "status": status, "live": os.path.exists(path)}


def main():
    global store
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8796)
    ap.add_argument("--rescan", action="store_true")
    a = ap.parse_args()
    store = Store(a.rescan)
    print("hrp %d, classic %d textures" % (len(store.hrp.tiles), len(store.classic.tiles)), flush=True)

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
    srv = Server(("127.0.0.1", a.port), Handler)
    print("ready: http://127.0.0.1:%d/" % a.port, flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
