# Captures every running Raze window (the user's included) without touching
# focus or input, and reports luminance stats plus a blown-out mask so an
# over-bright frame can be diagnosed from the user's actual position.
#
# Usage: uv run --with pillow,numpy tools/grab.py [outdir]
import ctypes
import ctypes.wintypes as wt
import os
import sys

import numpy as np
from PIL import Image

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
outdir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "selftest_out")
os.makedirs(outdir, exist_ok=True)

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
psapi = ctypes.windll.psapi
kernel32 = ctypes.windll.kernel32
user32.SetProcessDPIAware()


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG), ("biYPelsPerMeter", wt.LONG),
                ("biClrUsed", wt.DWORD), ("biClrImportant", wt.DWORD)]


def proc_name(pid):
    h = kernel32.OpenProcess(0x0410, False, pid)
    if not h:
        return ""
    buf = ctypes.create_unicode_buffer(260)
    psapi.GetModuleBaseNameW(h, None, buf, 260)
    kernel32.CloseHandle(h)
    return buf.value


def raze_windows():
    found = []
    @ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    def enum_proc(hwnd, lparam):
        if user32.IsWindowVisible(hwnd):
            pid = wt.DWORD()
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
            if proc_name(pid.value).lower() == "raze.exe":
                rect = wt.RECT()
                user32.GetClientRect(hwnd, ctypes.byref(rect))
                if rect.right > 400 and rect.bottom > 300:
                    found.append((hwnd, pid.value))
        return True
    user32.EnumWindows(enum_proc, 0)
    return found


def capture(hwnd):
    rect = wt.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(rect))
    w, h = rect.right, rect.bottom
    hdc = user32.GetDC(hwnd)
    memdc = gdi32.CreateCompatibleDC(hdc)
    bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
    gdi32.SelectObject(memdc, bmp)
    user32.PrintWindow(hwnd, memdc, 2)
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
    return np.frombuffer(buf.raw, dtype=np.uint8).reshape(h, w, 4)[:, :, 2::-1].copy()


wins = raze_windows()
if not wins:
    print("no Raze window found")
    sys.exit(1)

fg = user32.GetForegroundWindow()
for i, (hwnd, pid) in enumerate(wins):
    f = capture(hwnd)
    h, w, _ = f.shape
    view = f[int(h * 0.10):int(h * 0.62), int(w * 0.05):int(w * 0.95)]
    lum = view.astype(np.float32).mean(axis=2) / 255.0
    tag = f"pid{pid}" + ("_FOREGROUND" if hwnd == fg else "")
    print(f"{tag}: {w}x{h}  mean {lum.mean():.4f}  p50 {np.percentile(lum,50):.4f}  "
          f"p95 {np.percentile(lum,95):.4f}  blown(>0.97) {(lum>0.97).mean()*100:.1f}%  "
          f"black(<0.02) {(lum<0.02).mean()*100:.1f}%")
    Image.fromarray(f).resize((1280, int(1280 * h / w))).save(
        os.path.join(outdir, f"grab_{tag}.png"))
    # mask of blown-out pixels, to show WHERE it is over-bright
    mask = (view.astype(np.float32).mean(axis=2) / 255.0 > 0.97)
    over = np.zeros_like(view)
    over[..., 0] = np.where(mask, 255, view[..., 0] // 3)
    over[..., 1] = view[..., 1] // 3
    over[..., 2] = view[..., 2] // 3
    Image.fromarray(over).resize((1280, int(1280 * over.shape[0] / over.shape[1]))).save(
        os.path.join(outdir, f"grab_{tag}_blown.png"))
    print(f"  wrote grab_{tag}.png and grab_{tag}_blown.png")
