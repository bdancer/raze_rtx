@echo off
rem Duke Nukem 3D on the D3D12 (RTX) backend - c:\src\raze_rtx
cd /d c:\src\raze_rtx\build\Release
start raze.exe -nosetup -iwad c:\src\raze_rtx\gamedata\DUKE3D.GRP %*
