# Starts the game without taking the keyboard focus away from whatever you are
# doing.
#
# Measuring never needed focus - commands go through a file and frames come
# back through PrintWindow - but *launching* did, because a new window takes
# the foreground. Over a long session that is dozens of interruptions. This
# remembers which window was in front, starts the game, and puts that window
# back once the game has one of its own.
#
# Usage: uv run --with pillow tools/launch.py [--fullscreen] [--sound] [--mouse]
#            [+cvar value ...]
# Muted, and never takes the focus or the pointer. Pass --sound to hear it,
# --mouse when the session is for a person to play rather than to measure.
import ctypes
import ctypes.wintypes as wt
import os
import json
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rtxlink

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
EXE = os.path.join(ROOT, "build", "Release", "raze.exe")
GRP = os.path.join(ROOT, "gamedata", "DUKE3D.GRP")

# The games this can launch. Raze identifies a game from its GRP, so picking
# one is a matter of pointing -iwad at the right file - the ray tracer itself
# has no game-specific code in it.
#
# "dir" is only needed when the data lives outside the project: Redneck Rampage
# keeps loose ART and CON files beside its GRP and will not start without them,
# so the folder goes on the search path with -j.
GAMES = {
    "duke": {
        "grp": GRP,
        "dir": None,
        "map": "E1L2",
    },
    "rr": {
        "grp": r"C:\Program Files (x86)\Steam\steamapps\common\Redneck Rampage\Redneck\REDNECK.GRP",
        "dir": r"C:\Program Files (x86)\Steam\steamapps\common\Redneck Rampage\Redneck",
        "map": "E1L1",
    },
}

# Which level a run starts on. Lighting work moved to E1L2, so every launch
# lands there rather than needing a map change afterwards - a map change also
# throws away the resumed position, which is the whole point of the resume.
DEFAULT_MAP = os.environ.get("RAZE_MAP", "E1L2")

user32 = ctypes.windll.user32
kernel32 = ctypes.windll.kernel32
user32.GetForegroundWindow.restype = wt.HWND
user32.SetForegroundWindow.argtypes = [wt.HWND]
user32.SetWindowPos.argtypes = [wt.HWND, wt.HWND, ctypes.c_int, ctypes.c_int,
                                ctypes.c_int, ctypes.c_int, ctypes.c_uint]


def launcher_hrp():
    """The pack's zip when the launcher has "High Resolution Pack" ticked, else None."""
    ini = os.path.join(os.environ["USERPROFILE"], "Documents", "My Games", "Raze", "raze.ini")
    vals = dict(l.strip().split("=", 1) for l in open(ini, encoding="utf-8", errors="replace") if "=" in l)
    if vals.get("launcher_hrp") != "true":
        return None
    path = vals.get("launcher_hrp_path") or os.path.join(ROOT, "gamedata", "hrp", "duke3d_hrp-r750.zip")
    return path if os.path.isfile(path) else None


def owned_by(hwnd, pid):
    """Whether a window belongs to a given process.

    Checked before moving or resizing anything: a window is only ours if the
    process we started owns it, whatever its title happens to say.
    """
    if not hwnd:
        return False
    owner = wt.DWORD()
    user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
    return owner.value == pid


def restore_focus(hwnd):
    """Puts a window back in front.

    SetForegroundWindow is refused outright unless the caller already owns the
    foreground - which is the whole problem here. Attaching to the foreground
    thread's input queue for the call is the sanctioned way round that.
    """
    fg = user32.GetForegroundWindow()
    if fg == hwnd:
        return
    me = kernel32.GetCurrentThreadId()
    other = user32.GetWindowThreadProcessId(fg, None)
    attached = other and other != me and user32.AttachThreadInput(me, other, True)
    try:
        user32.SetForegroundWindow(hwnd)
        user32.BringWindowToTop(hwnd)
    finally:
        if attached:
            user32.AttachThreadInput(me, other, False)


def window_title(hwnd):
    buf = ctypes.create_unicode_buffer(256)
    user32.GetWindowTextW(hwnd, buf, 256)
    return buf.value


def main():
    args = sys.argv[1:]
    fullscreen = "--fullscreen" in args
    sound = "--sound" in args
    mouse = "--mouse" in args

    # Fullscreen is only ever for a session someone is going to play.
    #
    # i_nostealfocus stops the window activating itself, and that is enough to
    # keep the pointer while the game is windowed - but it cannot stop a
    # fullscreen mode switch, which takes the display and the cursor whatever
    # the input code does. A measuring run launched fullscreen therefore
    # interrupts whatever the person is doing just as badly as stealing focus
    # outright, which is the one thing these runs must never do.
    #
    # So it is refused rather than quietly downgraded: a measurement that
    # wanted fullscreen wanted it for a reason, and silently making the window
    # small would hand back numbers for a different image.
    if fullscreen and not mouse:
        print("refusing --fullscreen without --mouse: fullscreen takes the "
              "display and the pointer.\n"
              "  measuring        : drop --fullscreen (windowed, never activated)\n"
              "  a session to play: add --mouse")
        return 1
    restart = "--restart" in args      # start at the level start, do not resume
    game = "duke"
    if "--game" in args:
        i = args.index("--game")
        if i + 1 >= len(args) or args[i + 1] not in GAMES:
            print("--game needs one of: %s" % ", ".join(sorted(GAMES)))
            return 1
        game = args[i + 1]
        args = args[:i] + args[i + 2:]
    cfg = dict(GAMES[game])
    if "--map" in args:                 # a given level, from its start
        i = args.index("--map")
        cfg["map"], restart = args[i + 1].upper(), True
        args = args[:i] + args[i + 2:]
    if not os.path.exists(cfg["grp"]):
        print("no game data for %r at %s" % (game, cfg["grp"]))
        return 1
    # A run to play has its enemies (user, 2026-11-23: "enable monsters back");
    # a measuring run leaves them out for a quiet level. --monsters /
    # --no-monsters override either way. Build places more enemies the harder
    # the skill, so a full level wants --skill 4 as well (5 also respawns them).
    monsters = ("--fullscreen" in args or "--monsters" in args) and "--no-monsters" not in args
    skill = "1"
    if "--skill" in args:
        i = args.index("--skill")
        if i + 1 >= len(args) or not args[i + 1].isdigit():
            print("--skill needs a number (1-5)")
            return 1
        skill = args[i + 1]
        args = args[:i] + args[i + 2:]
    extra = [a for a in args
             if a not in ("--fullscreen", "--sound", "--mouse", "--restart", "--monsters", "--no-monsters", "--classic")]

    # Keep running while it is not the foreground window. Started inactive so it
    # never grabs the pointer, the game would otherwise pause itself and no
    # measurement could advance: pauseext latches when the app goes inactive and
    # is only re-evaluated on the next activation, so setting these afterwards
    # is too late - they have to be in place before it ever loses focus.
    # Silent unless asked otherwise. These runs sit in the background for
    # minutes at a time while measurements repeat, and a game talking to itself
    # over whatever else you are doing is the same kind of interruption as
    # stealing the focus.
    cmd = [EXE, "-nosetup", "-nologo"] + ([] if monsters else ["-nomonsters"]) + [
           "+showendoom", "0",
           "+i_pauseinbackground", "0", "+vid_activeinbackground", "1",
           "+i_soundinbackground", "1",
           # Straight into the level: no episode intro cutscene, no loading
           # screen. Every launch resumes a position, so they only stand in
           # the way - and they replay on every rebuild.
           "+cl_nostartscreens", "1", "+cl_loadingscreens", "0",
           "-iwad", cfg["grp"], "-map", cfg["map"], "-s", skill,
           "+atlevel", "godon; give all; give ammo; slot 3"]
    if cfg["dir"]:
        cmd += ["-j", cfg["dir"]]
    # The High Resolution Pack, as the launcher's checkbox has it: -nosetup
    # skips the launcher, and without the pack every material tuned against its
    # glow maps (the IMF gate's #04300 at 10000) lights its whole texture.
    if game == "duke" and "--classic" not in args and launcher_hrp():
        cmd += ["-file", launcher_hrp()]
    if not fullscreen:
        # Windowed, and small enough to sit beside an editor: a window that
        # covers the screen is as disruptive as one that steals focus.
        #
        # -width/-height rather than the cvars. V_InitScreenSize reads the
        # arguments when the screen is created; the cvars are archived and
        # applied later, which is why passing them did nothing.
        cmd += ["-width", "1280", "-height", "720"]
    # Every one of these is set explicitly, in both directions.
    #
    # They are all CVAR_ARCHIVE, so raze.ini remembers whatever the last run
    # left behind. Merely *not* muting does not unmute - it leaves the zero
    # from the previous measuring run in place. A run that had been told to
    # play came up silent, windowed, and with no mouse look, because three
    # separate settings were still off from earlier and nothing here said to
    # turn them back on.
    # Vsync and a 60 fps cap, always: uncapped path tracing runs the GPU flat
    # out and the fan with it.
    cmd += ["+vid_vsync", "1", "+vid_maxfps", "60"]
    cmd += ["+snd_mastervolume", "1" if sound else "0",
            "+snd_musicvolume", "0.5" if sound else "0",
            "+snd_effectvolume", "1" if sound else "0",
            # i_nostealfocus is the engine's own switch: the window activates
            # itself on every mode change, and the input code grabs the pointer
            # the instant it has focus. Playing needs the opposite of that.
            "+i_nostealfocus", "0" if mouse else "1",
            "+use_mouse", "1" if mouse else "0"]
    cmd += extra

    # Where the last session left the player. Read before starting, because
    # the new one overwrites it as soon as it loads a level.
    #
    # Rebuilding means restarting, and restarting drops the player back at the
    # level start - so every code change threw away wherever they were standing
    # and whatever they were looking at. The state file already records it.
    resume = None
    resume_map = None
    if not restart:
        try:
            with open(os.path.join(ROOT, "build", "Release", "rtx", "state.json")) as f:
                st = json.load(f)
            resume = st.get("warp")
            # The level as well as the position. Resuming the spot but not the
            # map drops the player at those coordinates in a completely
            # different level - and every rebuild goes through here, so working
            # on E2L1 meant being sent back to the default map each time.
            resume_map = st.get("map")
        except Exception:
            resume, resume_map = None, None
    # Only within the same game: a saved position from Duke means nothing in
    # Redneck Rampage, and its map label will not exist there either.
    if resume_map and game == "duke":
        cmd[cmd.index("-map") + 1] = resume_map
    elif game != "duke":
        resume = None

    keep = user32.GetForegroundWindow()
    keep_name = window_title(keep)

    # A measuring run starts minimised and inactive: the engine refuses to grab
    # the mouse while its window is not the foreground, so a window that is
    # never activated never takes the pointer, and handing the focus back
    # afterwards would be too late because the grab has already warped the
    # cursor. A session someone is going to play wants precisely the opposite,
    # so it starts normally and ends up in front.
    si = subprocess.STARTUPINFO()
    si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    si.wShowWindow = 1 if mouse else 7      # SW_SHOWNORMAL / SW_SHOWMINNOACTIVE
    proc = subprocess.Popen(cmd, cwd=os.path.dirname(EXE), startupinfo=si)

    # Wait for the game to have a window, then hand the foreground back.
    #
    # Only ever a window belonging to the process just started. Matching on the
    # title text instead once picked up a terminal that happened to have the
    # project's name in it, and moved and resized that.
    hwnd = None
    for _ in range(60):
        time.sleep(0.5)
        hwnd = rtxlink.window(pid=proc.pid)
        if hwnd:
            break
    if not hwnd:
        print("the game did not open a window")
        return 1

    if fullscreen:
        # Also archived, so it has to be asserted rather than assumed.
        try:
            rtxlink.send("vid_fullscreen 1", timeout=15)
            time.sleep(2.0)
        except rtxlink.NotRunning:
            pass

    if not fullscreen:
        # vid_fullscreen has to be set once the game is running: it is archived,
        # so the startup argument loses to the saved value. win_w/win_h are only
        # read when the window is created, so the size is set here instead -
        # SWP_NOACTIVATE means resizing does not pull the focus over either.
        try:
            rtxlink.send("vid_fullscreen 0", timeout=15)
            time.sleep(1.5)
        except rtxlink.NotRunning:
            pass
        hwnd = rtxlink.window(pid=proc.pid) or hwnd
        if not owned_by(hwnd, proc.pid):
            print("refusing to move a window this launch does not own")
            return 1
        SWP_NOZORDER, SWP_NOACTIVATE = 0x0004, 0x0010
        user32.SetWindowPos(hwnd, None, 40, 40, 1288, 758,
                            SWP_NOZORDER | SWP_NOACTIVATE)

    if resume:
        # The state file writes this as a ready-made rtx_warpto line.
        try:
            rtxlink.send(resume, timeout=25)
            print("resumed at %s" % resume.replace("rtx_warpto ", ""))
        except rtxlink.NotRunning:
            print("could not resume the previous position")

    # Said again once running: some archived cvars are re-applied from the
    # config after the command line is parsed, which is the trap vid_fullscreen
    # falls into below.
    try:
        rtxlink.send("i_nostealfocus %d" % (0 if mouse else 1),
                     "use_mouse %d" % (1 if mouse else 0),
                     "snd_mastervolume %s" % ("1" if sound else "0"),
                     "snd_musicvolume %s" % ("0.5" if sound else "0"),
                     "snd_effectvolume %s" % ("1" if sound else "0"),
                     timeout=15)
    except rtxlink.NotRunning:
        pass

    if mouse:
        # Playing: put it in front and leave it there, so clicking in is not
        # the first thing the person has to do.
        user32.ShowWindow(hwnd, 1)          # SW_SHOWNORMAL
        restore_focus(hwnd)
        time.sleep(1.0)
        restore_focus(hwnd)
    else:
        # Measuring: visible without activating, so it can be watched but has
        # never held the pointer.
        SW_SHOWNOACTIVATE = 4
        user32.ShowWindow(hwnd, SW_SHOWNOACTIVATE)

        # It keeps taking the foreground while it settles, so hand the focus
        # back a few times rather than once.
        for _ in range(14):
            time.sleep(0.5)
            if keep and user32.GetForegroundWindow() != keep:
                restore_focus(keep)

    # Window titles carry whatever characters the app felt like, and this
    # console cannot encode all of them - printing one raw killed the launcher
    # on its last line, after the game was already up.
    def printable(t):
        return t.encode("ascii", "replace").decode("ascii")

    back = window_title(user32.GetForegroundWindow())
    print("game started; foreground is %r (was %r)"
          % (printable(back), printable(keep_name)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
