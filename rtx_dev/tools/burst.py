# Records ~2 seconds of frames as fast as the capture path allows and
# reports how consecutive frames differ, with a STATIC camera.
#
# Distinguishes the three things that look alike on screen:
#   global shift    - the whole image translating (shake)
#   residual        - what is left after cancelling that shift (wobble)
#   flicker         - per-pixel temporal spread (floating noise)
# and prints a left-to-right profile so an artefact concentrated at the
# screen edges is visible as such.
#
# Usage: uv run --with pillow,numpy tools/burst.py <label> <warmup_s> [+cvar val ...]
import ctypes
import ctypes.wintypes as wt
import os
import subprocess
import sys
import time

import numpy as np
from PIL import Image

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
EXE = os.path.join(ROOT, "build", "Release", "raze.exe")
GRP = os.path.join(ROOT, "gamedata", "DUKE3D.GRP")
OUT = os.path.join(ROOT, "selftest_out")

label = sys.argv[1]
warmup = float(sys.argv[2])
extra = sys.argv[3:]
DURATION = 1.0

# Tests run against their own config file. Sharing the user's raze.ini means
# a test value can be written back on a clean exit and silently become the
# next session's setting - that is how sprite emission ended up pinned at the
# A/B value of 100.
TEST_CFG = os.path.join(OUT, "selftest.ini")

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
user32.SetProcessDPIAware()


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


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG), ("biYPelsPerMeter", wt.LONG),
                ("biClrUsed", wt.DWORD), ("biClrImportant", wt.DWORD)]


def make_capturer(hwnd):
    """Reuses the GDI objects so the capture loop runs as fast as possible."""
    rect = wt.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(rect))
    w, h = rect.right, rect.bottom
    hdc = user32.GetDC(hwnd)
    memdc = gdi32.CreateCompatibleDC(hdc)
    bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
    gdi32.SelectObject(memdc, bmp)
    bmi = BITMAPINFOHEADER()
    bmi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.biWidth = w
    bmi.biHeight = -h
    bmi.biPlanes = 1
    bmi.biBitCount = 32
    buf = ctypes.create_string_buffer(w * h * 4)

    def grab():
        user32.PrintWindow(hwnd, memdc, 2)  # PW_RENDERFULLCONTENT
        gdi32.GetDIBits(memdc, bmp, 0, h, buf, ctypes.byref(bmi), 0)
        return np.frombuffer(buf.raw, dtype=np.uint8).reshape(h, w, 4)[:, :, 2::-1].copy()

    return grab, w, h


def phase_shift(a, b):
    hh, ww = a.shape
    n = 1 << int(np.log2(min(hh, ww)))
    a, b = a[:n, :n], b[:n, :n]
    win = np.outer(np.hanning(n), np.hanning(n))
    r = np.fft.rfft2(a * win) * np.conj(np.fft.rfft2(b * win))
    r /= np.abs(r) + 1e-9
    corr = np.fft.irfft2(r, s=(n * 2, n * 2))
    peak = np.unravel_index(np.argmax(corr), corr.shape)
    dy, dx = peak[0] / 2.0, peak[1] / 2.0
    if dy > n / 2: dy -= n
    if dx > n / 2: dx -= n
    return dx, dy


sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gamelaunch

args = gamelaunch.base_args() + gamelaunch.rt_args() + extra
proc = subprocess.Popen(args, cwd=os.path.dirname(EXE))
deadline = time.time() + warmup + 30
hwnd = None
while time.time() < deadline:
    time.sleep(0.5)
    hwnd = find_window(proc.pid)
    if hwnd:
        break
    if proc.poll() is not None:
        print(f"{label}: game exited during startup (code {proc.returncode})")
        sys.exit(1)
if not hwnd:
    print("NO WINDOW"); proc.kill(); sys.exit(1)
# warmup is measured from when the window appears, so a slow start does not
# eat into the wait for the scripted crash sequence
time.sleep(warmup)

grab, w, h = make_capturer(hwnd)
frames, stamps = [], []
t0 = time.time()
while time.time() - t0 < DURATION:
    if proc.poll() is not None:
        print(f"{label}: ABORT - game exited"); sys.exit(2)
    frames.append(grab())
    stamps.append(time.time() - t0)
proc.kill()

os.makedirs(OUT, exist_ok=True)
view = (slice(int(h * 0.12), int(h * 0.56)), slice(int(w * 0.03), int(w * 0.97)))
gray = [f.astype(np.float32).mean(axis=2)[view] for f in frames]
stack = np.stack(gray)

# how many captures were actually distinct presented frames?
raw_diffs = [float(np.abs(gray[i] - gray[i - 1]).mean()) for i in range(1, len(gray))]
distinct = sum(1 for d in raw_diffs if d > 0.01)

print(f"\n{label}: {len(frames)} captures in {stamps[-1]:.2f}s "
      f"({len(frames)/max(stamps[-1],1e-3):.1f}/s), {distinct} differ from the previous one")

# The ImGui panel sits top-right and is bright grey; if it is up, the run is
# not measuring normal rendering and the numbers mean nothing.
panel = frames[0].astype(np.float32)[int(h * 0.02):int(h * 0.06), int(w * 0.78):int(w * 0.98)]
if panel.mean() > 40:
    print(f"  WARNING: editor panel appears to be open (top-right mean "
          f"{panel.mean():.0f}) - results are not representative")
if distinct == 0:
    print("  capture path returned identical images - cannot measure anything")
    sys.exit(3)

shifts, residuals = [], []
for i in range(1, len(gray)):
    if raw_diffs[i - 1] <= 0.01:
        continue
    dx, dy = phase_shift(gray[i - 1], gray[i])
    shifts.append(abs(dx) + abs(dy))
    aligned = np.roll(np.roll(gray[i], -int(round(dy)), 0), -int(round(dx)), 1)
    m = 32
    residuals.append(float(np.abs(aligned[m:-m, m:-m] - gray[i - 1][m:-m, m:-m]).mean()))

sd = stack.std(axis=0)
print(f"  global shift   mean {np.mean(shifts):6.3f} px   max {np.max(shifts):6.2f} px")
print(f"  residual       mean {np.mean(residuals):6.3f}      max {np.max(residuals):6.2f}")
print(f"  flicker (sd)   median {np.median(sd):6.2f}   p99 {np.percentile(sd,99):6.2f}   max {sd.max():6.2f}")
print(f"  pixels with sd>4: {(sd>4).mean()*100:.2f}%")

cols = sd.mean(axis=0)
nb = 10
edges = np.linspace(0, cols.size, nb + 1).astype(int)
print("  flicker left->right: " +
      "  ".join(f"{cols[edges[i]:edges[i+1]].mean():.2f}" for i in range(nb)))

# where are the unstable pixels? 3x6 grid, percentage of pixels with sd>4
gh, gw = sd.shape
print("  unstable %% by cell (top->bottom, left->right):")
for r in range(3):
    row = []
    for c in range(6):
        cell = sd[r * gh // 3:(r + 1) * gh // 3, c * gw // 6:(c + 1) * gw // 6]
        row.append(f"{(cell > 4).mean()*100:5.2f}")
    print("    " + " ".join(row))

# pure flicker map: log-scaled so low-level noise stays visible next to spikes
heat = np.log1p(sd) / np.log1p(max(sd.max(), 1e-3))
cmap = np.stack([np.clip(heat * 2.2, 0, 1),
                 np.clip(heat * 2.2 - 0.8, 0, 1),
                 np.clip(heat * 2.2 - 1.6, 0, 1)], axis=2)
Image.fromarray((cmap * 255).astype(np.uint8)).resize((1200, 560)).save(
    os.path.join(OUT, f"burst_{label}_flicker.png"))
Image.fromarray(frames[0]).resize((1200, 675)).save(os.path.join(OUT, f"burst_{label}_ref.png"))
print(f"  wrote selftest_out/burst_{label}_flicker.png (red = unstable)")
