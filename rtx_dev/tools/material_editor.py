"""Material editor: every material setting of every texture (and of single
surfaces), live in the review game, saved only on Save.

    uv run --no-project --with pillow,numpy,scipy tools/material_editor.py [--port 8796]
    (the review game: uv run --no-project --with pillow tools/emission_preview.py)

Then open http://127.0.0.1:8796/ in Chrome.

The model:
  real    rtx/materials.txt and rtx/emission/ as they are on disk
  drafts  what you changed this session, per key (a texture "#00150" or a
          surface "@E4L1:w40.1"), field by field
Every change is composed into a full materials.txt (real + drafts) and sent to
the review game at once. Save writes the composed file (only the drafted keys'
lines change), the emission textures, and a dated backup; Revert drops drafts.

The Standard Surface parameters are read from the renderer's own table
(kRTXStandardSurface in d3d12_raytrace.cpp), so the page and the game agree.
"""
import argparse
import base64
import copy
import hashlib
import http.server
import json
import os
import re
import shutil
import socketserver
import sys
import threading
import time
import urllib.parse
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import emission_service as es
import duke_maps

ROOT = es.ROOT
RTX = es.RTX
MATERIALS = es.MATERIALS
LIVE = es.LIVE
PAGE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "material_editor.html")
GAME = "http://127.0.0.1:8785"
RAYTRACE = os.path.join(ROOT, "raze", "source", "common", "rendering", "d3d12", "d3d12_raytrace.cpp")

lock = threading.RLock()
MAPS = duke_maps.all_maps()		# every level's walls and sectors, for which texture a surface shows


# ---------------------------------------------------------------- the renderer's parameter table

def standard_surface_table():
    src = open(RAYTRACE, encoding="utf-8").read()
    body = src[src.index("const RTXSSParam kRTXStandardSurface[]"):]
    body = body[:body.index("};")]
    rx = re.compile(r'\{ "(\w+)", "([^"]+)", SSOFF\(\w+\), (\d), \{ ([^}]*) \}, ([-\d.f]+), ([-\d.f]+), '
                    r'RTXSSParam::(\w+), "((?:[^"\\]|\\.)*)"(?:, (true))? \}')
    out = []
    for key, group, comps, d, lo, hi, kind, note, isbool in rx.findall(body):
        dv = [float(x.strip().rstrip("f")) for x in d.split(",") if x.strip()]
        comps = int(comps)
        if len(dv) < comps:
            dv = dv + [dv[-1]] * (comps - len(dv))
        out.append({"key": key, "group": group, "comps": comps, "default": dv[0] if comps == 1 else dv,
                    "lo": float(lo.rstrip("f")), "hi": float(hi.rstrip("f")), "kind": kind,
                    "note": note.replace("\\n", "\n"), "bool": bool(isbool)})
    return out


SS = standard_surface_table()
SSD = {p["key"]: p for p in SS}
# legacy "surface" line: metallic roughness reflection ior -> Standard Surface
LEGACY = [("metalness", 0), ("specular_roughness", 1), ("specular", 2), ("specular_IOR", 3)]

EDITOR = os.path.join(ROOT, "raze", "source", "common", "rendering", "d3d12", "d3d12_editor.cpp")
USER_PRESETS = os.path.join(RTX, "presets.txt")


def preset_fields(values):
    """A preset's "key=value ..." (the materials.txt form) as editor fields."""
    out = {}
    for kv in values.split():
        if "=" not in kv:
            continue
        k, v = kv.split("=", 1)
        try:
            nums = [float(x) for x in v.split(",")]
        except ValueError:
            continue
        val = nums[0] if len(nums) == 1 else nums
        if k == "puddles":
            out["puddles"] = val
        elif k == "emission":
            out["emissive"] = val
        elif k == "emission_full":
            out["emissive_full"] = int(val)
        elif k == "emission_color":
            out["emission_color"] = val
        elif k in SSD:
            out["ss." + k] = val
    return out


def presets():
    """The in-game editor's presets (kRTXPresets in d3d12_editor.cpp), then the user's own."""
    src = open(EDITOR, encoding="utf-8").read()
    body = src[src.index("static const RTXPreset kRTXPresets[]"):]
    body = body[:body.index("};")]
    out = [{"group": g, "name": n, "note": note, "values": v, "fields": preset_fields(v)}
           for g, n, note, v in re.findall(r'\{ "([^"]*)", "([^"]*)", "([^"]*)", "([^"]*)" \}', body)]
    if os.path.exists(USER_PRESETS):
        for ln in open(USER_PRESETS, encoding="utf-8"):
            m = re.match(r'preset "([^"]+)"\s*(.*)$', ln.strip())
            if m:
                out.append({"group": "Mine", "name": m.group(1), "note": "saved by you", "values": m.group(2),
                            "fields": preset_fields(m.group(2))})
    return out


def preset_values(f):
    """The key=value form of a material's fields, for saving it as a preset."""
    parts = []
    for p in SS:
        k = "ss." + p["key"]
        if p["kind"] != "Emission" and f.get(k) is not None and f[k] != p["default"]:
            parts.append("%s=%s" % (p["key"], fmt(f[k])))
    if f.get("puddles"):
        parts.append("puddles=%g" % f["puddles"])
    if f.get("emissive") is not None:
        parts.append("emission=%g emission_full=%d" % (f["emissive"], 1 if f.get("emissive_full") else 0))
        c = f.get("emission_color")
        if c and c != [1, 1, 1]:
            parts.append("emission_color=%s" % fmt(c))
    return " ".join(parts)


def save_preset(name, values):
    lines = []
    if os.path.exists(USER_PRESETS):
        lines = [ln.rstrip("\n") for ln in open(USER_PRESETS, encoding="utf-8")
                 if not re.match(r'preset "%s"' % re.escape(name), ln)]
    if not lines:
        lines = ['// your material presets: preset "<name>" <Standard Surface key=value ...> [puddles= emission= emission_full=]']
    lines.append('preset "%s" %s' % (name, values))
    open(USER_PRESETS, "w", encoding="utf-8").write("\n".join(lines) + "\n")


# Fields besides Standard Surface, and their defaults (None: not set).
OTHER = {"emissive": None, "emission_color": [1, 1, 1], "emissive_full": 0, "glow": None, "displace": None,
         "displace_detail": 0, "ripples": None, "puddles": None, "triplanar": None, "randomtile": None, "lightpass": None}
TYPES = ("emissive", "glow", "standard_surface", "surface", "displace", "ripples", "puddles", "triplanar", "randomtile", "lightpass")


# ---------------------------------------------------------------- materials.txt

def parse_line(ln):
    m = re.match(r'(\w+) "([^"]+)"\s*(.*)$', ln)
    if not m or m.group(1) not in TYPES:
        return None
    return m.group(1), m.group(2), m.group(3)


def read_real():
    raw = open(MATERIALS, encoding="utf-8", newline="").read() if os.path.exists(MATERIALS) else ""
    nl = "\r\n" if "\r\n" in raw else "\n"
    lines = [ln for ln in raw.replace("\r\n", "\n").split("\n") if ln]
    fields = {}
    for ln in lines:
        p = parse_line(ln)
        if not p:
            continue
        t, key, rest = p
        f = fields.setdefault(key, {})
        v = rest.split()
        try:
            if t == "emissive" and len(v) >= 5:
                f["emissive"] = float(v[0])
                f["emission_color"] = [float(v[1]), float(v[2]), float(v[3])]
                f["emissive_full"] = int(v[4])
            elif t == "standard_surface":
                for kv in v:
                    if "=" in kv:
                        k, val = kv.split("=", 1)
                        nums = [float(x) for x in val.split(",")]
                        f["ss." + k] = nums[0] if len(nums) == 1 else nums
            elif t == "surface":
                for k, i in LEGACY:
                    if i < len(v) and "ss." + k not in f:
                        f["ss." + k] = float(v[i])
            elif t == "displace":
                f["displace"] = float(v[0])
                f["displace_detail"] = float(v[1]) if len(v) > 1 else 0
            elif t in ("glow", "ripples", "puddles", "triplanar", "randomtile"):
                f[t] = float(v[0])
            elif t == "lightpass":
                f[t] = int(v[0])
        except (ValueError, IndexError):
            pass
    return lines, nl, fields


def fmt(v):
    if isinstance(v, list):
        return ",".join("%g" % x for x in v)
    return "%g" % v


def render_key(key, f):
    """The materials.txt lines for one key from its fields."""
    q = '"%s"' % key
    out = []
    if f.get("emissive") is not None:
        c = f.get("emission_color") or [1, 1, 1]
        out.append("emissive %s %g %g %g %g %d" % (q, f["emissive"], c[0], c[1], c[2], 1 if f.get("emissive_full") else 0))
        if f.get("glow") is not None:
            out.append("glow %s %g" % (q, f["glow"]))
    ss = []
    for p in SS:
        k = "ss." + p["key"]
        if k in f and f[k] is not None and p["kind"] != "Emission":
            if f[k] != p["default"]:
                ss.append("%s=%s" % (p["key"], fmt(f[k])))
    if ss:
        out.append("standard_surface %s %s" % (q, " ".join(ss)))
    if f.get("displace") is not None:
        out.append("displace %s %g %g" % (q, f["displace"], f.get("displace_detail") or 0))
    for t in ("ripples", "puddles", "triplanar", "randomtile"):
        if f.get(t):
            out.append("%s %s %g" % (t, q, f[t]))
    if f.get("lightpass"):
        out.append("lightpass %s 1" % q)
    return out


def inherit_groups(key, f, real, drafts):
    """A polygon's fields with the groups it takes over completed from its texture.

    The renderer reads a polygon's standard_surface line as its whole surface
    and its emissive line as its whole emission, so a polygon given one value
    of a group takes the rest of that group from the texture, as the in-game
    editor does - not the defaults.
    """
    if not key.startswith("@"):
        return f
    tex = surface_texture(key)
    if not tex:
        return f
    t = dict(real.get(tex, {}))
    for k, v in drafts.get(tex, {}).items():
        if v is None:
            t.pop(k, None)
        else:
            t[k] = v
    f = dict(f)
    if any(k.startswith("ss.") for k in f):
        for k, v in t.items():
            if k.startswith("ss.") and k not in f:
                f[k] = v
    if any(k in f for k in ("emissive", "emission_color", "emissive_full", "glow")) and "emissive" not in f and "emissive" in t:
        for k in ("emissive", "emission_color", "emissive_full", "glow"):
            if k in t and k not in f:
                f[k] = t[k]
    return f


# ---------------------------------------------------------------- the session

class Session:
    def __init__(self):
        self.drafts = {}		# key -> {field: value}; None = back to default
        self.emission = {}		# texture key "hrp:150" -> {status, method, params}
        self.undo, self.redo = [], []
        self.gesture = None
        self.png_cache = {}

    def snapshot(self):
        return copy.deepcopy((self.drafts, self.emission))

    def push(self, gesture=None):
        if gesture and gesture == self.gesture:
            return		# one drag is one undo step
        self.gesture = gesture
        self.undo.append(self.snapshot())
        self.undo = self.undo[-200:]
        self.redo.clear()

    def effective(self, key, real_fields):
        f = dict(real_fields.get(key, {}))
        for k, v in self.drafts.get(key, {}).items():
            if v is None:
                f.pop(k, None)
            else:
                f[k] = v
        return f

    def emission_png(self, src, tile, method, params):
        h = hashlib.md5(json.dumps([src, tile, method, params], sort_keys=True).encode()).hexdigest()
        if h not in self.png_cache:
            self.png_cache[h] = es.draft_png(src, tile, method, params)
        return self.png_cache[h]

    def compose(self):
        """The full materials.txt with every draft in, and the drafted emission files."""
        lines, nl, real = read_real()
        # emission decisions turn into fields and files
        drafts = copy.deepcopy(self.drafts)
        files = {}
        for ek, e in self.emission.items():
            src, tile = ek.split(":")
            tile = int(tile)
            mat = "#%05d" % tile
            name = es.file_name(mat)
            d = drafts.setdefault(mat, {})
            cur = self.effective(mat, real)
            st = e.get("status")
            if st == "accepted":
                png = self.emission_png(src, tile, e["method"], e["params"])
                files[name] = png
                if png is None:		# whole surface / nothing chosen as the method
                    if e["method"] == "full":
                        d.setdefault("emissive", cur.get("emissive") or 1.0)
                        d["emissive_full"] = 1
                    elif e["method"] == "none":
                        d["emissive"] = 0.0
                else:
                    d.setdefault("emissive", cur.get("emissive") or 1.0)
                    d["emissive_full"] = 0
            elif st == "full":
                files[name] = None
                d.setdefault("emissive", cur.get("emissive") or 1.0)
                d["emissive_full"] = 1
            elif st == "rejected":
                files[name] = None
                d["emissive"] = 0.0
            elif st == "draft":		# not decided, but shown in the game as set up now
                png = self.emission_png(src, tile, e["method"], e["params"])
                files[name] = png
                if e["method"] == "full":
                    d.setdefault("emissive", cur.get("emissive") or 1.0)
                    d["emissive_full"] = 1
                elif e["method"] == "none":
                    d["emissive"] = 0.0
                else:
                    d.setdefault("emissive", cur.get("emissive") or 1.0)
                    d["emissive_full"] = 0
        keys = set(k for k, v in drafts.items() if v)
        out = []
        for ln in lines:
            p = parse_line(ln)
            if p and p[1] in keys:
                continue
            out.append(ln)
        for key in sorted(keys):
            f = dict(real.get(key, {}))
            for k, v in drafts[key].items():
                if v is None:
                    f.pop(k, None)
                else:
                    f[k] = v
            out += render_key(key, inherit_groups(key, f, real, drafts))
        return nl.join(out) + nl, files, keys

    def changes(self):
        _, _, real = read_real()
        out = []
        for key, d in self.drafts.items():
            for k, v in d.items():
                out.append({"key": key, "field": k, "from": real.get(key, {}).get(k), "to": v})
        for ek, e in self.emission.items():
            if e.get("status") != "draft":
                out.append({"key": "#%05d" % int(ek.split(":")[1]), "field": "emission decision", "from": None, "to": e.get("status")})
            else:
                out.append({"key": "#%05d" % int(ek.split(":")[1]), "field": "emission (" + e["method"] + ")", "from": None, "to": "draft"})
        return out

    def dirty_keys(self):
        k = {key for key, d in self.drafts.items() if d}
        k |= {"#%05d" % int(e.split(":")[1]) for e in self.emission}
        return k


S = Session()


def to_game(path, req, timeout=60):
    r = urllib.request.Request(GAME + path, data=json.dumps(req).encode(), headers={"Content-Type": "application/json"})
    return json.load(urllib.request.urlopen(r, timeout=timeout))


def push_to_game():
    text, files, _ = S.compose()
    try:
        to_game("/compose", {"materials": text, "emission": {n: (base64.b64encode(b).decode() if b else None) for n, b in files.items()}})
        return "live in the review game"
    except Exception as e:
        return "review game not reachable: %s" % e


def save():
    text, files, keys = S.compose()
    stamp = time.strftime("%Y%m%d-%H%M%S")
    os.makedirs(os.path.join(RTX, "backups"), exist_ok=True)
    if os.path.exists(MATERIALS):
        shutil.copyfile(MATERIALS, os.path.join(RTX, "backups", "materials-%s.txt" % stamp))
    open(MATERIALS, "w", encoding="utf-8", newline="").write(text)
    os.makedirs(LIVE, exist_ok=True)
    for name, data in files.items():
        p = os.path.join(LIVE, name)
        if data is None:
            if os.path.exists(p):
                os.remove(p)
        else:
            open(p, "wb").write(data)
    # emission decisions are remembered for the review lists
    for ek, e in S.emission.items():
        if e.get("status") in ("accepted", "full", "rejected"):
            r = es.store.review.setdefault(ek, {})
            r.update(status=e["status"], method=e["method"], params=e["params"], time=time.strftime("%Y-%m-%d %H:%M:%S"))
    json.dump(es.store.review, open(es.REVIEW, "w"), indent=1)
    n = len(keys)
    S.drafts.clear()
    S.emission.clear()
    S.undo.clear()
    S.redo.clear()
    S.png_cache.clear()
    msg = es.tell_game()
    push_to_game()
    return "saved %d material(s); backup backups/materials-%s.txt. Your game: %s" % (n, stamp, msg)


# ---------------------------------------------------------------- views of the data

def surface_texture(key):
    """The texture a surface key shows, from the level's map: "@E4L1:w537.4" -> "#04300"."""
    m = re.fullmatch(r"@([^:]+):(w|s)(\d+)\.(\w)", key)
    maps = MAPS
    if not m or m.group(1) not in maps:
        return None
    d = maps[m.group(1)]
    i = int(m.group(3))
    if m.group(2) == "w":
        if i >= len(d["walls"]):
            return None
        w = d["walls"][i]
        return w["overtex"] if m.group(4) == "4" and w["overtex"] else w["tex"]
    if i >= len(d["sectors"]):
        return None
    return d["sectors"][i]["floortex" if m.group(4) == "f" else "ceiltex"]


def looks(f):
    tags = []
    if (f.get("ss.metalness") or 0) >= 0.5:
        tags.append("metal")
    if (f.get("ss.transmission") or 0) >= 0.5:
        tags.append("glass")
    if (f.get("ss.coat") or 0) >= 0.3 or f.get("puddles"):
        tags.append("wet")
    if f.get("ss.specular_roughness") is not None and f["ss.specular_roughness"] < 0.3 and "metal" not in tags:
        tags.append("glossy")
    if f.get("displace"):
        tags.append("relief")
    return tags


def listing(src):
    _, _, real = read_real()
    items = es.store.listing(src)
    dirty = S.dirty_keys()
    surf_count = {}
    for key in real:
        if key.startswith("@"):
            t = surface_texture(key)
            if t:
                surf_count[t] = surf_count.get(t, 0) + 1
    for it in items:
        f = S.effective(it["material"], real)
        it["edited"] = bool(real.get(it["material"]))
        it["dirty"] = it["material"] in dirty
        it["looks"] = looks(f)
        it["surface_edits"] = surf_count.get(it["material"], 0)
        e = S.emission.get(it["key"])
        if e and e.get("status") not in (None, "draft"):
            it["status"] = e["status"]
            it["group"] = e["status"]
    return items


def item(src, tile):
    _, _, real = read_real()
    e = es.store.entry(src, tile)
    mat = e["material"]
    surfaces = sorted(k for k in real if k.startswith("@") and surface_texture(k) == mat)
    em = S.emission.get(e["key"])
    if em:
        e["method"], e["params"] = em["method"], em["params"]
        e["status"] = em["status"] if em["status"] != "draft" else e["status"]
    return {**e, "real": real.get(mat, {}), "draft": S.drafts.get(mat, {}), "surfaces": surfaces,
            "emission_draft": em}


def surface(key):
    _, _, real = read_real()
    tex = surface_texture(key)
    return {"key": key, "texture": tex, "real": real.get(key, {}), "draft": S.drafts.get(key, {}),
            "texture_real": real.get(tex, {}) if tex else {}, "texture_draft": S.drafts.get(tex, {}) if tex else {}}


def per_surface_list():
    _, _, real = read_real()
    out = []
    for key in sorted(k for k in real if k.startswith("@")):
        out.append({"key": key, "texture": surface_texture(key), "fields": sorted(real[key].keys()),
                    "dirty": key in S.dirty_keys()})
    for key in sorted(k for k in S.drafts if k.startswith("@") and k not in real):
        out.append({"key": key, "texture": surface_texture(key), "fields": [], "dirty": True})
    return out


def state():
    return {"dirty": len(S.dirty_keys()), "changes": S.changes(), "undo": len(S.undo), "redo": len(S.redo)}


# ---------------------------------------------------------------- HTTP

class Handler(es.Handler):
    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = {k: v[0] for k, v in urllib.parse.parse_qs(u.query).items()}
        try:
            if u.path == "/":
                return self.send(200, open(PAGE, "rb").read(), "text/html; charset=utf-8")
            if u.path == "/api/schema":
                return self.json({"ss": SS, "presets": presets(), "other": OTHER})
            if u.path == "/api/list":
                with lock:
                    return self.json(listing(q.get("src", "hrp")))
            if u.path == "/api/item":
                with lock:
                    return self.json(item(q["src"], int(q["tile"])))
            if u.path == "/api/surface":
                with lock:
                    return self.json(surface(q["key"]))
            if u.path == "/api/surfaces":
                with lock:
                    return self.json(per_surface_list())
            if u.path == "/api/state":
                with lock:
                    return self.json(state())
            if u.path == "/api/game_selection":
                try:
                    sel = json.load(urllib.request.urlopen(GAME + "/selection", timeout=5))
                except Exception as ex:
                    return self.json({"error": str(ex)})
                for x in sel.get("selected") or []:		# a pick by name carries no texture: work it out
                    if not x.get("texture"):
                        k = x.get("key") or ""
                        x["texture"] = k if k.startswith("#") else (surface_texture(k) or "")
                return self.json(sel)
        except Exception as ex:
            import traceback
            traceback.print_exc()
            return self.send(500, str(ex).encode(), "text/plain")
        return es.Handler.do_GET(self)		# images, patches, colour picks, the emission review's own endpoints

    def do_POST(self):
        u = urllib.parse.urlparse(self.path)
        body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0)) or 0) or b"{}")
        try:
            with lock:
                if u.path == "/api/set":
                    # {keys, fields: {field: value|null}, mode: set|mul, gesture}
                    S.push(body.get("gesture"))
                    _, _, real = read_real()
                    for key in body["keys"]:
                        d = S.drafts.setdefault(key, {})
                        cur = S.effective(key, real)
                        for f, v in body["fields"].items():
                            if body.get("mode") == "mul" and v is not None:
                                base = cur.get(f)
                                if base is None:
                                    base = SSD[f[3:]]["default"] if f.startswith("ss.") else (OTHER.get(f) or 1.0)
                                v = [x * v for x in base] if isinstance(base, list) else base * v
                            if real.get(key, {}).get(f) == v:
                                d.pop(f, None)		# back to what is saved: no longer a change
                            else:
                                d[f] = v
                        if not d:
                            S.drafts.pop(key)
                    return self.json({**state(), "game": push_to_game()})
                if u.path == "/api/emission":
                    # {keys: ["hrp:150"], status?, method?, params?}
                    S.push(body.get("gesture"))
                    for k in body["keys"]:
                        src, tile = k.split(":")
                        e = es.store.entry(src, int(tile))
                        cur = S.emission.get(k) or {"status": "draft", "method": e["method"], "params": e["params"]}
                        for f in ("method", "params"):
                            if f in body:
                                cur[f] = body[f]
                        if body.get("status") == "pending":		# Reset: forget the emission draft
                            S.emission.pop(k, None)
                            continue
                        if "status" in body:
                            cur["status"] = body["status"]
                        if cur["method"] == "glow" and not e["has_glow"]:
                            cur["method"] = "detect"
                        S.emission[k] = cur
                    return self.json({**state(), "game": push_to_game()})
                if u.path == "/api/revert":
                    S.push()
                    keys = body.get("keys")
                    if keys is None:
                        S.drafts.clear()
                        S.emission.clear()
                    else:
                        for k in keys:
                            if body.get("fields"):
                                for f in body["fields"]:
                                    S.drafts.get(k, {}).pop(f, None)
                                if not S.drafts.get(k):
                                    S.drafts.pop(k, None)
                            else:
                                S.drafts.pop(k, None)
                                for ek in [e for e in S.emission if "#%05d" % int(e.split(":")[1]) == k]:
                                    S.emission.pop(ek)
                    return self.json({**state(), "game": push_to_game()})
                if u.path in ("/api/undo", "/api/redo"):
                    a, b = (S.undo, S.redo) if u.path == "/api/undo" else (S.redo, S.undo)
                    if a:
                        b.append(S.snapshot())
                        S.drafts, S.emission = a.pop()
                        S.gesture = None
                    return self.json({**state(), "game": push_to_game()})
                if u.path == "/api/save":
                    return self.json({**state(), "message": save()})
                if u.path == "/api/save_preset":
                    # {name, key}: what the key shows now (saved + drafts), as a preset of your own
                    _, _, real = read_real()
                    f = inherit_groups(body["key"], S.effective(body["key"], real), real, S.drafts)
                    save_preset(body["name"], preset_values(f))
                    return self.json({"ok": True, "presets": presets()})
                if u.path == "/api/goto":
                    try:
                        return self.json(to_game("/goto", {"material": body["material"], "step": body.get("step", 0)}, 180))
                    except Exception as ex:
                        return self.json({"ok": False, "message": "the review game is not running (tools/emission_preview.py): %s" % ex})
        except Exception as ex:
            import traceback
            traceback.print_exc()
            return self.json({"ok": False, "error": str(ex)}, 500)
        return es.Handler.do_POST(self)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8796)
    a = ap.parse_args()
    es.store = es.Store(False)
    print("Standard Surface parameters from the renderer:", len(SS), flush=True)

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
    srv = Server(("127.0.0.1", a.port), Handler)
    push_to_game()
    print("ready: http://127.0.0.1:%d/" % a.port, flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
