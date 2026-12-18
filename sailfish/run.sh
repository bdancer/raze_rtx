#!/bin/sh
# Starts Raze on Sailfish OS at its title screen: run.sh <path to the main game file, e.g. DUKE3D.GRP> [more Raze arguments]
# Raze finds games in the current directory, so it starts in the GRP's folder.
here=$(cd "$(dirname "$0")" && pwd)
grp=${1:?usage: run.sh <path to DUKE3D.GRP> [more Raze arguments]}
shift
export LD_LIBRARY_PATH="$here/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export SDL_VIDEODRIVER=wayland
# a wl_shell window, which the compositor gives the whole screen, also beside the camera (the SDL2 in lib/)
export SDL_VIDEO_WAYLAND_WL_SHELL=1
# the game is always landscape, with the phone's top on either side, whatever the rotation lock (see sdlglvideo.cpp)
export SDL_QTWAYLAND_CONTENT_ORIENTATION=landscape
# Raze keeps its settings in the user's ~/.config/raze/raze.ini (the program's folder may be read-only). The first one
# starts from raze.ini here, for OpenGL ES: the video is set up before +commands on the command line take effect.
config="$HOME/.config/raze/raze.ini"
[ -e "$config" ] || { mkdir -p "${config%/*}" && cp "$here/raze.ini" "$config"; }
cd "$(dirname "$grp")" || exit 1
# by its whole path: Raze then adds its folder too and finds the files the game lists whatever their case (blood.ini, sounds.rff)
exec "$here/raze" -iwad "$(pwd)/$(basename "$grp")" -nosetup "$@"
