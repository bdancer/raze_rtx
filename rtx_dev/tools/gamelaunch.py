# Shared launch arguments for the test harnesses, kept identical to dev.bat:
# E1L1, easy skill, god mode, full inventory.
#
# Tests additionally run against their own config file. Sharing the real one
# means a test value can be written back on a clean exit and silently become
# the next session's setting.
import os

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
EXE = os.path.join(ROOT, "build", "Release", "raze.exe")
GRP = os.path.join(ROOT, "gamedata", "DUKE3D.GRP")
OUT = os.path.join(ROOT, "selftest_out")
TEST_CFG = os.path.join(OUT, "selftest.ini")


def seed_config():
    """Copies the user's config once so the backend selection and keybinds
    match; after that the tests read and write only their own copy."""
    os.makedirs(OUT, exist_ok=True)
    if os.path.exists(TEST_CFG):
        return
    user_ini = os.path.join(os.environ["USERPROFILE"], "Documents", "My Games", "Raze", "raze.ini")
    if os.path.exists(user_ini):
        import shutil
        shutil.copyfile(user_ini, TEST_CFG)


def park_config(path, w=1288, h=758):
    """Makes a test config open its window windowed and right of every monitor.

    Placing the window off screen after it appears is too late: a config
    copied from the user's has vid_fullscreen=true, so the game first took a
    whole monitor and flashed on the user's screen. The window position is
    read when the window is made; a negative one means "centre", so the spot
    is right of the desktop, not above it. Rewritten before every launch, as
    the game saves where it was moved to.
    """
    import ctypes
    u = ctypes.windll.user32
    pos = {"vid_fullscreen": "false", "win_maximized": "false",
           "win_x": u.GetSystemMetrics(76) + u.GetSystemMetrics(78) + 200,     # right of the virtual desktop
           "win_y": max(u.GetSystemMetrics(77), 0) + 100, "win_w": w, "win_h": h,
           # In the file, not only as +cvars: those arrive after the window is made,
           # and the pointer was taken for the whole load (2026-12-14).
           "i_nostealfocus": "true", "use_mouse": "false",
           # Never uncapped: it runs the GPU and its fan flat out. A run that measures
           # speed passes +vid_vsync 0 +vid_maxfps 0 itself.
           "vid_vsync": "true", "vid_maxfps": 60}
    lines = open(path, encoding="utf-8", errors="replace").read().splitlines()
    seen = set()
    for i, line in enumerate(lines):
        key = line.split("=", 1)[0]
        if key in pos:
            lines[i] = "%s=%s" % (key, pos[key])
            seen.add(key)
    if seen != set(pos):
        raise RuntimeError("%s has no %s: the window would open on screen" % (path, sorted(set(pos) - seen)))
    with open(path, "w", encoding="utf-8") as f:
        f.writelines(line + "\n" for line in lines)


def base_args(isolated_config=True):
    """The dev.bat launch, optionally against the isolated config."""
    seed_config()
    args = [EXE, "-nosetup", "-nologo", "-iwad", GRP, "-map", "E1L1", "-s", "1"]
    if isolated_config:
        park_config(TEST_CFG)
        args += ["-config", TEST_CFG, "-offscreen"]     # the window opens where park_config put it
    # via atlevel: plain +godon / +give execute during startup, before the map
    # exists, and are rejected with "Not in a singleplayer game"
    args += ["+atlevel", "godon; give all"]
    return args


def rt_args(dlss=True, editor=False):
    """Pins every archived cvar that changes what is rendered: a previous
    session's saved value silently invalidates a comparison."""
    return [
        "+d3d12_rt", "1",
        "+d3d12_rt_level_env", "0",
        "+d3d12_rt_static_cache", "0",	# unfinished; a test that turns it on must not leave it on	# never read or write the user's per-level settings
        "+d3d12_rt_dlss", "1" if dlss else "0",
        "+d3d12_rt_editor", "1" if editor else "0",
        "+d3d12_rt_mode", "0",
        "+d3d12_rt_bounces", "1",
        "+d3d12_rt_light_samples", "2",
        "+d3d12_rt_sky_samples", "2",
        "+d3d12_rt_sky", "5",
        "+d3d12_rt_hdri_scale", "1",
        "+d3d12_rt_ambient", "0",
        "+d3d12_rt_skyseal", "1",
    ]
