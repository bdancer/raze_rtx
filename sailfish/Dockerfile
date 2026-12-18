# Cross-builds Raze for Sailfish OS on aarch64 (see build.py): the Sailfish SDK's cross compilers, which are 32-bit x86 programs,
# and its aarch64 target as the sysroot, with the libraries Raze needs that the target lacks.
FROM --platform=linux/386 sailfish-sdk-tooling AS tooling
FROM --platform=linux/arm64 sailfish-sdk-aarch64 AS aarch64
# development files of libraries the phone has, from the target's own package repositories
RUN zypper -n in SDL2-devel libvpx-devel pulseaudio-devel glib2-devel \
      'pkgconfig(wayland-client)' 'pkgconfig(wayland-egl)' 'pkgconfig(wayland-cursor)' 'pkgconfig(egl)' \
      'pkgconfig(glesv2)' 'pkgconfig(xkbcommon)' 'pkgconfig(libpulse-simple)' && zypper clean -a

FROM --platform=linux/amd64 fedora:43
RUN dnf -y -q install cmake ninja-build gcc gcc-c++ git-core \
      glibc.i686 gmp.i686 mpfr.i686 libmpc.i686 zlib-ng-compat.i686 libzstd.i686 libstdc++.i686 libgcc.i686 \
      sdl2-compat-devel libvpx-devel glib2-devel wayland-devel && dnf clean all
COPY --from=tooling /opt/cross /opt/cross
# the compilers find their linker on the PATH
ENV PATH=$PATH:/opt/cross/bin
COPY --from=aarch64 / /sdk/aarch64
COPY toolchain.cmake /opt/toolchain.cmake
WORKDIR /deps
# ZMusic twice: natively (only so that the native configure for Raze's host tools succeeds) and for the phone, into the sysroot
ADD https://github.com/ZDoom/ZMusic/archive/refs/tags/1.1.14.tar.gz zmusic.tar.gz
RUN tar xf zmusic.tar.gz \
 && cmake -S ZMusic-1.1.14 -B zmusic-native -G Ninja -DCMAKE_BUILD_TYPE=Release \
 && cmake --build zmusic-native && cmake --install zmusic-native \
 && cmake -S ZMusic-1.1.14 -B zmusic-aarch64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=/opt/toolchain.cmake \
      -DCMAKE_INSTALL_PREFIX=/usr \
 && cmake --build zmusic-aarch64 && DESTDIR=/sdk/aarch64 cmake --install zmusic-aarch64
# OpenAL Soft, which the phone lacks, with the PulseAudio backend (loaded at run time)
ADD https://github.com/kcat/openal-soft/archive/refs/tags/1.24.3.tar.gz openal.tar.gz
RUN tar xf openal.tar.gz \
 && cmake -S openal-soft-1.24.3 -B openal-aarch64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=/opt/toolchain.cmake \
      -DCMAKE_INSTALL_PREFIX=/usr -DALSOFT_UTILS=OFF -DALSOFT_EXAMPLES=OFF -DALSOFT_TESTS=OFF -DALSOFT_REQUIRE_PULSEAUDIO=ON \
 && cmake --build openal-aarch64 && DESTDIR=/sdk/aarch64 cmake --install openal-aarch64
# SDL2 as the phone has it (the same version, with Sailfish OS's patch that brings wl_shell back, built the same way), but it
# takes wl_shell over xdg-shell when SDL_VIDEO_WAYLAND_WL_SHELL is set: the phone's compositor gives only those windows the
# whole screen. Into the sysroot, over the phone's own.
ADD https://github.com/libsdl-org/SDL/releases/download/release-2.30.10/SDL2-2.30.10.tar.gz sdl.tar.gz
ADD https://raw.githubusercontent.com/sailfishos/libsdl/bf9b5de8241221e3d858b00164d9ffbd339ed697/rpm/0001-wayland-Bring-back-wl_shell-support.patch sdl-wl-shell.patch
RUN tar xf sdl.tar.gz && cd SDL2-2.30.10 && git apply ../sdl-wl-shell.patch \
 && sed -i 's/(SDL_strcmp(interface, "xdg_wm_base") == 0)/(SDL_strcmp(interface, "xdg_wm_base") == 0 \&\& !SDL_GetHintBoolean("SDL_VIDEO_WAYLAND_WL_SHELL", SDL_FALSE))/' \
      src/video/wayland/SDL_waylandvideo.c && grep -q SDL_VIDEO_WAYLAND_WL_SHELL src/video/wayland/SDL_waylandvideo.c \
 && cmake -S . -B ../sdl-aarch64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=/opt/toolchain.cmake \
      -DCMAKE_INSTALL_PREFIX=/usr -DSDL_STATIC=OFF -DSDL_TEST=OFF -DPULSEAUDIO=ON -DSDL_RPATH=OFF -DVIDEO_WAYLAND=ON \
      -DVIDEO_X11=OFF -DWAYLAND_LIBDECOR=OFF \
 && cmake --build ../sdl-aarch64 && DESTDIR=/sdk/aarch64 cmake --install ../sdl-aarch64
