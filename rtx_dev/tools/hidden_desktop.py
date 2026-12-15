"""Runs a program on its own invisible Windows desktop and screenshots its windows.

A window there can activate itself as much as it likes: it never reaches the
user's desktop, so it cannot take the focus or the mouse. Used for the game's
launcher window, which shows itself centred and active before any of the
engine's no-focus switches exist.

    from hidden_desktop import HiddenDesktop
    with HiddenDesktop("rtxtest") as d:
        proc = d.run([exe, args...], cwd)
        hwnd = d.wait_window(proc.pid)
        d.grab(hwnd).save("out.png")
        d.click(hwnd, x, y, double=False)   # client coordinates
"""
import ctypes
import ctypes.wintypes as wt
import subprocess
import time

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.CreateProcessW.argtypes = [wt.LPCWSTR, wt.LPWSTR, ctypes.c_void_p, ctypes.c_void_p, wt.BOOL, wt.DWORD,
                                    ctypes.c_void_p, wt.LPCWSTR, ctypes.c_void_p, ctypes.c_void_p]
kernel32.WaitForSingleObject.argtypes = [wt.HANDLE, wt.DWORD]
kernel32.TerminateProcess.argtypes = [wt.HANDLE, wt.UINT]
kernel32.CloseHandle.argtypes = [wt.HANDLE]
gdi32 = ctypes.windll.gdi32
# Real pixels: unaware, client sizes come back scaled down and grabs are cropped.
user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))     # PER_MONITOR_AWARE_V2

user32.CreateDesktopW.restype = wt.HANDLE
user32.CreateDesktopW.argtypes = [wt.LPCWSTR, wt.LPCWSTR, ctypes.c_void_p, wt.DWORD, wt.DWORD, ctypes.c_void_p]
user32.CloseDesktop.argtypes = [wt.HANDLE]
WNDENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
user32.EnumDesktopWindows.argtypes = [wt.HANDLE, WNDENUMPROC, wt.LPARAM]
user32.PostMessageW.argtypes = [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]
user32.GetClientRect.argtypes = [wt.HWND, ctypes.POINTER(wt.RECT)]
user32.PrintWindow.argtypes = [wt.HWND, wt.HDC, wt.UINT]
user32.GetWindowDC.argtypes = [wt.HWND]
user32.GetWindowDC.restype = wt.HDC
user32.ReleaseDC.argtypes = [wt.HWND, wt.HDC]
user32.GetWindowThreadProcessId.argtypes = [wt.HWND, ctypes.POINTER(wt.DWORD)]
gdi32.CreateCompatibleDC.argtypes = [wt.HDC]
gdi32.CreateCompatibleDC.restype = wt.HDC
gdi32.CreateCompatibleBitmap.argtypes = [wt.HDC, ctypes.c_int, ctypes.c_int]
gdi32.CreateCompatibleBitmap.restype = wt.HBITMAP
gdi32.SelectObject.argtypes = [wt.HDC, wt.HGDIOBJ]
gdi32.GetDIBits.argtypes = [wt.HDC, wt.HBITMAP, wt.UINT, wt.UINT, ctypes.c_void_p, ctypes.c_void_p, wt.UINT]
gdi32.DeleteObject.argtypes = [wt.HGDIOBJ]
gdi32.DeleteDC.argtypes = [wt.HDC]

GENERIC_ALL = 0x10000000


class _STARTUPINFO(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("lpReserved", wt.LPWSTR), ("lpDesktop", wt.LPWSTR), ("lpTitle", wt.LPWSTR),
                ("dwX", wt.DWORD), ("dwY", wt.DWORD), ("dwXSize", wt.DWORD), ("dwYSize", wt.DWORD),
                ("dwXCountChars", wt.DWORD), ("dwYCountChars", wt.DWORD), ("dwFillAttribute", wt.DWORD),
                ("dwFlags", wt.DWORD), ("wShowWindow", wt.WORD), ("cbReserved2", wt.WORD),
                ("lpReserved2", ctypes.c_void_p), ("hStdInput", wt.HANDLE), ("hStdOutput", wt.HANDLE),
                ("hStdError", wt.HANDLE)]


class _PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wt.HANDLE), ("hThread", wt.HANDLE), ("dwProcessId", wt.DWORD), ("dwThreadId", wt.DWORD)]


class _Proc:
    def __init__(self, handle, pid):
        self.handle, self.pid = handle, pid

    def alive(self):
        return kernel32.WaitForSingleObject(self.handle, 0) == 0x102     # WAIT_TIMEOUT

    def kill(self):
        kernel32.TerminateProcess(self.handle, 1)
        kernel32.WaitForSingleObject(self.handle, 5000)
        kernel32.CloseHandle(self.handle)


class HiddenDesktop:
    def __init__(self, name):
        self.name = name

    def __enter__(self):
        self.handle = user32.CreateDesktopW(self.name, None, None, 0, GENERIC_ALL, None)
        if not self.handle:
            raise OSError("CreateDesktop failed: %d" % ctypes.get_last_error())
        return self

    def __exit__(self, *exc):
        user32.CloseDesktop(self.handle)

    def run(self, args, cwd=None):
        # subprocess cannot name a desktop, so CreateProcess directly.
        si = _STARTUPINFO()
        si.cb = ctypes.sizeof(si)
        si.lpDesktop = self.name
        pi = _PROCESS_INFORMATION()
        cmd = ctypes.create_unicode_buffer(subprocess.list2cmdline(args))
        if not kernel32.CreateProcessW(None, cmd, None, None, False, 0, None, cwd, ctypes.byref(si), ctypes.byref(pi)):
            raise OSError("CreateProcess failed: %d" % ctypes.get_last_error())
        kernel32.CloseHandle(pi.hThread)
        return _Proc(pi.hProcess, pi.dwProcessId)

    def windows(self, pid=None):
        found = []

        def cb(hwnd, _):
            if user32.IsWindowVisible(hwnd):
                owner = wt.DWORD()
                user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
                if pid is None or owner.value == pid:
                    found.append(hwnd)
            return True
        user32.EnumDesktopWindows(self.handle, WNDENUMPROC(cb), 0)
        return found

    def wait_window(self, pid, timeout=30):
        end = time.time() + timeout
        while time.time() < end:
            w = self.windows(pid)
            if w:
                return w[0]
            time.sleep(0.25)
        raise TimeoutError("no window from pid %d" % pid)

    def grab(self, hwnd):
        from PIL import Image
        r = wt.RECT()
        user32.GetClientRect(hwnd, ctypes.byref(r))
        w, h = r.right, r.bottom
        hdc = user32.GetWindowDC(hwnd)
        mem = gdi32.CreateCompatibleDC(hdc)
        bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
        gdi32.SelectObject(mem, bmp)
        user32.PrintWindow(hwnd, mem, 3)      # client area, full content
        hdr = (ctypes.c_uint32 * 10)(40, w, (-h) & 0xFFFFFFFF, 1 | (32 << 16), 0, 0, 0, 0, 0, 0)
        buf = ctypes.create_string_buffer(w * h * 4)
        gdi32.GetDIBits(mem, bmp, 0, h, buf, hdr, 0)
        gdi32.DeleteObject(bmp)
        gdi32.DeleteDC(mem)
        user32.ReleaseDC(hwnd, hdc)
        return Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1).convert("RGB")

    def click(self, hwnd, x, y, double=False):
        lp = (int(y) << 16) | (int(x) & 0xFFFF)
        user32.PostMessageW(hwnd, 0x0200, 0, lp)            # WM_MOUSEMOVE
        user32.PostMessageW(hwnd, 0x0201, 1, lp)            # WM_LBUTTONDOWN
        user32.PostMessageW(hwnd, 0x0202, 0, lp)            # WM_LBUTTONUP
        if double:
            user32.PostMessageW(hwnd, 0x0203, 1, lp)        # WM_LBUTTONDBLCLK
            user32.PostMessageW(hwnd, 0x0202, 0, lp)

    def type(self, hwnd, text):
        for ch in text:
            user32.PostMessageW(hwnd, 0x0102, ord(ch), 0)   # WM_CHAR
