# Measures DLSS Ray Reconstruction in the running game, and checks what it is fed.
#
#   measure <label>   brightness and temporal stability at fixed viewpoints
#   check             asserts on the guide buffers, the history resets and
#                     object motion, each with a control that must differ
#
# Runs windowed against the test config and never takes the focus or the
# pointer. The state file launch.py resumes from is put back afterwards.
#
# Usage: uv run --no-project --with pillow,numpy tools/dlss_check.py measure before
import ctypes
import ctypes.wintypes
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gamelaunch
import launch as launcher
import rtxlink

OUT = gamelaunch.OUT
user32 = ctypes.windll.user32
VIEW = (0.08, 0.70, 0.03, 0.97)     # top, bottom, left, right: clear of the HUD


def place_offscreen(hwnd, pid, w=1288, h=758):
    """Parks a test window above every monitor, never activated.

    It still renders and PrintWindow still captures it, but it is nowhere the
    user can see or click - test runs took the mouse while they sat on screen.
    Above, not to the left: parked left of the desktop, Windows pulled the
    window back onto the leftmost monitor (it has a different DPI), where the
    user could see it. Checked after placing, and placed again if it moved.
    """
    if not launcher.owned_by(hwnd, pid):
        return
    left = user32.GetSystemMetrics(76)          # SM_XVIRTUALSCREEN
    top = user32.GetSystemMetrics(77)           # SM_YVIRTUALSCREEN
    for _ in range(5):
        user32.SetWindowPos(hwnd, None, left, top - h - 400, w, h, 0x0014)  # NOZORDER | NOACTIVATE
        user32.ShowWindow(hwnd, 4)              # SW_SHOWNOACTIVATE: drawn, never in front
        time.sleep(0.3)
        rect = ctypes.wintypes.RECT()
        user32.GetWindowRect(hwnd, ctypes.byref(rect))
        if rect.bottom <= top:                  # entirely above the desktop
            return
    print("place_offscreen: the window keeps coming back on screen (bottom %d, desktop top %d)" % (rect.bottom, top))


def start(extra=()):
    keep = user32.GetForegroundWindow()
    args = gamelaunch.base_args() + gamelaunch.rt_args() + [
        "+showendoom", "0", "+i_pauseinbackground", "0", "+vid_activeinbackground", "1",
        "+i_soundinbackground", "1", "+snd_mastervolume", "0", "+snd_musicvolume", "0",
        "+snd_effectvolume", "0", "+i_nostealfocus", "1", "+use_mouse", "0",
        "+d3d12_dlss_rr_preset", "5", "+d3d12_rt_accum", "1",
        "-width", "1280", "-height", "720"] + list(extra)
    si = subprocess.STARTUPINFO()
    si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    si.wShowWindow = 7      # SW_SHOWMINNOACTIVATE
    started = time.time()
    proc = subprocess.Popen(args, cwd=os.path.dirname(gamelaunch.EXE), startupinfo=si)
    hwnd = None
    for _ in range(120):
        time.sleep(0.5)
        hwnd = rtxlink.window(pid=proc.pid)
        if hwnd:
            break
    if not hwnd:
        proc.kill()
        raise RuntimeError("the game did not open a window")
    rtxlink.send("vid_fullscreen 0", timeout=30)
    time.sleep(1.5)
    hwnd = rtxlink.window(pid=proc.pid) or hwnd
    rtxlink.FRAME_PID = proc.pid
    place_offscreen(hwnd, proc.pid)
    for _ in range(8):
        time.sleep(0.5)
        if keep and user32.GetForegroundWindow() != keep:
            launcher.restore_focus(keep)
    for _ in range(120):
        if os.path.exists(rtxlink.STATE) and os.path.getmtime(rtxlink.STATE) > started:
            st = rtxlink.state()
            if st.get("map") and (st.get("scene") or {}).get("captured_tris"):
                return proc
        time.sleep(0.5)
    proc.kill()
    raise RuntimeError("the level never came up")


def stop(proc):
    try:
        rtxlink.send("quit", timeout=5)
        proc.wait(10)
    except Exception:
        proc.kill()


def grab():
    rtxlink._last_frame_digest = None   # identical frames are legitimate here
    img = rtxlink.frame()
    if img is None:
        raise RuntimeError("the game window is gone")
    return np.asarray(img, dtype=np.float32)


def crop(a):
    h, w = a.shape[:2]
    t, b, l, r = VIEW
    return a[int(h * t):int(h * b), int(w * l):int(w * r)]


def luma(a):
    return a[..., 0] * 0.2126 + a[..., 1] * 0.7152 + a[..., 2] * 0.0722


def viewpoints():
    """Three fixed places: where the level starts, and two rooms of the map."""
    st = rtxlink.state()
    out = [("start", None)]
    lv = rtxlink.level()
    rooms = []
    for s in lv["sectors"]:
        ring = [lv["walls"][w] for w in s["walls"] if w < len(lv["walls"])]
        if len(ring) < 6:
            continue
        x = sum(w["x1"] for w in ring) / len(ring)
        y = sum(w["y1"] for w in ring) / len(ring)
        height = s["floorz"] - s["ceilingz"]
        found = rtxlink.sector_at(x, y, prefer_z=s["floorz"])
        if height > 40 and found and found["i"] == s["i"]:
            rooms.append((s["i"], x, y))
    for k, frac in enumerate((0.35, 0.7)):
        out.append(("room%d" % (k + 1), rooms[int(len(rooms) * frac)]))
    return st, out


def go(where, yaw=90.0):
    if where is not None:
        rtxlink.place(where[0], where[1], where[2], yaw)
    rtxlink.freeze(False)
    time.sleep(1.0)
    rtxlink.freeze(True)
    time.sleep(3.0)


def measure(label, extra=()):
    proc = start(extra)
    results = {}
    try:
        _, views = viewpoints()
        from PIL import Image
        for name, where in views:
            go(where)
            t0 = time.time()
            e0 = counters()[0]
            frames = [crop(grab()) for _ in range(24)]
            dt = time.time() - t0
            time.sleep(0.5)
            rate = (counters()[0] - e0) / (time.time() - t0)
            stack = np.stack([luma(f) for f in frames])
            step = 8
            h, w = stack.shape[1:]
            small = stack[:, :h - h % step, :w - w % step]
            small = small.reshape(len(frames), h // step, step, w // step, step).mean(axis=(2, 4))
            results[name] = {
                "mean_luma": round(float(stack.mean()), 3),
                "flicker": round(float(stack.std(axis=0).mean()), 4),
                "boil_8px": round(float(small.std(axis=0).mean()), 4),
                "captures_per_s": round(len(frames) / dt, 1),
                "evaluations_per_s": round(rate, 1),
            }
            Image.fromarray(frames[-1].astype(np.uint8)).save(
                os.path.join(OUT, "dlss_%s_%s.png" % (label, name)))
            print(name, results[name], flush=True)
    finally:
        stop(proc)
    with open(os.path.join(OUT, "dlss_%s.json" % label), "w") as f:
        json.dump(results, f, indent=1)


def counters():
    """(evaluations, history resets, frames in the still-camera average)."""
    for attempt in range(20):
        try:
            s = rtxlink.state().get("scene") or {}
            return s.get("dlss_evaluations", 0), s.get("dlss_resets", 0), s.get("still_frames", 0)
        except (rtxlink.NotRunning, OSError, ValueError):
            time.sleep(0.05)    # caught between the game's delete and rename
    raise rtxlink.NotRunning("the state file stopped appearing")


def settled_counters():
    time.sleep(1.5)     # the state file is rewritten a few times a second
    return counters()


def moved_fraction(img, threshold=16):
    """Share of the view whose motion exceeds threshold (16 = half a pixel).

    Clear of the title bar along the top, and of the right edge, where the HUD
    lists the ammunition."""
    view = crop(img)
    view = view[8:, :int(view.shape[1] * 0.88)]
    return float((view[..., :2].max(axis=2) > threshold).mean())


def spawn_movers(st):
    """Puts enemies in front of the player, facing it, so something walks."""
    lv_yaw = math.radians(st["yaw"])
    x, y, z = st["pos"]
    placed = 0
    for dist in (120, 180, 240):
        for side in (-50, 50):
            px = x + math.cos(lv_yaw) * dist - math.sin(lv_yaw) * side
            py = y + math.sin(lv_yaw) * dist + math.cos(lv_yaw) * side
            s = rtxlink.sector_at(px, py, prefer_z=z)
            if s:
                rtxlink.send("spawn LIZTROOP 0 257 %d %d %d %d"
                             % ((st["yaw"] + 180) % 360, px, py, s["floorz"]))
                placed += 1
    return placed


def check():
    from PIL import Image
    results = []

    def report(name, ok, detail):
        results.append({"check": name, "ok": bool(ok), "detail": detail})
        print("%-4s %-26s %s" % ("ok" if ok else "FAIL", name, detail), flush=True)

    proc = start(["+r_drawweapon", "0", "+cl_crosshair", "0"])
    try:
        st, views = viewpoints()
        rooms = [w for _, w in views if w]
        go(None)

        # A still camera: every motion vector is exactly zero.
        rtxlink.cvar("d3d12_rt_dlss_view", 1)
        time.sleep(1.0)
        img = grab()
        moved = moved_fraction(img, threshold=2)
        report("still-camera-motion", moved < 0.001, "%.4f%% of pixels above 0.06 px" % (moved * 100))
        Image.fromarray(img.astype(np.uint8)).save(os.path.join(OUT, "dlss_guide_motion_still.png"))

        # The guide buffers the integration guide gives values for.
        rtxlink.cvar("d3d12_rt_dlss_view", 2)
        time.sleep(0.7)
        albedo = grab()
        grey = (np.abs(crop(albedo) - 127.5).max(axis=2) <= 1.5)
        report("sky-albedo-is-half", grey.mean() > 0.005, "%.1f%% of the view is (0.5, 0.5, 0.5)" % (grey.mean() * 100))
        Image.fromarray(albedo.astype(np.uint8)).save(os.path.join(OUT, "dlss_guide_albedo.png"))
        rtxlink.cvar("d3d12_rt_dlss_view", 0)

        # The still-camera average runs, and d3d12_rt_accum turns it off.
        def longest_still():
            best = 0
            for _ in range(10):
                time.sleep(0.25)
                best = max(best, counters()[2])
            return best
        on = longest_still()
        rtxlink.cvar("d3d12_rt_accum", 0)
        off = longest_still()
        rtxlink.cvar("d3d12_rt_accum", 1)
        report("still-average", on >= 8 and off <= 1, "%d frames averaged, %d with it off" % (on, off))

        # History survives a still camera and a small step, and not a teleport.
        _, r0, _ = settled_counters()
        time.sleep(1.0)
        _, r1, _ = settled_counters()
        report("no-reset-when-still", r1 == r0, "%d resets" % (r1 - r0))
        rtxlink.place(st["sector"], st["pos"][0] + 8, st["pos"][1], st["yaw"])
        _, r2, _ = settled_counters()
        report("no-reset-on-small-move", r2 == r1, "%d resets" % (r2 - r1))
        rtxlink.place(*rooms[0], 90.0)
        _, r3, _ = settled_counters()
        report("reset-on-teleport", r3 == r2 + 1, "%d resets" % (r3 - r2))
        rtxlink.cvar("d3d12_rt_dlss_cut", 1000000)
        rtxlink.place(*rooms[1], 90.0)
        _, r4, _ = settled_counters()
        rtxlink.cvar("d3d12_rt_dlss_cut", 128)
        report("teleport-control", r4 == r3, "%d resets with the limit raised" % (r4 - r3))
        rtxlink.cvar("d3d12_rt_dlss", 0)
        time.sleep(1.0)
        rtxlink.cvar("d3d12_rt_dlss", 1)
        _, r5, _ = settled_counters()
        report("reset-on-rearm", r5 == r4 + 1, "%d resets" % (r5 - r4))

        # Something walks under a still camera: its pixels move, the rest do not.
        rtxlink.place(st["sector"], st["pos"][0], st["pos"][1], st["yaw"])
        rtxlink.freeze(False)
        time.sleep(1.0)
        st = rtxlink.state()
        placed = spawn_movers(st)
        time.sleep(2.0)

        def motion_sample(enabled, n=20):
            rtxlink.cvar("d3d12_rt_motion", enabled)
            time.sleep(0.4)
            imgs = [grab() for _ in range(n)]
            shares = [moved_fraction(i) for i in imgs]
            return float(np.median(shares)), imgs[int(np.argmax(shares))]

        rtxlink.cvar("d3d12_rt_dlss_view", 1)
        on1, on_img = motion_sample(1)
        off, off_img = motion_sample(0)
        on2, _ = motion_sample(1)
        rtxlink.cvar("d3d12_rt_dlss_view", 0)
        on = max(on1, on2)
        report("object-motion", 0.0005 < on < 0.3 and off < on * 0.1,
               "%d spawned; %.3f%% of pixels moving with it on, %.3f%% off" % (placed, on * 100, off * 100))
        Image.fromarray(on_img.astype(np.uint8)).save(os.path.join(OUT, "dlss_guide_motion_on.png"))
        Image.fromarray(off_img.astype(np.uint8)).save(os.path.join(OUT, "dlss_guide_motion_off.png"))

        # What the motion tracking costs, in frames per second.
        def rate(enabled):
            rtxlink.cvar("d3d12_rt_motion", enabled)
            e0, _, _ = settled_counters()
            t0 = time.time()
            time.sleep(4.0)
            return (counters()[0] - e0) / (time.time() - t0)
        rates = [rate(1), rate(0), rate(1), rate(0)]
        print("     frames/s with motion tracking %.1f, without %.1f"
              % ((rates[0] + rates[2]) / 2, (rates[1] + rates[3]) / 2), flush=True)
    finally:
        stop(proc)
    with open(os.path.join(OUT, "dlss_check.json"), "w") as f:
        json.dump(results, f, indent=1)
    failed = [r["check"] for r in results if not r["ok"]]
    print("FAILED: %s" % ", ".join(failed) if failed else "all checks passed")
    return 1 if failed else 0


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ("measure", "check"):
        print("usage: dlss_check.py measure <label> | check")
        return 2
    if rtxlink.window():
        print("a game is already running; quit it first")
        return 2
    os.makedirs(OUT, exist_ok=True)
    backup = os.path.join(tempfile.gettempdir(), "raze_rtx_state_backup.json")
    had_state = os.path.exists(rtxlink.STATE)
    if had_state:
        shutil.copyfile(rtxlink.STATE, backup)
    try:
        if sys.argv[1] == "measure":
            measure(sys.argv[2], sys.argv[3:])
            return 0
        return check()
    finally:
        if had_state:
            shutil.copyfile(backup, rtxlink.STATE)


if __name__ == "__main__":
    sys.exit(main())
