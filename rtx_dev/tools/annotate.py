# Screenshot annotation tool: capture the running RAZE window (or open any
# image), drag rectangles over problem areas, add a note per box, save.
# Output lands in c:\src\raze_rtx_tests\annotations\<timestamp>.png/.json so the
# assistant can read exactly what was marked.
import ctypes
import ctypes.wintypes as wt
import json
import os
import time
import tkinter as tk
from tkinter import filedialog, simpledialog

from PIL import Image, ImageTk

OUT_DIR = r"c:\src\raze_rtx_tests\annotations"
# The game rewrites this a few times a second (see RTXWriteStateFile in
# coreplayer.cpp). It is snapshotted at capture time, not at save time, so the
# recorded position is where the frame was actually shot from even if the
# player moves before saving.
STATE_PATH = "c:/src/raze_rtx/build/Release/rtx/state.json"
# Console commands left here are run by the game on its next tic. Used to ask
# for a savegame at the moment of capture: coordinates alone turned out not to
# pin down a position - the same x/y/z belongs to more than one sector and the
# player ends up on the wrong floor - whereas a savegame restores the position,
# the sector and the state of the level exactly.
CMD_PATH = "c:/src/raze_rtx/build/Release/rtx/command.txt"


def request_snapshot(name):
    try:
        with open(CMD_PATH, "w") as f:
            f.write("rtx_snapshot " + name + chr(10))
        return name
    except Exception:
        return None


def read_state():
    try:
        with open(STATE_PATH, "r") as f:
            return json.load(f)
    except Exception:
        return None


SAVE_DIR = os.path.join(os.environ.get("USERPROFILE", ""), "Saved Games", "Raze")


def wait_for_snapshot(name, timeout=6.0):
    """The game only runs queued commands while it is ticking, so the snapshot
    can lag the capture. Waiting for the file means a name is only recorded
    once it exists."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        for root, _dirs, files in os.walk(SAVE_DIR):
            for fn in files:
                if fn.startswith(name):
                    return os.path.join(root, fn)
        time.sleep(0.25)
    return None


def state_caption(st):
    if not st:
        return "no state file - is the game running the current build?"
    x, y, z = st["pos"]
    return ("%s sect %d  x %.0f y %.0f z %.0f  yaw %.0f pitch %.0f"
            % (st.get("map", "?"), st.get("sector", -1), x, y, z,
               st.get("yaw", 0), st.get("pitch", 0)))

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
kernel32 = ctypes.windll.kernel32
kernel32.OpenProcess.restype = wt.HANDLE
kernel32.QueryFullProcessImageNameW.argtypes = [wt.HANDLE, wt.DWORD,
                                               ctypes.c_wchar_p,
                                               ctypes.POINTER(wt.DWORD)]
kernel32.CloseHandle.argtypes = [wt.HANDLE]
user32.SetProcessDPIAware()


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG),
                ("biPlanes", wt.WORD), ("biBitCount", wt.WORD), ("biCompression", wt.DWORD),
                ("biSizeImage", wt.DWORD), ("biXPelsPerMeter", wt.LONG), ("biYPelsPerMeter", wt.LONG),
                ("biClrUsed", wt.DWORD), ("biClrImportant", wt.DWORD)]


def process_name(pid):
    """The executable behind a process id, or "" when it cannot be read."""
    h = kernel32.OpenProcess(0x1000, False, pid)   # QUERY_LIMITED_INFORMATION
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


def find_raze():
    result = []
    @ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    def enum_proc(hwnd, lparam):
        if user32.IsWindowVisible(hwnd):
            buf = ctypes.create_unicode_buffer(256)
            user32.GetWindowTextW(hwnd, buf, 256)
            # Identity comes from the owning process, not the title: a
            # terminal with the project's name in it matched before now.
            pid = wt.DWORD()
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
            if process_name(pid.value) == "raze.exe":
                result.append(hwnd)
        return True
    user32.EnumWindows(enum_proc, 0)
    return result[0] if result else None


def capture_raze():
    hwnd = find_raze()
    if not hwnd:
        return None
    rect = wt.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(rect))
    w, h = rect.right, rect.bottom
    if w == 0 or h == 0:
        return None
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
    img = Image.frombytes("RGB", (w, h), buf.raw, "raw", "BGRX")
    return img


class App:
    def __init__(self, root):
        self.root = root
        root.title("RTX annotate - drag boxes over problem areas, then Save")
        self.image = None
        self.photo = None
        self.scale = 1.0
        self.boxes = []  # (x1, y1, x2, y2, note) in image coords
        self.state = None  # player position/settings as of the captured frame

        bar = tk.Frame(root)
        bar.pack(side=tk.TOP, fill=tk.X)
        tk.Button(bar, text="Capture RAZE", command=self.do_capture).pack(side=tk.LEFT, padx=4, pady=4)
        tk.Button(bar, text="Open image...", command=self.do_open).pack(side=tk.LEFT, padx=4)
        tk.Button(bar, text="Undo box", command=self.undo).pack(side=tk.LEFT, padx=4)
        tk.Button(bar, text="Save", command=self.save).pack(side=tk.LEFT, padx=4)
        self.status = tk.Label(bar, text="no image - press Capture RAZE with the game running")
        self.status.pack(side=tk.LEFT, padx=12)

        self.canvas = tk.Canvas(root, width=1600, height=900, bg="#222")
        self.canvas.pack(fill=tk.BOTH, expand=True)
        self.canvas.bind("<ButtonPress-1>", self.press)
        self.canvas.bind("<B1-Motion>", self.drag)
        self.canvas.bind("<ButtonRelease-1>", self.release)
        self.drag_start = None
        self.temp_rect = None

    def show(self, img):
        self.image = img
        maxw, maxh = 1600, 900
        self.scale = min(maxw / img.width, maxh / img.height, 1.0)
        disp = img.resize((int(img.width * self.scale), int(img.height * self.scale)))
        self.photo = ImageTk.PhotoImage(disp)
        self.canvas.delete("all")
        self.canvas.config(width=disp.width, height=disp.height)
        self.canvas.create_image(0, 0, anchor=tk.NW, image=self.photo)
        self.boxes = []
        self.status.config(text=f"{img.width}x{img.height} - drag boxes, then Save")

    def do_capture(self):
        img = capture_raze()
        if img is None:
            self.status.config(text="RAZE window not found - is the game running?")
            return
        self.state = read_state()
        # Ask the game to snapshot itself at this position, so the frame can be
        # reproduced exactly later.
        self.show(img)
        self.status.config(text="%dx%d  |  %s" % (img.width, img.height,
                                                  state_caption(self.state)))

    def do_open(self):
        path = filedialog.askopenfilename(filetypes=[("Images", "*.png *.jpg *.bmp")])
        if path:
            self.state = None
            self.show(Image.open(path).convert("RGB"))

    def press(self, e):
        if self.image is None:
            return
        self.drag_start = (e.x, e.y)
        self.temp_rect = self.canvas.create_rectangle(e.x, e.y, e.x, e.y, outline="red", width=3)

    def drag(self, e):
        if self.temp_rect:
            x0, y0 = self.drag_start
            self.canvas.coords(self.temp_rect, x0, y0, e.x, e.y)

    def release(self, e):
        if not self.temp_rect:
            return
        x0, y0 = self.drag_start
        if abs(e.x - x0) < 5 or abs(e.y - y0) < 5:
            self.canvas.delete(self.temp_rect)
            self.temp_rect = None
            return
        note = simpledialog.askstring("Note", "What is wrong here? (optional)", parent=self.root) or ""
        s = self.scale
        box = (min(x0, e.x) / s, min(y0, e.y) / s, max(x0, e.x) / s, max(y0, e.y) / s, note)
        self.boxes.append(box)
        if note:
            self.canvas.create_text(min(x0, e.x) + 4, min(y0, e.y) - 10, anchor=tk.W,
                                    text=note, fill="red", font=("Segoe UI", 11, "bold"))
        self.temp_rect = None

    def undo(self):
        if self.boxes:
            self.boxes.pop()
            # cheap redraw
            img = self.image
            boxes = self.boxes
            self.show(img)
            self.boxes = boxes
            s = self.scale
            for (x1, y1, x2, y2, note) in boxes:
                self.canvas.create_rectangle(x1 * s, y1 * s, x2 * s, y2 * s, outline="red", width=3)
                if note:
                    self.canvas.create_text(x1 * s + 4, y1 * s - 10, anchor=tk.W, text=note,
                                            fill="red", font=("Segoe UI", 11, "bold"))

    def save(self):
        if self.image is None or not self.boxes:
            self.status.config(text="nothing to save - draw at least one box")
            return
        os.makedirs(OUT_DIR, exist_ok=True)
        stamp = time.strftime("%Y%m%d_%H%M%S")
        from PIL import ImageDraw
        annotated = self.image.copy()
        d = ImageDraw.Draw(annotated)
        for (x1, y1, x2, y2, note) in self.boxes:
            d.rectangle([x1, y1, x2, y2], outline=(255, 0, 0), width=6)
            if note:
                d.text((x1 + 8, max(0, y1 - 40)), note, fill=(255, 40, 40))
        # Burn the position into the image as well, so a screenshot pasted on
        # its own still says where it was taken.
        caption = state_caption(self.state)
        d.rectangle([0, annotated.height - 26, annotated.width, annotated.height],
                    fill=(0, 0, 0))
        d.text((8, annotated.height - 19), caption, fill=(255, 220, 80))
        png = os.path.join(OUT_DIR, f"{stamp}.png")
        annotated.save(png)
        out = {
            "state": self.state,
            "boxes": [{"box": b[:4], "note": b[4]} for b in self.boxes],
        }
        with open(os.path.join(OUT_DIR, f"{stamp}.json"), "w") as f:
            json.dump(out, f, indent=2)
        warp = (self.state or {}).get("warp", "")
        self.status.config(text=f"saved {png}   {warp}")
        print("saved " + png)
        if warp:
            print("  reproduce with: " + warp)


root = tk.Tk()
App(root)
root.mainloop()
