@echo off
rem Lighting-debug launch: E1L1, no enemies, god mode, all items.
rem No monsters means nothing wanders into frame and changes the lighting
rem between two measurements of the same spot.
cd /d c:\src\raze_rtx\build\Release
start "" raze.exe -nosetup -nologo +showendoom 0 -nomonsters -iwad c:\src\raze_rtx\gamedata\DUKE3D.GRP -map E1L1 -s 1 +atlevel "godon; give all" %*
