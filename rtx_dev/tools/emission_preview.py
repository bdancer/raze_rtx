"""The review game: a copy of the game in a window on the left monitor, which
the emission review page drives. Picking a texture there takes the camera to a
place where it is used, framed whole; Next / Previous step through every place
in every level; any change of a texture's emission shows at once.

    uv run --no-project --with pillow tools/emission_preview.py [--port 8785]

The window never takes the focus by itself. Click into it to walk around:
god mode, all weapons and ammo, no monsters, no sound.

It is a separate copy (selftest_out/iso_preview) with its own rtx/ folder and
command file, so a game you play from build/Release is never touched, and
drafts never reach the real materials.txt or emission/ folder: every change
starts again from a fresh copy of the real ones plus the one draft.

    GET  /status
    POST /goto   {material, step}      step 0: first place, +1 / -1: next / previous
    POST /apply  {material, png (base64) | null, emissive, full, glow}   a draft, shown at once
    POST /revert                       back to the real files
"""
import argparse
import base64
import ctypes
import ctypes.wintypes as wt
import http.server
import json
import math
import os
import re
import shutil
import socketserver
import sys
import threading
import time

ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))	# monitor rects in real pixels

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gamelaunch
import rtxlink
import duke_maps

ROOT = gamelaunch.ROOT
SRC = os.path.join(ROOT, "build", "Release")
ISO = os.path.join(ROOT, "selftest_out", "iso_preview")
gamelaunch.EXE = os.path.join(ISO, "raze.exe")
rtxlink.RTX = os.path.join(ISO, "rtx")
rtxlink.CMD = os.path.join(rtxlink.RTX, "command.txt")
rtxlink.STATE = os.path.join(rtxlink.RTX, "state.json")
rtxlink.MAP = os.path.join(rtxlink.RTX, "map.json")
import record_showcase as r
import dlss_check

user32 = ctypes.windll.user32
lock = threading.Lock()
proc = None
MAPS = duke_maps.all_maps()
LEVELS = sorted(MAPS, key=duke_maps.level_order)
cursor = {}			# material -> index into its places
EYE = 40.0			# Duke's eye above his feet


# ---------------------------------------------------------------- the game

def copy_game():
    exe = os.path.join(ISO, "raze.exe")
    if not os.path.exists(exe) or os.path.getmtime(exe) < os.path.getmtime(os.path.join(SRC, "raze.exe")):
        shutil.rmtree(ISO, ignore_errors=True)
        shutil.copytree(SRC, ISO, ignore=shutil.ignore_patterns(
            "*.pdb", "*.bak", "*.bak-*", "*.pfm.bak", "sky_*.pfm", "crash", "*.log", "command.txt", "state.json",
            "emission_proposals", "materials.before*"))
    sync_lights()


written = {"mtime": 0.0, "text": None}	# what this script last wrote to the copy's materials.txt, and when


def split_lines(text):
    return [ln for ln in text.replace("\r\n", "\n").split("\n") if ln]


def keep_game_edits():
    """Edits made with the in-game editor in the review game are saved to the
    copy's materials.txt. They are real edits: the lines that changed there
    since this script last wrote it go into the real file (drafts from the web
    editor are in both versions, so they are not carried over)."""
    iso = os.path.join(ISO, "rtx", "materials.txt")
    if written["text"] is None or not os.path.exists(iso) or os.path.getmtime(iso) <= written["mtime"] + 0.5:
        return False
    now = split_lines(open(iso, encoding="utf-8").read())
    before = split_lines(written["text"])
    added = [ln for ln in now if ln not in set(before)]
    removed = set(before) - set(now)
    if not added and not removed:
        return False
    real_path = os.path.join(SRC, "rtx", "materials.txt")
    raw = open(real_path, encoding="utf-8", newline="").read()
    nl = "\r\n" if "\r\n" in raw else "\n"
    real = [ln for ln in split_lines(raw) if ln not in removed]
    real += [ln for ln in added if ln not in set(real)]
    shutil.copyfile(real_path, real_path + ".before-review-game")
    open(real_path, "w", encoding="utf-8", newline="").write(nl.join(real) + nl)
    written["mtime"] = time.time()
    print("kept %d changed line(s) from the review game's editor in the real materials.txt" % (len(added) + len(removed)), flush=True)
    return True


def write_copy(materials_text, emission):
    """The copy's lights: the given materials.txt, the real emission textures,
    and the drafted ones ({file: png bytes, or None to have none})."""
    keep_game_edits()
    path = os.path.join(ISO, "rtx", "materials.txt")
    open(path, "w", encoding="utf-8", newline="").write(materials_text)
    written["mtime"], written["text"] = time.time(), materials_text
    dst = os.path.join(ISO, "rtx", "emission")
    shutil.rmtree(dst, ignore_errors=True)
    os.makedirs(dst, exist_ok=True)
    src = os.path.join(SRC, "rtx", "emission")
    if os.path.isdir(src):
        for f in os.listdir(src):
            if f.endswith(".png"):
                shutil.copyfile(os.path.join(src, f), os.path.join(dst, f))
    for f, data in (emission or {}).items():
        target = os.path.join(dst, os.path.basename(f))
        if data is None:
            if os.path.exists(target):
                os.remove(target)
        else:
            open(target, "wb").write(data)


def sync_lights():
    keep_game_edits()
    write_copy(open(os.path.join(SRC, "rtx", "materials.txt"), encoding="utf-8", newline="").read(), {})


def left_monitor():
    """Work area of the monitor left of the primary one (the leftmost large one)."""
    mons = []

    class MI(ctypes.Structure):
        _fields_ = [("cbSize", wt.DWORD), ("rcMonitor", wt.RECT), ("rcWork", wt.RECT), ("dwFlags", wt.DWORD)]
    CB = ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HMONITOR, wt.HDC, ctypes.POINTER(wt.RECT), wt.LPARAM)

    def cb(h, dc, rc, l):
        mi = MI()
        mi.cbSize = ctypes.sizeof(MI)
        user32.GetMonitorInfoW(h, ctypes.byref(mi))
        w = mi.rcWork
        mons.append((w.left, w.top, w.right - w.left, w.bottom - w.top, mi.dwFlags & 1))
        return True
    user32.EnumDisplayMonitors(None, None, CB(cb), 0)
    primary = [m for m in mons if m[4]][0]
    left = [m for m in mons if m[0] < primary[0] and m[3] >= 700]
    return max(left, key=lambda m: m[0]) if left else primary		# the nearest one on the left


def show_window(hwnd):
    x, y, w, h = left_monitor()[:4]
    # The right half of the left monitor, next to the main screen; the left half
    # stays free. As wide as that half, a 16:9 picture, centred in its height.
    hx, hw = x + w // 2, w - w // 2
    user32.SetWindowPos(hwnd, None, hx, y, hw, h, 0x0014)	# NOZORDER | NOACTIVATE
    win, cli = wt.RECT(), wt.RECT()
    user32.GetWindowRect(hwnd, ctypes.byref(win))
    user32.GetClientRect(hwnd, ctypes.byref(cli))
    frame_w, frame_h = (win.right - win.left) - cli.right, (win.bottom - win.top) - cli.bottom
    ch = (hw - frame_w) * 9 // 16
    oh = min(h, ch + frame_h)
    user32.SetWindowPos(hwnd, None, hx, y + (h - oh) // 2, hw, oh, 0x0014)
    user32.ShowWindow(hwnd, 4)				# SW_SHOWNOACTIVATE: on screen, never brought in front


def start():
    global proc
    proc = r.start(level="E4L1", extra=[
        "-nomonsters", "+use_mouse", "1", "+rtx_cleanview", "0", "+r_drawweapon", "1", "+hud_size", "5", "+cl_crosshair", "1", "+d3d12_background_fps", "10",
        "+atlevel", "godon; give all; give ammo"])
    show_window(rtxlink.window(pid=proc.pid))


def current_level():
    try:
        return rtxlink.state().get("map")
    except Exception:
        return None


def load_level(lv):
    if current_level() == lv:
        return
    rtxlink.send("map %s" % lv, timeout=30)
    t0 = time.time()
    while time.time() - t0 < 90:
        time.sleep(0.5)
        try:
            st = rtxlink.state()
            if st.get("map") == lv and (st.get("scene") or {}).get("captured_tris"):
                break
        except Exception:
            pass
    rtxlink.send("godon", "give all", "give ammo")


# ---------------------------------------------------------------- places

def seg_cross(p, q, a, b):
    d = lambda u, v, w: (v[0] - u[0]) * (w[1] - u[1]) - (v[1] - u[1]) * (w[0] - u[0])
    d1, d2, d3, d4 = d(a, b, p), d(a, b, q), d(p, q, a), d(p, q, b)
    return (d1 > 0) != (d2 > 0) and (d3 > 0) != (d4 > 0)


class Level:
    def __init__(self, lv):
        self.lv, d = lv, MAPS[lv]
        self.walls, self.secs = d["walls"], d["sectors"]
        self.solid = [(w["x1"], w["y1"], w["x2"], w["y2"], w["i"]) for w in self.walls if w["nextsector"] < 0]

    def sector_at(self, x, y):
        for s in self.secs:
            c = False
            for wi in s["walls"]:
                w = self.walls[wi]
                if (w["y1"] > y) != (w["y2"] > y) and x < (w["x2"] - w["x1"]) * (y - w["y1"]) / (w["y2"] - w["y1"]) + w["x1"]:
                    c = not c
            if c:
                return s
        return None

    def clear(self, p, q, skip):
        return not any(seg_cross(p, q, (a, b), (c, d)) for a, b, c, d, i in self.solid if i != skip)

    def view_from(self, tx, ty, tz, nx, ny, need, skip):
        """The farthest point up to `need` in front of the target that is inside the level and sees it."""
        best = None
        t = 12.0
        while t <= need:
            x, y = tx + nx * t, ty + ny * t
            s = self.sector_at(x, y)
            if s is None or not self.clear((x, y), (tx + nx, ty + ny), skip) or s["floorz"] - s["ceilingz"] < EYE + 4:
                if best:
                    break
            else:
                best = (x, y, s)
            t += 8.0
        return best

    def places(self, mat):
        out = []
        hfov, vfov = math.radians(45), math.radians(29)
        for w in self.walls:
            if mat not in (w["tex"], w["overtex"]) or "sector" not in w:
                continue
            S = self.secs[w["sector"]]
            L = math.hypot(w["x2"] - w["x1"], w["y2"] - w["y1"])
            if L < 4:
                continue
            if w["nextsector"] < 0 or w["overtex"] == mat:
                top, bot = S["ceilingz"], S["floorz"]
                if w["nextsector"] >= 0:
                    N = self.secs[w["nextsector"]]
                    top, bot = max(S["ceilingz"], N["ceilingz"]), min(S["floorz"], N["floorz"])
            else:
                N = self.secs[w["nextsector"]]
                parts = [(N["floorz"], S["floorz"]), (S["ceilingz"], N["ceilingz"])]
                top, bot = max(parts, key=lambda p: p[1] - p[0])
            H = bot - top
            if H < 2:
                continue
            mx, my = (w["x1"] + w["x2"]) / 2, (w["y1"] + w["y2"]) / 2
            dx, dy = (w["x2"] - w["x1"]) / L, (w["y2"] - w["y1"]) / L
            for nx, ny in ((-dy, dx), (dy, -dx)):
                s = self.sector_at(mx + nx * 2, my + ny * 2)
                if s is not None and s["i"] == S["i"]:
                    break
            else:
                nx, ny = -dy, dx
            need = min(1400.0, max(48.0, (L / 2) / math.tan(hfov) * 1.15, (H / 2) / math.tan(vfov) * 1.15))
            v = self.view_from(mx, my, (top + bot) / 2, nx, ny, need, w["i"])
            if not v:
                continue
            x, y, cs = v
            dist = math.hypot(mx - x, my - y)
            eye = cs["floorz"] - EYE
            pitch = math.degrees(math.atan2((top + bot) / 2 - eye, dist))
            out.append({"level": self.lv, "where": "wall %d" % w["i"], "size": L * H, "x": x, "y": y, "feet": cs["floorz"],
                        "sector": cs["i"], "yaw": math.degrees(math.atan2(my - y, mx - x)), "pitch": max(-60, min(60, pitch)),
                        "fits": dist >= need * 0.8})
        for s in self.secs:
            for part in ("floor", "ceil"):
                if s[part + "tex"] != mat or s[part + "sky"]:
                    continue
                pts = [(self.walls[i]["x1"], self.walls[i]["y1"]) for i in s["walls"]]
                cx, cy = sum(p[0] for p in pts) / len(pts), sum(p[1] for p in pts) / len(pts)
                if self.sector_at(cx, cy) is not s:
                    continue
                far = max(pts, key=lambda p: math.hypot(p[0] - cx, p[1] - cy))
                x, y = cx + (far[0] - cx) * 0.8, cy + (far[1] - cy) * 0.8
                if self.sector_at(x, y) is not s:
                    x, y = cx, cy
                dist = max(16.0, math.hypot(cx - x, cy - y))
                eye = s["floorz"] - EYE
                target = s["floorz"] if part == "floor" else s["ceilingz"]
                span = max(max(p[0] for p in pts) - min(p[0] for p in pts), max(p[1] for p in pts) - min(p[1] for p in pts))
                out.append({"level": self.lv, "where": "%s of sector %d" % ("floor" if part == "floor" else "ceiling", s["i"]),
                            "size": span * span, "x": x, "y": y, "feet": s["floorz"], "sector": s["i"],
                            "yaw": math.degrees(math.atan2(cy - y, cx - x)),
                            "pitch": max(-60, min(60, math.degrees(math.atan2(target - eye, dist)))), "fits": True})
        out.sort(key=lambda p: (not p["fits"], -p["size"]))
        return out


_levels = {}
_places = {}


def places(mat):
    """Every place in every level, the level being played first."""
    if mat not in _places:
        res = []
        for lv in LEVELS:
            if lv not in _levels:
                _levels[lv] = Level(lv)
            res += _levels[lv].places(mat)
        _places[mat] = res
    cur = current_level()
    return sorted(_places[mat], key=lambda p: p["level"] != cur)


def goto(mat, step):
    pl = places(mat)
    if not pl:
        return {"ok": False, "message": "not used in any level"}
    key = mat
    i = 0 if step == 0 and key not in cursor else (cursor.get(key, 0) + step) % len(pl)
    # stay on the same place when re-picked, unless asked to move
    p = pl[i]
    cursor[key] = i
    load_level(p["level"])
    rtxlink.send("rtx_warpto %g %g %g %g %g %d" % (p["x"], p["y"], p["feet"], p["yaw"], p["pitch"], p["sector"]))
    return {"ok": True, "index": i, "count": len(pl), "level": p["level"], "where": p["where"],
            "levels": sorted({q["level"] for q in pl}, key=duke_maps.level_order)}


# ---------------------------------------------------------------- drafts

def apply(req):
    material = req["material"]
    name = re.sub(r"[^A-Za-z0-9_.-]", "_", material.lstrip("#")) + ".png"
    sync_lights()
    em = os.path.join(ISO, "rtx", "emission", name)
    if req.get("png"):
        open(em, "wb").write(base64.b64decode(req["png"]))
    elif req.get("no_texture") and os.path.exists(em):
        os.remove(em)
    if "emissive" in req:
        path = os.path.join(ISO, "rtx", "materials.txt")
        text = open(path, encoding="utf-8", newline="").read()
        nl = "\r\n" if "\r\n" in text else "\n"
        q = '"%s"' % material
        lines = [ln for ln in text.split(nl) if ln and not ln.startswith("emissive %s " % q) and not ln.startswith("glow %s " % q)]
        if req.get("emissive") is not None:
            lines.append("emissive %s %g 1 1 1 %d" % (q, req["emissive"], 1 if req.get("full") else 0))
            if req.get("glow") is not None:
                lines.append("glow %s %g" % (q, req["glow"]))
        open(path, "w", encoding="utf-8", newline="").write(nl.join(lines) + nl)
    written["mtime"], written["draft"] = time.time(), {"material": material}
    rtxlink.send("rtx_load", "rtx_emission_reload")
    return {"ok": True}


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def reply(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path.startswith("/status"):
            return self.reply({"running": bool(proc and proc.poll() is None), "level": current_level()})
        if self.path.startswith("/selection"):		# what is picked / aimed at in the review game
            try:
                st = rtxlink.state(max_age=10)
                sel = st.get("selection") or {}
                edited = keep_game_edits()
                return self.reply({"map": st.get("map"), "editor": sel.get("editor_open"), "hover": sel.get("hover"),
                                   "hover_surface": sel.get("hover_surface"),
                                   "selected": [{"key": x.get("key"), "texture": x.get("texture")} for x in sel.get("selected") or []],
                                   "game_edits": edited})
            except Exception as e:
                return self.reply({"error": str(e)})
        self.reply({"error": "not found"}, 404)

    def do_POST(self):
        try:
            req = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")
            with lock:
                if not (proc and proc.poll() is None):
                    start()
                if self.path == "/goto":
                    return self.reply(goto(req["material"], int(req.get("step", 0))))
                if self.path == "/apply":
                    return self.reply(apply(req))
                if self.path == "/compose":		# the web editor's whole draft
                    write_copy(req["materials"], {f: (base64.b64decode(v) if v else None) for f, v in req.get("emission", {}).items()})
                    rtxlink.send("rtx_load", "rtx_emission_reload")
                    return self.reply({"ok": True, "game_edits": False})
                if self.path == "/revert":
                    sync_lights()
                    rtxlink.send("rtx_load", "rtx_emission_reload")
                    return self.reply({"ok": True})
            self.reply({"error": "not found"}, 404)
        except Exception as e:
            import traceback
            traceback.print_exc()
            self.reply({"ok": False, "message": str(e)}, 500)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8785)
    a = ap.parse_args()
    copy_game()
    start()

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
    srv = Server(("127.0.0.1", a.port), Handler)
    print("ready: review game on the left monitor, control on http://127.0.0.1:%d" % a.port, flush=True)
    try:
        srv.serve_forever()
    finally:
        if proc:
            dlss_check.stop(proc)


if __name__ == "__main__":
    main()
