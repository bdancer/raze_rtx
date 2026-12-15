# Talks to a running Raze RTX session.
#
# One module, two front ends: the lighting editor's web server and the MCP
# server both sit on this, so there is a single vocabulary for driving the
# game and no second implementation to drift out of step.
#
# Nothing here takes window focus. Commands go into rtx/command.txt, which the
# game runs on its next tic; the game reports back through rtx/state.json,
# rtx/map.json and rtx/overrides.txt; frames come back through PrintWindow.
import ctypes
import ctypes.wintypes as wt
import hashlib
import json
import os
import shlex
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
RTX = os.path.join(ROOT, "build", "Release", "rtx")
CMD = os.path.join(RTX, "command.txt")
STATE = os.path.join(RTX, "state.json")
MAP = os.path.join(RTX, "map.json")
OVERRIDES = os.path.join(RTX, "overrides.txt")

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
kernel32 = ctypes.windll.kernel32
try:
    user32.SetProcessDPIAware()
except Exception:
    pass
kernel32.OpenProcess.restype = wt.HANDLE
kernel32.QueryFullProcessImageNameW.argtypes = [wt.HANDLE, wt.DWORD,
                                               ctypes.c_wchar_p,
                                               ctypes.POINTER(wt.DWORD)]
kernel32.CloseHandle.argtypes = [wt.HANDLE]


_last_frame_digest = None
_stale = [0]


class NotRunning(RuntimeError):
    """The game is not running, or is not consuming commands."""


# --------------------------------------------------------------- commands

def send(*commands, timeout=10.0):
    """Runs console commands in the session and waits for it to take them.

    The game deletes the file as it consumes it, so its disappearance is the
    acknowledgement. Without that wait a caller can read back state that the
    command has not been applied to yet.
    """
    text = chr(10).join(commands) + chr(10)
    os.makedirs(RTX, exist_ok=True)
    with open(CMD, "w") as f:
        f.write(text)
    deadline = time.time() + timeout
    while time.time() < deadline:
        if not os.path.exists(CMD):
            return True
        time.sleep(0.05)
    raise NotRunning("the game did not consume %r within %.0fs" % (commands, timeout))


def send_producing(path, *commands, timeout=10.0):
    """Runs commands that write a file, and waits for that file.

    Waiting for command.txt to vanish is not enough: the game deletes it before
    running the commands, so a read can beat the write. The old file is removed
    first so a stale one cannot be mistaken for the new one.
    """
    try:
        os.remove(path)
    except FileNotFoundError:
        pass
    send(*commands, timeout=timeout)
    deadline = time.time() + timeout
    last = -1
    while time.time() < deadline:
        if os.path.exists(path):
            size = os.path.getsize(path)
            # Existing is not the same as finished: the file is visible from the
            # moment it is opened, so wait until its size stops growing.
            if size > 0 and size == last:
                return True
            last = size
        time.sleep(0.05)
    raise NotRunning("the game did not finish writing %s" % os.path.basename(path))


def quoted(name):
    """Console quoting for a material or surface name."""
    return '"%s"' % str(name).replace('"', '')


# ------------------------------------------------------------------ reads

def _load_json(path, what):
    # The game rewrites these files several times a second: a read can land
    # while the file is held open or half written.
    for attempt in range(20):
        try:
            with open(path, "r") as f:
                return json.load(f)
        except FileNotFoundError:
            if attempt < 10:        # replaced by the game this moment
                time.sleep(0.05)
                continue
            raise NotRunning("%s missing - has a level been loaded on this build?" % what)
        except (PermissionError, json.JSONDecodeError):
            if attempt == 19:
                raise
            time.sleep(0.05)


def state(max_age=6.0):
    """Player position, sector, current map and every ray tracing cvar.

    Refuses a stale file. The game rewrites this several times a second, so an
    old one means it is not running - and reading it anyway reports a dead
    session as live, which has now cost two debugging sessions chasing numbers
    that had stopped changing because nothing was producing them.
    """
    for attempt in range(6):
        data = _load_json(STATE, "rtx/state.json")
        try:
            age = time.time() - os.path.getmtime(STATE)
        except FileNotFoundError:   # caught between the game's delete and rename
            time.sleep(0.05)
            continue
        if age > max_age:
            raise NotRunning("rtx/state.json is %.0fs old - the game is not running" % age)
        # The scene counters are filled during the frame's capture, so a write
        # that lands mid-capture reports zero triangles. That is a real value
        # the game wrote, not a corrupt file - but it describes nothing, and
        # taken at face value it reads as the whole level having vanished.
        scene = data.get("scene") or {}
        if data.get("map") and scene and scene.get("captured_tris", 1) == 0:
            time.sleep(0.15)
            continue
        return data
    return data


def level():
    """Sector and wall geometry of the level, for drawing the plan."""
    return _load_json(MAP, "rtx/map.json")


def overrides():
    """What is currently set, as {name: {...}}.

    Asks the game to report rather than parsing materials.txt, so what comes
    back is the live state and not whatever was last saved to disk.
    """
    out = {}
    try:
        send_producing(OVERRIDES, "rtx_dumpmats")
        lines = open(OVERRIDES, "r").read().splitlines()
    except (NotRunning, FileNotFoundError):
        return out
    for line in lines:
        parts = shlex.split(line)
        if len(parts) >= 3 and parts[0] == "rtx_setmat":
            e = out.setdefault(parts[1], {})
            e["emissive"] = float(parts[2])
            if len(parts) >= 6:
                e["tint"] = [float(parts[3]), float(parts[4]), float(parts[5])]
            if len(parts) >= 7:
                e["full"] = parts[6] != "0"
        elif len(parts) >= 2 and parts[0] == "rtx_lightpass":
            out.setdefault(parts[1], {})["lightpass"] = True
        elif len(parts) >= 4 and parts[0] == "rtx_setsurface":
            e = out.setdefault(parts[1], {})
            e["metallic"] = float(parts[2])
            e["roughness"] = float(parts[3])
    return out


def capture():
    """What the renderer put in the scene this frame, as {name: {...}}.

    Two of these can be compared: whatever appears between a dump taken before
    a game event and one taken after is what that event added - which is how a
    question like "killing an enemy adds shadows" gets an answer by name.
    """
    out = {}
    path = os.path.join(RTX, "capture.txt")
    try:
        send_producing(path, "rtx_dumpcapture")
        lines = open(path, "r").read().splitlines()
    except (NotRunning, FileNotFoundError):
        return out
    for line in lines:
        parts = line.split()
        if len(parts) < 6:
            continue
        e = {"name": parts[0]}
        for kv in parts[1:]:
            if "=" in kv:
                k, v = kv.split("=", 1)
                e[k] = v
            else:
                e["kind"] = kv
        out[parts[0]] = e
    return out


# ------------------------------------------------------------------ edits

def names():
    """Every named tile in the game as {texture_key: name}.

    Not just what is on screen: tagging "everything called EXPLOSION*" has to
    include explosions that have not happened yet. Animation frames all answer
    to their base name, so one pattern covers a whole sequence.
    """
    path = os.path.join(RTX, "names.txt")
    out = {}
    try:
        send_producing(path, "rtx_dumpnames")
        for line in open(path, "r").read().splitlines():
            num, _, nm = line.partition(" ")
            if nm:
                out[num] = nm
    except (NotRunning, FileNotFoundError):
        pass
    return out


def tag(pattern, emissive=None, tint=(1.0, 1.0, 1.0), full=False,
        metallic=None, roughness=None, field="name"):
    """Applies a setting to everything whose name, class or texture matches.

    The matching happens here, once, and what gets stored is a concrete entry
    per material - the renderer never sees a pattern. That keeps the hot path
    free of string work, and means a rename or a new actor cannot silently
    change what is lit.

    field: "name" (symbolic texture name), "class" (actor class) or "tex" (the
    raw tile key). Patterns are shell-style, case-insensitive: "EXPLOSION*".
    """
    import fnmatch
    hits = []
    if field == "name":
        # Match over every name in the game, so a tag covers things that are
        # not currently on screen.
        for texid, nm in names().items():
            if fnmatch.fnmatch(nm.upper(), pattern.upper()):
                hits.append(("#%05d" % int(texid), nm))
    else:
        for key, info in capture().items():
            subject = info.get("class", "") if field == "class" else key
            if subject and subject != "-" and fnmatch.fnmatch(subject.upper(), pattern.upper()):
                hits.append((key, subject))
    for key, _ in hits:
        if emissive is not None:
            set_material(key, emissive, tint, full)
        if metallic is not None and roughness is not None:
            set_surface(key, metallic, roughness)
    return hits


def set_material(name, emissive, tint=(1.0, 1.0, 1.0), full=False):
    """Sets emission on a texture ("#00784") or one surface ("@E1L1:w1234.2")."""
    send("rtx_setmat %s %g %g %g %g %d"
         % (quoted(name), emissive, tint[0], tint[1], tint[2], 1 if full else 0))


def set_surface(name, metallic, roughness):
    send("rtx_setsurface %s %g %g" % (quoted(name), metallic, roughness))


def clear(name):
    send("rtx_clearmat %s" % quoted(name))


def save():
    send("rtx_savemats")


def cvar(name, value):
    send("%s %s" % (name, value))


# ------------------------------------------------------- position and time

def sector_at(x, y, prefer_z=None):
    """Which sector of the exported map contains a point.

    Recorded sector indices are not trustworthy for this: the map is exported
    when the level loads, while the state file reports live indices that can be
    higher, so a remembered number can name a sector the geometry does not have.
    The geometry itself always knows.

    Build stacks sectors at the same x/y, so prefer_z picks between floors.
    """
    lv = level()
    hits = []
    for s in lv["sectors"]:
        ring = [lv["walls"][w] for w in s["walls"] if w < len(lv["walls"])]
        inside = False
        for i in range(len(ring)):
            a, b = ring[i], ring[i - 1]
            if (a["y1"] > y) != (b["y1"] > y):
                dy = (b["y1"] - a["y1"]) or 1e-9
                if x < (b["x1"] - a["x1"]) * (y - a["y1"]) / dy + a["x1"]:
                    inside = not inside
        if inside:
            hits.append(s)
    if not hits:
        return None
    if prefer_z is None:
        return hits[0]
    return min(hits, key=lambda s: abs(s["floorz"] - prefer_z))


def place_at(x, y, z=None, yaw=None):
    """Stands the player at a point, working out the sector from the geometry.

    This is the reliable form: naming a remembered sector put the player on the
    wrong floor - or in mid-air - every time it was tried.
    """
    s = sector_at(x, y, prefer_z=z)
    if s is None:
        raise NotRunning("no sector of the map contains %.1f, %.1f" % (x, y))
    place(s["i"], x, y, yaw)
    return s


def place(sector, x, y, yaw=None):
    """Stands the player in a sector chosen on the map.

    The sector is named rather than inferred: rooms are stacked at the same
    x/y in Build, so coordinates alone put the player on the wrong floor.
    """
    cmd = "rtx_place %d %g %g" % (int(sector), x, y)
    if yaw is not None:
        cmd += " %g" % yaw
    send(cmd)


def freeze(on=True):
    """Holds the playsim still so an animation frame can be judged."""
    send("rtx_freeze %d" % (1 if on else 0))


def step(tics=1):
    """Advances the frozen playsim by a few tics."""
    send("rtx_step %d" % int(tics))


# ----------------------------------------------------------------- frames

class _BMI(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG),
                ("biYPelsPerMeter", wt.LONG), ("biClrUsed", wt.DWORD),
                ("biClrImportant", wt.DWORD)]


def process_name(pid):
    """The executable name behind a process id, or "" if it cannot be read."""
    PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
    h = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return ""
    try:
        size = wt.DWORD(1024)
        buf = ctypes.create_unicode_buffer(size.value)
        if kernel32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
            return os.path.basename(buf.value).lower()
        return ""
    finally:
        kernel32.CloseHandle(h)


def window(pid=None):
    """The game's window, identified by the process that owns it.

    It used to match on the title containing "Duke Nukem" or "Raze", which is
    not an identity: a terminal with this project's name in its title matched,
    and got resized and moved as though it were the game. A window is only the
    game's if raze.exe owns it.
    """
    found = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    def cb(hwnd, _l):
        if not user32.IsWindowVisible(hwnd):
            return True
        owner = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if pid is not None:
            if owner.value == pid:
                found.append(hwnd)
        elif process_name(owner.value) == "raze.exe":
            found.append(hwnd)
        return True

    user32.EnumWindows(cb, 0)
    # A process can own several windows; the drawable one is the largest.
    def area(h):
        r = wt.RECT()
        user32.GetClientRect(h, ctypes.byref(r))
        return r.right * r.bottom

    return max(found, key=area) if found else None


# The game whose window frame() captures. Set by whoever started it: with
# another copy running (an agent's test build), "the largest raze.exe window"
# picked that one, and a whole comparison was measured on the wrong game.
FRAME_PID = None


def frame(scale=1.0, client_only=False):
    """Grabs the game's current frame without giving it focus.

    Returns a PIL Image, or None when the window is gone.
    """
    from PIL import Image
    hwnd = window(pid=FRAME_PID)
    if not hwnd:
        return None

    # A minimised window has a zero-sized client area and cannot be captured.
    # It gets minimised on its own - DXGI does it when a fullscreen swapchain
    # loses the foreground - and reporting that as "the window is gone" sent a
    # measurement run looking for a crash that had not happened. Restore it
    # without activating: SW_SHOWNOACTIVATE puts it back on screen and leaves
    # the foreground where it is.
    if user32.IsIconic(hwnd):
        user32.ShowWindow(hwnd, 4)          # SW_SHOWNOACTIVATE
        time.sleep(0.6)

    r = wt.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(r))
    w, h = r.right, r.bottom
    if w <= 0 or h <= 0:
        return None
    hdc = user32.GetDC(hwnd)
    memdc = gdi32.CreateCompatibleDC(hdc)
    bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
    gdi32.SelectObject(memdc, bmp)
    user32.PrintWindow(hwnd, memdc, 3 if client_only else 2)   # PW_RENDERFULLCONTENT [| PW_CLIENTONLY]
    bmi = _BMI()
    bmi.biSize = ctypes.sizeof(_BMI)
    bmi.biWidth, bmi.biHeight = w, -h
    bmi.biPlanes, bmi.biBitCount = 1, 32
    buf = ctypes.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(memdc, bmp, 0, h, buf, ctypes.byref(bmi), 0)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(memdc)
    user32.ReleaseDC(hwnd, hdc)
    img = Image.frombytes("RGB", (w, h), buf.raw, "raw", "BGRX")

    # A fullscreen swapchain that is not the foreground stops presenting, and
    # PrintWindow then keeps handing back the same frame. Byte-identical
    # captures from a live path tracer do not otherwise happen - there is
    # always sampling noise - so this is a reliable tell, and reading stale
    # frames as measurements has produced several confident wrong answers.
    global _last_frame_digest
    digest = hashlib.sha1(img.tobytes()).digest()
    if digest == _last_frame_digest:
        _stale[0] += 1
        if _stale[0] >= 3:
            _stale[0] = 0
            raise NotRunning(
                "the window is returning identical frames - it is most likely "
                "fullscreen and not the foreground, so it has stopped "
                "presenting. Switch it to windowed (vid_fullscreen 0) to "
                "measure while working in another window.")
    else:
        _stale[0] = 0
    _last_frame_digest = digest
    if scale != 1.0:
        img = img.resize((max(1, int(w * scale)), max(1, int(h * scale))), Image.LANCZOS)
    return img
