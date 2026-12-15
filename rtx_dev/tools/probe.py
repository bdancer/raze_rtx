# Warps an isolated instance to a recorded annotation position and captures a
# frame, once per cvar setting, then reports how bright the annotated boxes
# came out. Used to attribute illumination to a specific light source rather
# than guessing from a screenshot.
#
# Usage: uv run --with pillow,numpy tools/probe.py <annotation.json> <label> [+cvar val ...]
import ctypes
import ctypes.wintypes as wt
import json
import os
import subprocess
import sys
import time

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gamelaunch

ROOT = gamelaunch.ROOT
OUT = os.path.join(ROOT, "selftest_out")

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
user32.SetProcessDPIAware()


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG), ("biYPelsPerMeter", wt.LONG),
                ("biClrUsed", wt.DWORD), ("biClrImportant", wt.DWORD)]


def find_window(pid):
    found = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    def cb(hwnd, lparam):
        wpid = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(wpid))
        if wpid.value == pid and user32.IsWindowVisible(hwnd):
            r = wt.RECT()
            user32.GetClientRect(hwnd, ctypes.byref(r))
            if r.right > 200:
                found.append(hwnd)
        return True

    user32.EnumWindows(cb, 0)
    return found[0] if found else None


def grab(hwnd):
    r = wt.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(r))
    w, h = r.right, r.bottom
    hdc = user32.GetDC(hwnd)
    memdc = gdi32.CreateCompatibleDC(hdc)
    bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
    gdi32.SelectObject(memdc, bmp)
    user32.PrintWindow(hwnd, memdc, 2)
    bmi = BITMAPINFOHEADER()
    bmi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.biWidth, bmi.biHeight = w, -h
    bmi.biPlanes, bmi.biBitCount = 1, 32
    buf = ctypes.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(memdc, bmp, 0, h, buf, ctypes.byref(bmi), 0)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(memdc)
    user32.ReleaseDC(hwnd, hdc)
    return Image.frombytes("RGB", (w, h), buf.raw, "raw", "BGRX")


def main():
    ann_path, label = sys.argv[1], sys.argv[2]
    extra = sys.argv[3:]
    ann = json.load(open(ann_path))
    st = ann["state"]
    # Annotations recorded before rtx_warpto existed carry the stock command,
    # which arrives at the coordinates without re-linking the sector.
    st["warp"] = st["warp"].replace("warptocoords ", "rtx_warpto ", 1)
    snap = st.get("savegame")
    # Older annotations recorded the sector separately from the warp command.
    if len(st["warp"].split()) < 7 and "sector" in st:
        st["warp"] = "%s %d" % (st["warp"], st["sector"])

    args = gamelaunch.base_args()
    if snap:
        # A savegame restores position, sector and level state together; the
        # map argument would start a fresh level instead.
        i = args.index("-map")
        del args[i:i + 2]
        args += ["+load", snap]
    args += gamelaunch.rt_args(dlss=True, editor=False)

    # Replay the settings the frame was actually taken with. The isolated test
    # config is seeded once and then drifts from the real session - it had
    # sprite_emissive 100 against the session's 500 and auto_emissive 1 against
    # 2, which made fires five times too dim and dropped every world emissive.
    # Measurements taken that way describe a scene the user never saw.
    skip = {"d3d12_rt_editor", "d3d12_rt_muzzle_radius"}
    for name, value in sorted(st.get("cvars", {}).items()):
        if name in skip:
            continue
        args += ["+" + name, value]
    # One argv element, so the engine re-quotes it and the semicolonless
    # command survives; a leading '-' on the pitch would otherwise end the
    # +command at that argument.
    # rtx_where reports where the player actually ended up: a reproduction that
    # silently lands somewhere else makes every measurement meaningless, so the
    # position is verified rather than assumed.
    # Read the position back twice: once on arrival, and again just before the
    # frame is grabbed. A warp that lands correctly and then drifts - the
    # player falling because the spot is above the floor - looks identical to a
    # good reproduction if only the first reading is taken.
    if snap:
        args += ["+atlevel", "rtx_where; wait 240; rtx_where"]
    else:
        args += ["+atlevel", st["warp"] + "; rtx_where; wait 240; rtx_where"]
    # Its own log. The shared one is the user's evidence.
    log = os.path.join(OUT, "probe_%s.log" % label)
    args += ["+logfile", log]
    # A probe must not write the shared state file - the running session owns
    # it, and the annotation tool reads it.
    args += ["+rtx_statefile", "0"]
    args += extra

    os.makedirs(OUT, exist_ok=True)
    proc = subprocess.Popen(args, cwd=os.path.dirname(gamelaunch.EXE))
    try:
        hwnd = None
        for _ in range(60):
            time.sleep(1.0)
            hwnd = find_window(proc.pid)
            if hwnd:
                break
        if not hwnd:
            print(label + ": window never appeared")
            return 1
        # Let the map load, the warp fire (atlevel waits 35 tics) and the
        # accumulation settle.
        time.sleep(12.0)
        img = grab(hwnd)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except Exception:
            proc.kill()

    path = os.path.join(OUT, "probe_%s.png" % label)
    img.save(path)

    # Verify the reproduction before reporting a single number from it.
    want = [float(v) for v in st["warp"].split()[1:4]]
    want_sect = st.get("sector", -1)
    got, got_sect = None, None
    for line in open(log, "r", errors="replace"):
        if not line.startswith("rtx_where:"):
            continue
        # Skip the ones that report no level rather than a position; letting
        # them raise used to discard every good reading after them.
        f = line.split()
        try:
            got = [float(v) for v in f[1:4]]
            got_sect = int(f[-1])
        except ValueError:
            continue
    if got is None:
        print("%s: ABORT - the warp never reported back; position unverified" % label)
        return 2
    drift = max(abs(a - b) for a, b in zip(want, got))
    if drift > 1.0:
        print("%s: ABORT - asked for %s, landed at %s (off by %.1f units)"
              % (label, want, got, drift))
        return 2
    # Not a technicality: E1L1 has rooms stacked at identical x/y/z, and
    # landing in sector 177 instead of 180 put the camera outside in an alley
    # while the recording was inside a lit room. Matching coordinates prove
    # nothing on their own.
    if want_sect >= 0 and got_sect != want_sect:
        print("%s: ABORT - landed in sector %d, recorded sector was %d"
              % (label, got_sect, want_sect))
        return 2
    print("%s: verified at %s sector %s" % (label, got, got_sect))
    key = ("d3d12_rt_sprite_emissive", "d3d12_rt_auto_emissive", "d3d12_rt_emissive",
           "d3d12_rt_sky", "d3d12_rt_skyseal")
    print("%s: replayed %s" % (label, "  ".join(
        "%s=%s" % (k.replace("d3d12_rt_", ""), st["cvars"][k]) for k in key if k in st["cvars"])))

    a = np.asarray(img, dtype=np.float32) / 255.0
    lum = a @ np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
    sw, sh = img.width / 3840.0, img.height / 2160.0
    print("%s: %dx%d  whole-frame mean %.4f" % (label, img.width, img.height, lum.mean()))
    for i, b in enumerate(ann["boxes"]):
        x1, y1, x2, y2 = b["box"]
        x1, x2 = int(x1 * sw), int(x2 * sw)
        y1, y2 = int(y1 * sh), int(y2 * sh)
        region = lum[y1:y2, x1:x2]
        rgb = a[y1:y2, x1:x2].reshape(-1, 3).mean(0)
        print("  box %d mean %.4f  rgb %.3f/%.3f/%.3f  R/B %.2f  | %s"
              % (i, region.mean(), rgb[0], rgb[1], rgb[2],
                 rgb[0] / max(rgb[2], 1e-6), b["note"][:48]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
