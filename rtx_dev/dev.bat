@echo off
rem Quick dev/test launch: E1L1, easy skill, god mode, all items.
cd /d c:\src\raze_rtx\build\Release
rem The cheats go through +atlevel: plain +godon / +give run during startup,
rem before the map exists, and are rejected with "Not in a singleplayer game".
start "" raze.exe -nosetup -nologo +showendoom 0 -iwad c:\src\raze_rtx\gamedata\DUKE3D.GRP -map E1L1 -s 1 +atlevel "godon; give all" %*
