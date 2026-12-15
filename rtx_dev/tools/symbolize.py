# Turns a Raze crash report into named functions.
#
# The report gives addresses and a module base; on its own that is a hex number
# and a guess. This resolves them through the PDB with dbghelp, so a crash says
# which function and which line rather than "somewhere in raze.exe".
#
# Usage: uv run tools/symbolize.py [report.txt]
#        with no argument it takes the newest report in build/Release.
import ctypes
import ctypes.wintypes as wt
import glob
import os
import re
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
EXE = os.path.join(ROOT, "build", "Release", "raze.exe")

dbghelp = ctypes.windll.dbghelp
kernel32 = ctypes.windll.kernel32

MAX_SYM_NAME = 2000


class SYMBOL_INFO(ctypes.Structure):
    _fields_ = [
        ("SizeOfStruct", wt.ULONG), ("TypeIndex", wt.ULONG),
        ("Reserved", ctypes.c_ulonglong * 2), ("Index", wt.ULONG),
        ("Size", wt.ULONG), ("ModBase", ctypes.c_ulonglong),
        ("Flags", wt.ULONG), ("Value", ctypes.c_ulonglong),
        ("Address", ctypes.c_ulonglong), ("Register", wt.ULONG),
        ("Scope", wt.ULONG), ("Tag", wt.ULONG), ("NameLen", wt.ULONG),
        ("MaxNameLen", wt.ULONG), ("Name", ctypes.c_char * (MAX_SYM_NAME + 1)),
    ]


class IMAGEHLP_LINE64(ctypes.Structure):
    _fields_ = [
        ("SizeOfStruct", wt.DWORD), ("Key", ctypes.c_void_p),
        ("LineNumber", wt.DWORD), ("FileName", ctypes.c_char_p),
        ("Address", ctypes.c_ulonglong),
    ]


class Symbols:
    """dbghelp loaded against the built exe, at a base we choose."""

    BASE = 0x10000000

    def __enter__(self):
        # Without explicit argtypes ctypes passes the 64-bit addresses as 32
        # bits and every lookup silently misses.
        kernel32.GetCurrentProcess.restype = wt.HANDLE
        self.h = kernel32.GetCurrentProcess()
        dbghelp.SymLoadModule64.argtypes = [wt.HANDLE, wt.HANDLE, ctypes.c_char_p,
                                            ctypes.c_char_p, ctypes.c_ulonglong, wt.DWORD]
        dbghelp.SymLoadModule64.restype = ctypes.c_ulonglong
        dbghelp.SymFromAddr.argtypes = [wt.HANDLE, ctypes.c_ulonglong,
                                        ctypes.POINTER(ctypes.c_ulonglong),
                                        ctypes.POINTER(SYMBOL_INFO)]
        dbghelp.SymFromAddr.restype = wt.BOOL
        dbghelp.SymGetLineFromAddr64.argtypes = [wt.HANDLE, ctypes.c_ulonglong,
                                                 ctypes.POINTER(wt.DWORD),
                                                 ctypes.POINTER(IMAGEHLP_LINE64)]
        dbghelp.SymGetLineFromAddr64.restype = wt.BOOL
        dbghelp.SymInitialize.argtypes = [wt.HANDLE, ctypes.c_char_p, wt.BOOL]
        dbghelp.SymInitialize.restype = wt.BOOL
        dbghelp.SymCleanup.argtypes = [wt.HANDLE]
        dbghelp.SymSetOptions.argtypes = [wt.DWORD]
        # UNDNAME | LOAD_LINES. Not DEFERRED: the symbols are wanted now, and a
        # deferred load hides a missing PDB until the first lookup quietly fails.
        dbghelp.SymSetOptions(0x00000002 | 0x00000010)
        if not dbghelp.SymInitialize(self.h, None, False):
            raise RuntimeError("SymInitialize failed")
        loaded = dbghelp.SymLoadModule64(self.h, None, EXE.encode(), None,
                                         self.BASE, 0)
        if not loaded:
            raise RuntimeError("SymLoadModule64 failed - is raze.pdb next to raze.exe?")
        return self

    def __exit__(self, *a):
        dbghelp.SymCleanup(self.h)

    def resolve(self, rva):
        """Name and source line for a module-relative address."""
        addr = self.BASE + rva
        sym = SYMBOL_INFO()
        sym.SizeOfStruct = ctypes.sizeof(SYMBOL_INFO) - (MAX_SYM_NAME + 1)
        sym.MaxNameLen = MAX_SYM_NAME
        disp = ctypes.c_ulonglong(0)
        name = "?"
        if dbghelp.SymFromAddr(self.h, addr, ctypes.byref(disp), ctypes.byref(sym)):
            name = sym.Name.decode(errors="replace")
        line = IMAGEHLP_LINE64()
        line.SizeOfStruct = ctypes.sizeof(IMAGEHLP_LINE64)
        ldisp = wt.DWORD(0)
        where = ""
        if dbghelp.SymGetLineFromAddr64(self.h, addr, ctypes.byref(ldisp), ctypes.byref(line)):
            f = line.FileName.decode(errors="replace") if line.FileName else "?"
            where = "  %s:%d" % (os.path.basename(f), line.LineNumber)
        return "%s +0x%x%s" % (name, disp.value, where)


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else None
    if not path:
        reports = glob.glob(os.path.join(ROOT, "build", "Release", "*report.txt"))
        if not reports:
            print("no crash report found in build/Release")
            return 1
        path = max(reports, key=os.path.getmtime)
    text = open(path, "r", errors="replace").read()
    print("report: %s" % os.path.basename(path))

    m = re.search(r"^Code: (\S+) \((.*?)\)", text, re.M)
    if m:
        print("crash : %s  %s" % (m.group(1), m.group(2)))

    base = None
    mb = re.search(r"^([0-9a-fA-F]{16}) - [0-9a-fA-F]{16} \*raze\.exe", text, re.M)
    if mb:
        base = int(mb.group(1), 16)
    if base is None:
        print("could not find raze.exe's load address in the report")
        return 1

    addrs = []
    ma = re.search(r"^Address: ([0-9a-fA-F]+)", text, re.M)
    if ma:
        addrs.append(("crash", int(ma.group(1), 16)))
    for i, f in enumerate(re.findall(r"rip=([0-9a-fA-F]+) rsp=", text)):
        addrs.append(("frame %02d" % i, int(f, 16)))

    with Symbols() as syms:
        for label, a in addrs:
            rva = a - base
            if rva < 0 or rva > 0x10000000:
                print("%-9s %016x  (not in raze.exe)" % (label, a))
                continue
            print("%-9s %s" % (label, syms.resolve(rva)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
