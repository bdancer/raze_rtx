"""Start menu shortcut "Raze RTX": opens the game's launcher (raze.exe -setup), where the game, a mod or map
and the High Resolution Pack are picked.

    uv run --no-project --with pywin32 tools/shortcut.py

Its app id matches the one raze.exe sets at startup (i_main.cpp), so once pinned
the running game shows under the pinned icon. Windows offers no way for a program
to pin itself: right-click it in Start (or the running game's button) > Pin to taskbar.
"""
import os

import pythoncom
from win32com.propsys import propsys, pscon
from win32com.shell import shell

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
EXE = os.path.join(ROOT, "build", "Release", "raze.exe")
LNK = os.path.join(os.environ["APPDATA"], r"Microsoft\Windows\Start Menu\Programs\Raze RTX.lnk")
APP_ID = "BnBLab.RazeRTX"

link = pythoncom.CoCreateInstance(shell.CLSID_ShellLink, None, pythoncom.CLSCTX_INPROC_SERVER, shell.IID_IShellLink)
link.SetPath(EXE)
link.SetArguments("-setup")         # the launcher, even with "Don't ask me again" ticked
link.SetWorkingDirectory(os.path.dirname(EXE))
link.SetIconLocation(EXE, 0)
link.SetDescription("Duke Nukem 3D, path traced")
store = link.QueryInterface(propsys.IID_IPropertyStore)
store.SetValue(pscon.PKEY_AppUserModel_ID, propsys.PROPVARIANTType(APP_ID))
store.Commit()
link.QueryInterface(pythoncom.IID_IPersistFile).Save(LNK, 0)
print("wrote", LNK, "->", EXE, "-setup")
