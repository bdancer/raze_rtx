# Records the showcase video for the landing page: E4L1 in the rain, with the
# displaced rock and ground, puddles, ripples and lightning.
#
# The playsim is frozen and advanced one tic per video frame (30 fps = the
# game's 30 tics a second), the camera is put exactly on a path each frame, the
# frame is given a few renders to settle and is then grabbed off-screen. So the
# video is smooth whatever the frame rate, and nothing ever takes the focus.
#
#   uv run --no-project --with pillow tools/record_showcase.py explore
#   uv run --no-project --with pillow tools/record_showcase.py shot x y z yaw pitch [name]
#   uv run --no-project --with pillow tools/record_showcase.py record [shot ...]
#   uv run --no-project --with pillow,numpy tools/record_showcase.py edit   -> site/assets
#
# Runs against a copy of the user's raze.ini (their look, nothing written back).
import math
import os
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dlss_check
import gamelaunch
import launch as launcher
import rtxlink

ROOT = gamelaunch.ROOT
OUT = os.path.join(ROOT, "selftest_out", "showcase")
HRP = os.path.join(ROOT, "gamedata", "hrp", "duke3d_hrp-r750.zip")
W, H = 1920, 1080
FPS = 30
SETTLE = 6          # renders per video frame before it is grabbed

# The camera path: (seconds, x, y, eye z, yaw, pitch) keys per shot, smoothly
# interpolated. Filled in from the explore views.
SHOTS = {
    # through the canyon in the storm, past the lightning, towards the west door
    "canyon": [(0, 300, 1360, -12, 200, -2), (10, 0, 1375, -12, 190, -2), (20, -210, 1240, -12, 180, -3)],
    # up to the IMF gate: its blue strips light the wet ground and the door plate
    "gate": [(0, -40, 1330, 0, 55, 6), (4, 0, 1340, 4, 60, 4), (8, 60, 1350, 10, 75, 2)],
    # the lower room behind the west door, lit by its two fires
    "fire": [(0, -545, 1415, 40, 330, -2), (5, -500, 1360, 40, 250, 2), (10, -450, 1320, 40, 165, 4)],
    # low over the wet ground: puddles, ripples, reflections
    "puddles": [(0, -170, 1340, 12, 330, 8), (8, -80, 1250, 8, 350, 6)],
    # rising out of the water towards the sky
    "rise": [(0, -150, 1330, 10, 330, 10), (7, -150, 1330, -200, 330, -20)],
    # the user's pick (2026-11-28, review game): standing still before the IMF building, 30 s of rain
    "imf": [(0, -131.75, 1324.19, -12, 5.59, 9.75), (30, -131.75, 1324.19, -12, 5.59, 9.75)],	# eye = feet (28) - 40
}


def start(extra=(), level="E4L1", monsters=False, skill=1):
    os.makedirs(OUT, exist_ok=True)
    cfg = os.path.join(OUT, "video.ini")
    shutil.copyfile(os.path.join(os.environ["USERPROFILE"], "Documents", "My Games", "Raze", "raze.ini"), cfg)
    gamelaunch.park_config(cfg, W + 16, H + 39)
    keep = dlss_check.user32.GetForegroundWindow()
    args = [gamelaunch.EXE, "-nosetup", "-nologo", "-offscreen", *([] if monsters else ["-nomonsters"]), "-iwad", gamelaunch.GRP, "-file", HRP,
            "-map", level, "-s", str(skill), "-config", cfg, "+atlevel", "godon", "+hud_messages", "0", "-width", str(W), "-height", str(H),
            
            "+cl_nostartscreens", "1", "+cl_loadingscreens", "0", "+showendoom", "0",
            "+i_pauseinbackground", "0", "+vid_activeinbackground", "1", "+i_soundinbackground", "1",
            "+snd_mastervolume", "0", "+snd_musicvolume", "0", "+snd_effectvolume", "0",
            "+i_nostealfocus", "1", "+use_mouse", "0", "+d3d12_background_fps", "30",
            "+d3d12_rt", "1", "+d3d12_rt_editor", "0", "+d3d12_rt_dlss", "5",
            "+d3d12_rt_player_model", "0", "+r_drawweapon", "0", "+cl_crosshair", "0", "+rtx_cleanview", "1",
            "+hud_size", "10", "+hw_models", "1",
            # The level's own environment from rtx/levels.txt, exactly as it
            # plays (a night storm). Nothing here changes an environment cvar,
            # so nothing is written back to that file.
            "+d3d12_rt_level_env", "1", "+d3d12_rt_flashlight", "0"] + list(extra)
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
    dlss_check.place_offscreen(hwnd, proc.pid, w=W + 16, h=H + 39)
    for _ in range(8):
        time.sleep(0.5)
        if keep and dlss_check.user32.GetForegroundWindow() != keep:
            launcher.restore_focus(keep)
    for _ in range(120):
        if os.path.exists(rtxlink.STATE) and os.path.getmtime(rtxlink.STATE) > started:
            st = rtxlink.state()
            if st.get("map") == level and (st.get("scene") or {}).get("captured_tris"):
                return proc
        time.sleep(0.5)
    proc.kill()
    raise RuntimeError("the level never came up")


_last_sector = [None]


def camera(x, y, z, yaw, pitch, *before):
    """Puts the eye at x, y, z. Commands in `before` go in the same batch, so a
    step's tic always runs after the placement, never sometimes before it."""
    s = rtxlink.sector_at(x, y, prefer_z=z + 40) or _last_sector[0]
    if s is None:
        raise RuntimeError("no sector at %.1f %.1f" % (x, y))
    _last_sector[0] = s     # a sliver between sectors is crossed in the one before it
    rtxlink.send(*before, "rtx_place %d %g %g %g %g %g" % (s["i"], x, y, yaw, pitch, z))


def grab(path, renders=SETTLE):
    # Renders happen on their own; waiting a few frame times lets DLSS settle.
    ms = max(rtxlink.state()["scene"].get("frame_ms", 30), 34)	# 34: capped at 30 fps in start()
    time.sleep(renders * ms / 1000.0)
    rtxlink._last_frame_digest = None
    img = rtxlink.frame(client_only=True)
    img.save(path)
    return img


def smooth(keys, t):
    """Catmull-Rom through the keys (seconds, values...), yaw unwrapped."""
    if t <= keys[0][0]:
        return keys[0][1:]
    if t >= keys[-1][0]:
        return keys[-1][1:]
    i = max(j for j in range(len(keys) - 1) if keys[j][0] <= t)
    p0, p1, p2, p3 = (keys[max(i - 1, 0)], keys[i], keys[i + 1], keys[min(i + 2, len(keys) - 1)])
    u = (t - p1[0]) / (p2[0] - p1[0])
    u = u * u * (3 - 2 * u) if len(keys) == 2 else u
    out = []
    for k in range(1, len(p1)):
        a, b, c, d = p0[k], p1[k], p2[k], p3[k]
        out.append(0.5 * (2 * b + (-a + c) * u + (2 * a - 5 * b + 4 * c - d) * u * u + (-a + 3 * b - 3 * c + d) * u ** 3))
    return out


_map = []
_level = rtxlink.level
rtxlink.level = lambda: _map[0] if _map else (_map.append(_level()) or _map[0])


def explore():
    proc = start()
    try:
        st = rtxlink.state()
        print("start", st["pos"], "yaw", st["yaw"], "sector", st["sector"])
        shutil.copyfile(rtxlink.MAP, os.path.join(OUT, "E4L1_map.json"))
        x, y, z = st["pos"]
        rtxlink.freeze(True)
        for yaw in range(0, 360, 45):
            camera(x, y, z, yaw, 0)
            grab(os.path.join(OUT, "explore_%03d.png" % yaw), 12)
    finally:
        dlss_check.stop(proc)


def shots(views):
    proc = start()
    try:
        rtxlink.freeze(True)
        for v in views:
            if isinstance(v, str):      # a console command between shots
                rtxlink.send(v)
                continue
            x, y, z, yaw, pitch = (float(a) for a in v[:5])
            camera(x, y, z, yaw, pitch)
            grab(os.path.join(OUT, "shot_%s.png" % (v[5] if len(v) > 5 else "%d_%d_%d_%d" % (x, y, yaw, pitch))), 14)
    finally:
        dlss_check.stop(proc)


def record(names):
    proc = start()
    try:
        rtxlink.freeze(True)
        for name in names:
            keys = SHOTS[name]
            d = os.path.join(OUT, "frames_" + name)
            if os.path.exists(os.path.join(d, "%05d.png" % (int(keys[-1][0] * FPS) - 1))):
                continue        # already recorded
            shutil.rmtree(d, ignore_errors=True)
            os.makedirs(d)
            n = int(keys[-1][0] * FPS)
            camera(*smooth(keys, 0), "d3d12_rt_clock 0")
            grab(os.path.join(d, "warm.png"), 40)
            t0 = time.time()
            for f in range(n):
                # The rain rings and the fire flicker run on the video's time,
                # not the real clock: a frame takes far longer to record than
                # 1/30 s, and on the real clock they jumped between frames.
                camera(*smooth(keys, f / FPS), "d3d12_rt_clock %g" % (f / FPS), "rtx_step 1")
                grab(os.path.join(d, "%05d.png" % f))
                if f % 30 == 0:
                    print("%s %d/%d  %.1fs" % (name, f, n, time.time() - t0), flush=True)
    finally:
        dlss_check.stop(proc)


def brightness(name):
    import numpy as np
    from PIL import Image
    d = os.path.join(OUT, "frames_" + name)
    n = len([f for f in os.listdir(d) if f[0].isdigit()])
    return [float(np.asarray(Image.open(os.path.join(d, "%05d.png" % f)).reduce(8)).mean()) for f in range(n)]


def edit(cut, crf=30, width=1600):
    """Cuts the shots into one film with short dissolves, plus the stills.

    cut: [(shot, first frame, frames)]. The storm window is chosen by the
    caller from brightness(): the strikes are the bright frames."""
    from PIL import Image
    site = os.path.join(ROOT, "raze", "rtx_dev", "site", "assets")
    parts, fade = [], 0.6
    for i, (name, first, count) in enumerate(cut):
        part = os.path.join(OUT, "part%d.mp4" % i)
        subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-framerate", str(FPS), "-start_number", str(first),
                        "-i", os.path.join(OUT, "frames_" + name, "%05d.png"), "-frames:v", str(count),
                        "-c:v", "libx264", "-crf", "12", "-preset", "fast", "-pix_fmt", "yuv420p", part], check=True)
        parts.append((part, count / FPS))
    inputs, chain, t, last = [], [], 0.0, "0:v"
    for i, (part, dur) in enumerate(parts):
        inputs += ["-i", part]
        if i:
            t += parts[i - 1][1] - fade
            chain.append("[%s][%d:v]xfade=transition=fade:duration=%g:offset=%g[v%d]" % (last, i, fade, t, i))
            last = "v%d" % i
    # fade in from and out to black, so the loop on the page restarts cleanly
    total = sum(d for _, d in parts) - fade * (len(parts) - 1)
    chain.append("[%s]fade=t=in:d=0.5,fade=t=out:st=%g:d=0.6,scale=%d:-2:flags=lanczos[out]" % (last, total - 0.6, width))
    film = os.path.join(site, "showcase.mp4")
    subprocess.run(["ffmpeg", "-y", "-loglevel", "error"] + inputs + ["-filter_complex", ";".join(chain), "-map", "[out]",
                    "-c:v", "libx264", "-crf", str(crf), "-preset", "slow", "-x264-params", "aq-mode=3", "-profile:v", "high", "-pix_fmt", "yuv420p",
                    "-movflags", "+faststart", "-an", film], check=True)
    print("film %.1fs, %.1f MB" % (total, os.path.getsize(film) / 1e6))


def still(name, frame, out, quality=82):
    from PIL import Image
    img = Image.open(os.path.join(OUT, "frames_" + name, "%05d.png" % frame)).convert("RGB")
    site = os.path.join(ROOT, "raze", "rtx_dev", "site", "assets")
    if out.endswith(".jpg"):
        img.save(os.path.join(site, out), quality=85)
    else:
        img.resize((1600, 900), Image.LANCZOS).save(os.path.join(site, out), quality=quality, method=6)


if __name__ == "__main__":
    cmd = sys.argv[1]
    if cmd == "explore":
        explore()
    elif cmd == "shot":
        views, cur = [], []
        for a in sys.argv[2:]:
            if a.startswith("+"):
                views.append(a[1:])
            else:
                cur.append(a)
                if len(cur) == 6:
                    views.append(cur)
                    cur = []
        shots(views)
    elif cmd == "record":
        record(sys.argv[2:] or list(SHOTS))
