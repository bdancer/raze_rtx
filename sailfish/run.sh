#!/bin/sh
# Starts Raze on Sailfish OS: run.sh <path to DUKE3D.GRP> [more Raze arguments]
# Raze finds games in the current directory, so it starts in the GRP's folder.
here=$(cd "$(dirname "$0")" && pwd)
grp=${1:?usage: run.sh <path to DUKE3D.GRP> [more Raze arguments]}
shift
export LD_LIBRARY_PATH="$here/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export SDL_VIDEODRIVER=wayland
# Sailfish OS turns the window: the game is always landscape, with the phone's top on either side, whatever the rotation lock
export SDL_QTWAYLAND_CONTENT_ORIENTATION=landscape
cd "$(dirname "$grp")" || exit 1
exec "$here/raze" -config "$here/raze.ini" -iwad "$(basename "$grp")" -nosetup -map E1L1 "$@"
