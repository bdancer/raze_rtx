"""Every level in DUKE3D.GRP, read straight from its .MAP: sectors and walls in
the game's units, with the tiles they show. For finding where a texture is used.

    uv run --no-project tools/duke_maps.py 4300        lists the places tile 4300 appears

Build stores x/y in 1/16 of the game's units and z in 1/256 (and downwards);
these are converted, so the numbers match rtx/map.json and rtx_warpto.
"""
import json
import os
import struct
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
GRP = os.path.join(ROOT, "gamedata", "DUKE3D.GRP")
CACHE = os.path.join(ROOT, "selftest_out", "emission_service", "maps.json")


def grp_files():
    f = open(GRP, "rb")
    f.read(12)
    n = struct.unpack("<I", f.read(4))[0]
    entries, off = [], 16 + 16 * n
    for _ in range(n):
        nm, sz = struct.unpack("<12sI", f.read(16))
        entries.append((nm.split(b"\0")[0].decode("latin1").upper(), off, sz))
        off += sz
    return f, entries


def read_map(data):
    version, = struct.unpack_from("<i", data, 0)
    p = 4 + 12 + 2 + 2		# start position, angle, start sector
    ns, = struct.unpack_from("<H", data, p); p += 2
    sectors = []
    for i in range(ns):
        (wallptr, wallnum, cz, fz, cstat, fstat, cpic, cheinum, cshade, cpal, cxp, cyp,
         fpic, fheinum, fshade, fpal, fxp, fyp, vis, filler, lotag, hitag, extra) = struct.unpack_from("<hhiihhhhbBBBhhbBBBBBhhh", data, p)
        p += 40
        sectors.append({"i": i, "wallptr": wallptr, "wallnum": wallnum, "ceilingz": cz / 256.0, "floorz": fz / 256.0,
                        "ceiltex": "#%05d" % cpic, "floortex": "#%05d" % fpic,
                        "ceilsky": bool(cstat & 1), "floorsky": bool(fstat & 1)})
    nw, = struct.unpack_from("<H", data, p); p += 2
    walls = []
    for i in range(nw):
        x, y, point2, nextwall, nextsector, cstat, pic, overpic = struct.unpack_from("<iihhhhhh", data, p)
        p += 32
        walls.append({"i": i, "x": x / 16.0, "y": y / 16.0, "point2": point2, "nextsector": nextsector,
                      "tex": "#%05d" % pic, "overtex": "#%05d" % overpic if (cstat & 16 or cstat & 32) else ""})
    for s in sectors:
        for w in range(s["wallptr"], s["wallptr"] + s["wallnum"]):
            walls[w]["sector"] = s["i"]
    for w in walls:
        q = walls[w["point2"]]
        w["x1"], w["y1"], w["x2"], w["y2"] = w["x"], w["y"], q["x"], q["y"]
    for s in sectors:
        s["walls"] = list(range(s["wallptr"], s["wallptr"] + s["wallnum"]))
    return {"version": version, "sectors": sectors, "walls": walls}


def all_maps():
    if os.path.exists(CACHE) and os.path.getmtime(CACHE) > os.path.getmtime(GRP):
        return json.load(open(CACHE))
    f, entries = grp_files()
    maps = {}
    for nm, off, sz in entries:
        if nm.endswith(".MAP"):
            f.seek(off)
            try:
                maps[nm[:-4]] = read_map(f.read(sz))
            except Exception as e:
                print("skipped", nm, e)
    os.makedirs(os.path.dirname(CACHE), exist_ok=True)
    json.dump(maps, open(CACHE, "w"))
    return maps


def level_order(name):
    """E1L1 .. E4L11 first, in play order; other maps after."""
    import re
    m = re.fullmatch(r"E(\d)L(\d+)", name)
    return (0, int(m.group(1)), int(m.group(2))) if m else (1, 0, name)


if __name__ == "__main__":
    maps = all_maps()
    print(len(maps), "maps:", " ".join(sorted(maps, key=level_order)))
    if len(sys.argv) > 1:
        mat = "#%05d" % int(sys.argv[1])
        for lv in sorted(maps, key=level_order):
            d = maps[lv]
            w = [x["i"] for x in d["walls"] if mat in (x["tex"], x["overtex"])]
            f = [s["i"] for s in d["sectors"] if s["floortex"] == mat]
            c = [s["i"] for s in d["sectors"] if s["ceiltex"] == mat]
            if w or f or c:
                print(lv, "walls", len(w), "floors", len(f), "ceilings", len(c))
