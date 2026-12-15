# Raze RTX self-test harness.
#
# Launches the game, drives it with synthetic input, captures frames and the
# log, and checks the RT pipeline invariants that have bitten us before.
# Every RT measurement is taken against the stock raster renderer at the same
# camera, so "too bright" / "too dark" is judged against ground truth rather
# than a guessed constant.
#
#   capture-invariance   full-map capture: triangle/emissive/light-tree counts
#                        must not depend on the view direction
#   dlss-active          DLSS-RR feature actually created when requested
#   exposure-vs-raster   RT mean luminance within a sane band of raster, and
#                        not blown out, at every probe camera
#   temporal-stability   no global image shake (phase correlation over a
#                        burst); per-pixel temporal noise reported as info
#
# Usage:  uv run --with pillow,numpy tools/selftest.py [--keep]
# Exit 0 = all pass. Artifacts land in selftest_out/.

import ctypes
import ctypes.wintypes as wt
import json
import os
import re
import subprocess
import sys
import time

import numpy as np
from PIL import Image

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
EXE = os.path.join(ROOT, "build", "Release", "raze.exe")
GRP = os.path.join(ROOT, "gamedata", "DUKE3D.GRP")
LOG = os.path.join(os.environ["USERPROFILE"], "Documents", "My Games", "Raze", "raze.log")
OUT = os.path.join(ROOT, "selftest_out")

# Probe cameras on E1L1: (label, warptocoords args, F-key). Coordinates come
# from map analysis - 306 is the spawn ledge, 235 the theatre street. Each
# warp is bound to an F-key at launch: typing into the console is unreliable
# (a dropped backtick sends the whole command to the game as keybinds).
PROBES = [
    ("spawn", None, None),
    ("street", "warptocoords -1275 789 -636", 8),
    ("alley", "warptocoords -1477 1357 -636", 9),
]

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
kernel32 = ctypes.windll.kernel32
user32.SetProcessDPIAware()

# ---------------------------------------------------------------- win32 bits


def find_window(pid):
    result = []
    @ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    def enum_proc(hwnd, lparam):
        if user32.IsWindowVisible(hwnd):
            wpid = wt.DWORD()
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(wpid))
            if wpid.value == pid:
                result.append(hwnd)
        return True
    user32.EnumWindows(enum_proc, 0)
    return result[0] if result else None


def force_foreground(hwnd):
    for _ in range(10):
        if user32.GetForegroundWindow() == hwnd:
            return True
        fg = user32.GetForegroundWindow()
        fg_tid = user32.GetWindowThreadProcessId(fg, None)
        my_tid = kernel32.GetCurrentThreadId()
        user32.AttachThreadInput(my_tid, fg_tid, True)
        user32.BringWindowToTop(hwnd)
        user32.SetForegroundWindow(hwnd)
        user32.AttachThreadInput(my_tid, fg_tid, False)
        time.sleep(0.4)
    return user32.GetForegroundWindow() == hwnd


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG), ("biYPelsPerMeter", wt.LONG),
                ("biClrUsed", wt.DWORD), ("biClrImportant", wt.DWORD)]


def capture(hwnd):
    rect = wt.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(rect))
    w, h = rect.right, rect.bottom
    hdc = user32.GetDC(hwnd)
    memdc = gdi32.CreateCompatibleDC(hdc)
    bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
    gdi32.SelectObject(memdc, bmp)
    user32.PrintWindow(hwnd, memdc, 2)  # PW_RENDERFULLCONTENT
    bmi = BITMAPINFOHEADER()
    bmi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.biWidth = w
    bmi.biHeight = -h
    bmi.biPlanes = 1
    bmi.biBitCount = 32
    buf = ctypes.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(memdc, bmp, 0, h, buf, ctypes.byref(bmi), 0)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(memdc)
    user32.ReleaseDC(hwnd, hdc)
    arr = np.frombuffer(buf.raw, dtype=np.uint8).reshape(h, w, 4)[:, :, :3]
    return arr[:, :, ::-1].copy()  # BGR -> RGB


PUL = ctypes.POINTER(ctypes.c_ulong)


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [("wVk", ctypes.c_ushort), ("wScan", ctypes.c_ushort), ("dwFlags", ctypes.c_ulong),
                ("time", ctypes.c_ulong), ("dwExtraInfo", PUL)]


class INPUT(ctypes.Structure):
    class _U(ctypes.Union):
        _fields_ = [("ki", KEYBDINPUT), ("padding", ctypes.c_ubyte * 40)]
    _anonymous_ = ("u",)
    _fields_ = [("type", ctypes.c_ulong), ("u", _U)]


def send_scan(scan, up, ext=False):
    inp = INPUT()
    inp.type = 1
    inp.ki = KEYBDINPUT(0, scan, 8 | (2 if up else 0) | (1 if ext else 0), 0, None)
    user32.SendInput(1, ctypes.byref(inp), ctypes.sizeof(INPUT))


_focus_hwnd = None


def tap(scan, ext=False, hold=0.35, shift=False):
    # Path tracing at 4K runs at a few FPS, and the game samples input once
    # per frame: a short tap can fall entirely between two polls. Hold the
    # key across several frames and re-assert focus, or keystrokes vanish.
    if _focus_hwnd:
        force_foreground(_focus_hwnd)
    if shift:
        send_scan(0x2A, False)
    send_scan(scan, False, ext)
    time.sleep(hold)
    send_scan(scan, True, ext)
    if shift:
        send_scan(0x2A, True)
    time.sleep(0.25)


SC_F7 = 0x41
SC_RIGHT = 0x4D
SC_GRAVE = 0x29
SC_ENTER = 0x1C

SCANS = {"a": 0x1E, "b": 0x30, "c": 0x2E, "d": 0x20, "e": 0x12, "f": 0x21, "g": 0x22,
         "h": 0x23, "i": 0x17, "j": 0x24, "k": 0x25, "l": 0x26, "m": 0x32, "n": 0x31,
         "o": 0x18, "p": 0x19, "q": 0x10, "r": 0x13, "s": 0x1F, "t": 0x14, "u": 0x16,
         "v": 0x2F, "w": 0x11, "x": 0x2D, "y": 0x15, "z": 0x2C,
         "0": 0x0B, "1": 0x02, "2": 0x03, "3": 0x04, "4": 0x05, "5": 0x06, "6": 0x07,
         "7": 0x08, "8": 0x09, "9": 0x0A, " ": 0x39, "-": 0x0C, ".": 0x34}


SC_FKEY = {8: 0x42, 9: 0x43, 10: 0x44, 11: 0x57, 12: 0x58}	# F8..F12

# ------------------------------------------------------------------- metrics


def view_crop(frame):
    # central band: excludes HUD, weapon sprite and screen edges
    h, w = frame.shape[:2]
    return frame[int(h * 0.10):int(h * 0.62), int(w * 0.10):int(w * 0.90)]


def luminance_stats(frame):
    lum = view_crop(frame).astype(np.float32).mean(axis=2) / 255.0
    return {
        "mean": float(lum.mean()),
        "p95": float(np.percentile(lum, 95)),
        "blown_frac": float((lum > 0.97).mean()),
        "black_frac": float((lum < 0.02).mean()),
    }


def phase_shift(a, b):
    h, w = a.shape
    ch = cw = 1024
    ay = a[h // 2 - ch // 2:h // 2 + ch // 2, w // 2 - cw // 2:w // 2 + cw // 2]
    by = b[h // 2 - ch // 2:h // 2 + ch // 2, w // 2 - cw // 2:w // 2 + cw // 2]
    win = np.outer(np.hanning(ch), np.hanning(cw))
    fa = np.fft.rfft2(ay * win)
    fb = np.fft.rfft2(by * win)
    r = fa * np.conj(fb)
    r /= np.abs(r) + 1e-9
    corr = np.fft.irfft2(r, s=(ch * 2, cw * 2))
    peak = np.unravel_index(np.argmax(corr), corr.shape)
    dy, dx = peak[0] / 2.0, peak[1] / 2.0
    if dy > ch / 2: dy -= ch
    if dx > cw / 2: dx -= cw
    return dx, dy

# --------------------------------------------------------------------- tests


class Report:
    def __init__(self):
        self.results = []

    def check(self, name, ok, detail):
        self.results.append({"test": name, "ok": bool(ok), "detail": detail})
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}: {detail}")

    def info(self, name, detail):
        self.results.append({"test": name, "ok": None, "detail": detail})
        print(f"  [info] {name}: {detail}")

    @property
    def failed(self):
        return [r for r in self.results if r["ok"] is False]


def launch(rt_on, extra=()):
    if os.path.exists(LOG):
        try:
            os.remove(LOG)
        except OSError:
            pass
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import gamelaunch
    args = gamelaunch.base_args()
    if rt_on:
        args += gamelaunch.rt_args()
    else:
        args += ["+d3d12_rt", "0", "+d3d12_rt_dlss", "0", "+d3d12_rt_editor", "0"]
    args += ["+d3d12_rt_emissive", "100", "+bind", "f7", "d3d12_rt_info"]
    for _label, cmd, fkey in PROBES:
        if cmd:
            args += ["+bind", f"f{fkey}", cmd]
    args += list(extra)
    proc = subprocess.Popen(args, cwd=os.path.dirname(EXE))
    deadline = time.time() + 45
    hwnd = None
    while time.time() < deadline:
        time.sleep(1.0)
        hwnd = find_window(proc.pid)
        if hwnd and os.path.exists(LOG):
            log = open(LOG, errors="replace").read()
            if "E1L1" in log and (not rt_on or "path tracer initialized" in log):
                break
    if not hwnd:
        proc.kill()
        raise RuntimeError("game window never appeared")
    time.sleep(10)  # spawn animation + view settle
    global _focus_hwnd
    _focus_hwnd = hwnd
    force_foreground(hwnd)
    time.sleep(0.8)
    return proc, hwnd


def probe_all(hwnd, rt_on, rep, tag):
    """Captures every probe camera; returns {label: frame}."""
    frames = {}
    prev = None
    for label, cmd, fkey in PROBES:
        if cmd:
            # verify the warp actually happened - a dropped keystroke would
            # silently re-measure the previous camera and invalidate the run
            for attempt in range(4):
                tap(SC_FKEY[fkey])
                time.sleep(1.8)
                shot = capture(hwnd)
                if prev is None or float(np.abs(shot.astype(np.float32) -
                                               prev.astype(np.float32)).mean()) > 1.0:
                    break
            else:
                rep.check(f"{tag}-warp-{label}", False, "warp key never registered")
        if rt_on:
            tap(SC_F7)  # RT stats into the log
            time.sleep(0.6)
        frame = capture(hwnd)
        frames[label] = frame
        prev = frame
        Image.fromarray(frame).resize((960, 540)).save(os.path.join(OUT, f"{tag}_{label}.png"))
        s = luminance_stats(frame)
        rep.info(f"{tag}-{label}", f"mean {s['mean']:.3f} p95 {s['p95']:.3f} "
                                   f"blown {s['blown_frac']*100:.1f}% black {s['black_frac']*100:.1f}%")
    return frames


def main():
    os.makedirs(OUT, exist_ok=True)
    rep = Report()

    # ---- reference pass: stock raster renderer ----
    print("raster reference pass...")
    proc, hwnd = launch(rt_on=False)
    try:
        raster = probe_all(hwnd, False, rep, "raster")
    finally:
        proc.kill()
        time.sleep(2)

    # ---- ray traced pass ----
    print("ray traced pass...")
    proc, hwnd = launch(rt_on=True)
    try:
        rt_frames = probe_all(hwnd, True, rep, "rt")

        log = open(LOG, errors="replace").read()

        # capture invariance: turn the view, stats must not change
        tap(SC_F7)
        time.sleep(0.5)
        send_scan(SC_RIGHT, False, ext=True)
        time.sleep(0.9)
        send_scan(SC_RIGHT, True, ext=True)
        time.sleep(0.6)
        tap(SC_F7)
        time.sleep(0.6)
        log = open(LOG, errors="replace").read()

        stats = re.findall(r"RT frame: (\d+) triangles, \d+ materials, (\d+) emissive tris, "
                           r"(\d+) light-tree nodes", log)
        if len(stats) >= 2:
            (t1, e1, n1), (t2, e2, n2) = (tuple(map(int, s)) for s in stats[-2:])
            rep.check("capture-invariance",
                      abs(t1 - t2) / max(t1, 1) < 0.02 and e1 == e2 and n1 == n2,
                      f"tris {t1}/{t2} emissive {e1}/{e2} nodes {n1}/{n2}")
        else:
            rep.check("capture-invariance", False, f"expected 2 stat lines, got {len(stats)}")

        m = re.search(r"DLSS: Ray Reconstruction (\d+)x(\d+) -> (\d+)x(\d+)", log)
        rep.check("dlss-active", m is not None,
                  m.group(0) if m else "no DLSS feature-creation line in log")

        # exposure vs raster ground truth
        for label, _cmd, _fkey in PROBES:
            r = luminance_stats(raster[label])
            t = luminance_stats(rt_frames[label])
            ratio = t["mean"] / max(r["mean"], 1e-4)
            ok = 0.35 < ratio < 3.0 and t["blown_frac"] < 0.25
            rep.check(f"exposure-vs-raster-{label}", ok,
                      f"rt/raster mean ratio {ratio:.2f} (rt {t['mean']:.3f} vs raster {r['mean']:.3f}), "
                      f"rt blown {t['blown_frac']*100:.1f}%")

        # temporal stability
        burst = []
        for _ in range(8):
            burst.append(capture(hwnd).astype(np.float32).mean(axis=2))
            time.sleep(0.15)
        shifts = [phase_shift(burst[i - 1], burst[i]) for i in range(1, len(burst))]
        mags = [abs(dx) + abs(dy) for dx, dy in shifts]
        rep.check("temporal-shake", float(np.mean(mags)) < 0.6,
                  f"mean |shift| {np.mean(mags):.3f} px, max {np.max(mags):.2f} px")

        stack = np.stack([view_crop(f) for f in burst])
        rep.info("temporal-noise",
                 f"median per-pixel stddev {float(np.median(stack.std(axis=0))):.2f} (0-255)")
    finally:
        if "--keep" not in sys.argv:
            proc.kill()

    with open(os.path.join(OUT, "metrics.json"), "w") as f:
        json.dump(rep.results, f, indent=2)
    return rep


if __name__ == "__main__":
    rep = main()
    print()
    if rep.failed:
        print(f"SELFTEST FAILED: {len(rep.failed)} check(s) failed")
        sys.exit(1)
    print("SELFTEST PASSED")
    sys.exit(0)
