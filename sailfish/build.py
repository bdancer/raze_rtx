# /// script
# dependencies = []
# ///
"""uv run sailfish/build.py [image]   cross-builds Raze for Sailfish OS on aarch64, in Docker on this Linux box.

image: makes the build image from the Dockerfile here, from the images sailfish-sdk-tooling and sailfish-sdk-aarch64
(the Sailfish SDK's Tooling and aarch64 Target). check: only checks the staged files. Without either: builds Raze into
~/build/raze-sailfish (or $RAZE_SAILFISH_OUT), puts what goes to the phone into its stage folder and checks it against
the phone's libraries (the sysroot)."""

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent
# RAZE_SAILFISH_OUT: another build folder, so that two checkouts (worktrees) build side by side
OUT = Path(os.environ.get("RAZE_SAILFISH_OUT", Path.home() / "build" / "raze-sailfish"))
STAGE = OUT / "stage"
IMAGE = "raze-sailfish-build"
SYSROOT = "/sdk/aarch64"
CROSS = "/opt/cross/bin/aarch64-meego-linux-gnu-"
# what the phone lacks: ZMusic and OpenAL Soft built into the image's sysroot, GCC's libatomic for OpenAL, and SDL2 that
# can open a wl_shell window
BUNDLED = {
    "libSDL2-2.0.so.0": f"{SYSROOT}/usr/lib64",
    "libzmusiclite.so.1": f"{SYSROOT}/usr/lib64",
    "libopenal.so.1": f"{SYSROOT}/usr/lib64",
    "libatomic.so.1": "/opt/cross/aarch64-meego-linux-gnu/lib64",
}


def docker(*command: str, capture: bool = False) -> str:
    """Runs a command in the build image as this user: the source at /src (Raze writes source/gitinfo.h), the build at
    /build."""
    run = ["docker", "run", "--rm", "--user", f"{os.getuid()}:{os.getgid()}", "-e", "HOME=/tmp"]
    run += ["-e", "GIT_CONFIG_COUNT=1", "-e", "GIT_CONFIG_KEY_0=safe.directory", "-e", "GIT_CONFIG_VALUE_0=*"]
    run += ["-v", f"{SOURCE}:/src", "-v", f"{OUT}:/build", IMAGE, *command]
    return subprocess.run(run, check=True, stdout=subprocess.PIPE if capture else None, text=True).stdout or ""


def build() -> None:
    # the touch controls' layout and gestures, tested alone first (sailfish/touchtest.cpp)
    test = "g++ -std=c++17 -Wall -Wextra -Werror -I /src/source/core /src/sailfish/touchtest.cpp -o /build/touchtest"
    docker("sh", "-c", f"{test} && /build/touchtest")
    common = ["-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DHAVE_VULKAN=OFF", "-DNO_GTK=ON"]
    # Raze's host tools (lemon, re2c, zipdir) for this machine; the native configure writes ImportExecutables.cmake
    docker("cmake", "-S", "/src", "-B", "/build/native", *common)
    docker("cmake", "--build", "/build/native", "--target", "lemon", "re2c", "zipdir")
    docker(
        "cmake", "-S", "/src", "-B", "/build/aarch64", *common,
        "-DCMAKE_TOOLCHAIN_FILE=/opt/toolchain.cmake",
        "-DIMPORT_EXECUTABLES=/build/native/ImportExecutables.cmake",
        "-DHAVE_GLES2=ON", "-DFORCE_INTERNAL_BZIP2=ON", "-DNO_OPENMP=ON",
        "-DINSTALL_RPATH=$ORIGIN/lib", "-DCMAKE_INSTALL_RPATH=$ORIGIN/lib", "-DCMAKE_BUILD_WITH_INSTALL_RPATH=ON",
    )  # fmt: skip
    docker("cmake", "--build", "/build/aarch64")


def stage() -> None:
    (STAGE / "lib").mkdir(parents=True, exist_ok=True)
    for name in ["raze", "raze.pk3"]:
        shutil.copy2(OUT / "aarch64" / name, STAGE / name)
    shutil.copytree(OUT / "aarch64" / "soundfonts", STAGE / "soundfonts", dirs_exist_ok=True)
    for name in ["raze.ini", "run.sh"]:
        shutil.copy2(HERE / name, STAGE / name)
    for name, folder in BUNDLED.items():
        docker("cp", "-L", f"{folder}/{name}", f"/build/stage/lib/{name}")


def newest(tag: str, symbols: str) -> str:
    return max(re.findall(rf"\b{tag}_([0-9.]+)", symbols), key=lambda v: tuple(map(int, v.split("."))), default="-")


def check() -> bool:
    """Newest GLIBC/GLIBCXX versions asked for, and every needed library found in lib/ or in the sysroot."""
    have = set(BUNDLED) | set(docker("sh", "-c", f"ls {SYSROOT}/lib64 {SYSROOT}/usr/lib64", capture=True).split())
    ok = True
    for name in ["raze"] + [f"lib/{name}" for name in BUNDLED]:
        symbols = docker(f"{CROSS}objdump", "-T", f"/build/stage/{name}", capture=True)
        dynamic = docker(f"{CROSS}readelf", "-d", f"/build/stage/{name}", capture=True)
        needed = re.findall(r"\(NEEDED\).*\[(.+)\]", dynamic)
        missing = [lib for lib in needed if lib not in have]
        ok = ok and not missing
        paths = re.findall(r"\((?:RPATH|RUNPATH)\).*", dynamic)
        print(f"{name}: GLIBC {newest('GLIBC', symbols)}, GLIBCXX {newest('GLIBCXX', symbols)}")
        print(f"  needs {' '.join(needed)}; {' '.join(paths) or 'no rpath'}")
        if missing:
            print(f"  NOT FOUND: {' '.join(missing)}")
    return ok


if __name__ == "__main__":
    if sys.argv[1:] == ["image"]:
        environment = os.environ | {"DOCKER_BUILDKIT": "0"}  # the classic builder uses the local SDK images as they are
        subprocess.run(["docker", "build", "-t", IMAGE, str(HERE)], check=True, env=environment)
        sys.exit()
    if sys.argv[1:] != ["check"]:
        OUT.mkdir(parents=True, exist_ok=True)
        build()
        stage()
    sys.exit(0 if check() else 1)
