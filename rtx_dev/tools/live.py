# Measures the running session in place, without reproducing anything.
#
# Reproducing a reported spot from coordinates does not work in this map:
# E1L1 stacks rooms at identical x/y/z and only the sector tells them apart,
# and the sector cannot be reliably restored. So instead of moving a fresh
# instance to where the player was, this drives the session the player is
# already in - settings go through rtx/command.txt, frames come back through
# PrintWindow - so nothing has to be reproduced and no window steals focus.
#
# Usage: uv run --with pillow,numpy tools/live.py <label> "<cvar cmds>" [box.json]
import ctypes
import ctypes.wintypes as wt
import json
import os
import sys
import time

import numpy as np
from PIL import Image

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
CMD = os.path.join(ROOT, "build", "Release", "rtx", "command.txt")
STATE = os.path.join(ROOT, "build", "Release", "rtx", "state.json")
OUT = os.path.join(ROOT, "selftest_out")

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
user32.SetProcessDPIAware()


class BMI(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG),
                ("biYPelsPerMeter", wt.LONG), ("biClrUsed", wt.DWORD),
                ("biClrImportant", wt.DWORD)]


def find_raze():
    """The game's window, identified by the process that owns it.

    Matching on the title text picked up a terminal that had the project's
    name in it, so identity comes from the process instead.
    """
    return rtxlink.window()


def grab(hwnd):
    r = wt.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(r))
    w, h = r.right, r.bottom
    hdc = user32.GetDC(hwnd)
    memdc = gdi32.CreateCompatibleDC(hdc)
    bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
    gdi32.SelectObject(memdc, bmp)
    user32.PrintWindow(hwnd, memdc, 2)
    bmi = BMI()
    bmi.biSize = ctypes.sizeof(BMI)
    bmi.biWidth, bmi.biHeight = w, -h
    bmi.biPlanes, bmi.biBitCount = 1, 32
    buf = ctypes.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(memdc, bmp, 0, h, buf, ctypes.byref(bmi), 0)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(memdc)
    user32.ReleaseDC(hwnd, hdc)
    return Image.frombytes("RGB", (w, h), buf.raw, "raw", "BGRX")


def send(cmds):
    with open(CMD, "w") as f:
        f.write(cmds.replace(";", chr(10)) + chr(10))
    # The game consumes the file on its next tic; wait for it to disappear so a
    # frame is never captured before the setting has been applied.
    for _ in range(40):
        time.sleep(0.25)
        if not os.path.exists(CMD):
            return True
    return False


def main():
    label, cmds = sys.argv[1], sys.argv[2]
    boxfile = sys.argv[3] if len(sys.argv) > 3 else None

    hwnd = find_raze()
    if not hwnd:
        print("no RAZE window")
        return 1
    if not send(cmds):
        print("%s: ABORT - the game never consumed the command file "
              "(is it running and unpaused?)" % label)
        return 2
    # Let the denoiser settle on the new lighting before measuring.
    time.sleep(4.0)
    img = grab(hwnd)
    os.makedirs(OUT, exist_ok=True)
    path = os.path.join(OUT, "live_%s.png" % label)
    img.save(path)

    a = np.asarray(img, dtype=np.float32) / 255.0
    lum = a @ np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
    print("%s: %s  whole-frame mean %.4f" % (label, cmds, lum.mean()))
    if boxfile:
        ann = json.load(open(boxfile))
        sw, sh = img.width / 3840.0, img.height / 2160.0
        for i, b in enumerate(ann["boxes"]):
            x1, y1, x2, y2 = b["box"]
            x1, x2 = int(x1 * sw) + 6, int(x2 * sw) - 6
            y1, y2 = int(y1 * sh) + 6, int(y2 * sh) - 6
            rgb = a[y1:y2, x1:x2].reshape(-1, 3).mean(0)
            print("  box %d mean %.4f  rgb %.3f/%.3f/%.3f | %s"
                  % (i, lum[y1:y2, x1:x2].mean(), rgb[0], rgb[1], rgb[2], b["note"][:44]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
