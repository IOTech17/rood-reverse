#!/bin/bash
# Builds the Linux AppImage (x86_64) from the committed source.
#
#   port/appimage/build.sh          for glibc 2.35 or newer: SDL3 is built in an
#                                   Ubuntu 22.04 folder, the game with Ubuntu
#                                   26.04's clang against the first one's
#                                   libraries (clang 14 and 18 fail on the
#                                   4-byte pointers of ptr32.py)
#   port/appimage/build.sh --host   the AppDir only, with this system's tools:
#                                   for tests, it runs on systems as new as this
#
# Needs git, curl, tar, bwrap (bubblewrap) and SDL3's git checkout
# (SDL3_SRC, default ~/.local/src/SDL3). No root and nothing installed: the
# two systems, tools and result are in build-appimage/ (VS_APPIMAGE_DIR). A
# download is kept and checked against the sums below each time; packages by
# apt, with Ubuntu's signatures.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${VS_APPIMAGE_DIR:-$ROOT/build-appimage}"
SDL3_SRC="${SDL3_SRC:-$HOME/.local/src/SDL3}"
SDL3_TAG=release-3.4.22
JOBS="${JOBS:-$(( $(nproc) / 2 + 1 ))}"
MODE="${1:-}"

UBUNTU=https://cdimage.ubuntu.com/ubuntu-base/releases/22.04/release/ubuntu-base-22.04.5-base-amd64.tar.gz
UBUNTU_SUM=242cd8898b33ea806ef5f13b1076ed7c76f9f989d18384452f7166692438ff1a
NEWER=https://cdimage.ubuntu.com/ubuntu-base/releases/26.04/release/ubuntu-base-26.04.1-base-amd64.tar.gz
NEWER_SUM=a496a960472ce474a59590b8987d3a1135d3cbef1991f3b1abe8cacfea8bf85a
TOOL=https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage
TOOL_SUM=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
RUNTIME=https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64
RUNTIME_SUM=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
PACKAGES="gcc g++ cmake ninja-build pkg-config binutils file python3 python3-yaml libvulkan-dev libgl-dev libegl-dev libgles-dev libasound2-dev libpulse-dev libpipewire-0.3-dev libudev-dev
    libdbus-1-dev libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev libdrm-dev libgbm-dev libx11-dev
    libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev libxss-dev libxtst-dev libusb-1.0-0-dev"
NEWER_PACKAGES="clang cmake ninja-build binutils python3 python3-yaml python3-pyelftools python3-clang"

fetch() { # URL SUM FILE
    if [ ! -e "$3" ]; then
        curl -fL --retry 3 -o "$3.part" "$1"
        mv "$3.part" "$3"
    fi
    echo "$2  $3" | sha256sum -c --quiet -
}

inside() { # FOLDER COMMAND: runs it in that Ubuntu folder, WORK as /work, the older one's libraries as /older
    local system="$1"; shift
    bwrap --unshare-user --uid 0 --gid 0 --bind "$OUT/$system" / --bind "$WORK" /work --ro-bind "$OUT/ubuntu" /older \
        --dev /dev --proc /proc --tmpfs /tmp --ro-bind /etc/resolv.conf /etc/resolv.conf --clearenv \
        --setenv PATH /usr/sbin:/usr/bin:/sbin:/bin --setenv HOME /root --setenv LC_ALL C.UTF-8 \
        --setenv DEBIAN_FRONTEND noninteractive --chdir / "$@"
}

prepare() { # FOLDER BASE MOST PACKAGES: an Ubuntu with these packages, MOST MB of them to download
    local system="$1" base="$2" most="$3" bytes; shift 3
    if [ -e "$OUT/$system/.ready" ]; then return; fi
    mkdir -p "$OUT/$system"
    tar -xzf "$base" -C "$OUT/$system" --no-same-owner --exclude='dev/*'
    # One user only in here: apt cannot switch to its own.
    echo 'APT::Sandbox::User "root";' > "$OUT/$system/etc/apt/apt.conf.d/99one-user"
    inside "$system" apt-get update
    bytes=$(inside "$system" apt-get install -y --no-install-recommends --print-uris "$@" \
        | awk '/^\x27http/ { n += $3 } END { print n + 0 }')
    echo "$system: $((bytes / 1000000)) MB of packages to download"
    if [ "$bytes" -gt "${most}000000" ]; then echo "more than $most MB: stopped"; exit 1; fi
    inside "$system" apt-get install -y --no-install-recommends "$@"
    touch "$OUT/$system/.ready"
}

mkdir -p "$OUT/downloads"
WORK="$OUT/work-$(git -C "$ROOT" rev-parse --short HEAD)${MODE:+-host}"
if [ -e "$WORK" ]; then
    echo "$WORK exists: move it away for a new build of the same commit"
    exit 1
fi
mkdir -p "$WORK/src" "$WORK/sdl"
# Only committed files: no disc data or local change can get in.
git -C "$ROOT" archive HEAD | tar -x -C "$WORK/src"
# The headers `make` writes from the repository's own text files (assets/*.yaml)
# and the list of disc positions. Nothing else of build/ is taken: a source
# that needed a file extracted from the disc would stop the build here.
mkdir -p "$WORK/src/build/src/include"
cp "$ROOT/build/src/include/lbas.h" "$WORK/src/build/src/include/" || { echo "run make first (PS1 build)"; exit 1; }
git -C "$ROOT" ls-files 'assets/*.yaml' | while read -r y; do
    b="build/${y%.yaml}"
    mkdir -p "$WORK/src/$(dirname "$b")"
    for f in "$b.h" "$b.vsString"; do
        if [ -e "$ROOT/$f" ]; then cp "$ROOT/$f" "$WORK/src/$f"; fi
    done
done
git -C "$SDL3_SRC" archive "$SDL3_TAG" | tar -x -C "$WORK/sdl"

if [ "$MODE" = --host ]; then
    bash "$WORK/src/port/appimage/compile.sh" "$WORK" "$JOBS" sdl game layout
    echo "$WORK/AppDir is ready (AppRun starts it)"
    exit 0
fi

fetch "$UBUNTU" "$UBUNTU_SUM" "$OUT/downloads/ubuntu-base.tar.gz"
fetch "$NEWER" "$NEWER_SUM" "$OUT/downloads/ubuntu-base-newer.tar.gz"
fetch "$TOOL" "$TOOL_SUM" "$OUT/downloads/appimagetool"
fetch "$RUNTIME" "$RUNTIME_SUM" "$OUT/downloads/runtime-x86_64"
# shellcheck disable=SC2086
prepare ubuntu "$OUT/downloads/ubuntu-base.tar.gz" 300 $PACKAGES
# Seen from the other system, this absolute link would lead to its own loader.
ln -sfn ../lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 "$OUT/ubuntu/usr/lib64/ld-linux-x86-64.so.2"
# shellcheck disable=SC2086
prepare newer "$OUT/downloads/ubuntu-base-newer.tar.gz" 160 $NEWER_PACKAGES
COMPILE=/work/src/port/appimage/compile.sh
inside ubuntu bash $COMPILE /work "$JOBS" sdl
inside newer sh -c '[ "$(clang -dumpversion | cut -d. -f1)" -ge 20 ]' || { echo "clang 20 or newer is needed"; exit 1; }
inside newer env VS_SYSROOT=/older CC=/usr/bin/clang CXX=/usr/bin/clang++ bash $COMPILE /work "$JOBS" game
inside ubuntu bash $COMPILE /work "$JOBS" layout

RESULT="$OUT/Vagrant_Story_PC-$(git -C "$ROOT" rev-parse --short HEAD)-x86_64.AppImage"
chmod +x "$OUT/downloads/appimagetool"
ARCH=x86_64 "$OUT/downloads/appimagetool" --appimage-extract-and-run --no-appstream \
    --runtime-file "$OUT/downloads/runtime-x86_64" "$WORK/AppDir" "$RESULT"
echo "$RESULT"
