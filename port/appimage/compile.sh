#!/bin/bash
# Compiles SDL3 and the game and lays out the AppDir. Runs inside the build
# system (build.sh), or on this machine with build.sh --host.
#   compile.sh WORK JOBS STEP...   WORK/src: the port, WORK/sdl: SDL3's source
#   steps: sdl, game (VS_SYSROOT: against that system's libraries), layout
set -euo pipefail
W="$1"; JOBS="$2"; shift 2; STEPS=" $* "; SRC="$W/src"; SDL="$W/sdl"; APP="$W/AppDir"; HERE="$SRC/port/appimage"

if [[ "$STEPS" = *" sdl "* ]]; then
    # Every window, sound and input system: SDL opens their libraries on the
    # player's system when it runs, so none of them is bundled. A missing
    # header stops the build instead of leaving a system out.
    cmake -S "$SDL" -B "$W/sdl-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$W/sdl-install" \
        -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF
    for need in SDL_VIDEO_DRIVER_X11 SDL_VIDEO_DRIVER_WAYLAND SDL_VIDEO_VULKAN SDL_VIDEO_OPENGL SDL_AUDIO_DRIVER_PULSEAUDIO \
        SDL_AUDIO_DRIVER_ALSA; do
        grep -rq "^#define $need" "$W/sdl-build/include-config-release/" || { echo "SDL3 was configured without $need"; exit 1; }
    done
    ninja -C "$W/sdl-build" -j "$JOBS" install
fi

# The same build as a developer's (clang, 64-bit, Debug: the game's code at
# -O0). The C++ runtime goes into the editor's library, its symbols hidden:
# the graphics drivers bring the system's own.
if [[ "$STEPS" = *" game "* ]]; then
cmake -S "$SRC/port" -B "$W/build" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DVS_PORT_M32=OFF \
    -DCMAKE_C_COMPILER="${CC:-clang}" -DCMAKE_CXX_COMPILER="${CXX:-clang++}" ${VS_SYSROOT:+-DCMAKE_SYSROOT="$VS_SYSROOT"} \
    -DCMAKE_PREFIX_PATH="$W/sdl-install" \
    -DVS_PTR32_PYTHON="${VS_PYTHON:-/usr/bin/python3}" -DVS_TYPEDB_PYTHON="${VS_PYTHON:-/usr/bin/python3}" \
    -DCMAKE_SHARED_LINKER_FLAGS="-static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL" \
    -DCMAKE_EXE_LINKER_FLAGS="-static-libgcc" \
    -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON -DCMAKE_INSTALL_RPATH='$ORIGIN'
grep -q "VS_HAVE_VULKAN_HEADERS:INTERNAL=1" "$W/build/CMakeCache.txt" || { echo "no Vulkan headers"; exit 1; }
ninja -C "$W/build" -j "$JOBS"
fi
[[ "$STEPS" = *" layout "* ]] || exit 0

# The tools keep their places relative to each other (../port/tools from the
# game's folder, ../../src from the tools), so nothing in them changes.
mkdir -p "$APP/usr/game" "$APP/usr/bin" "$APP/usr/port/tools" "$APP/usr/src/BATTLE/BATTLE.PRG" "$APP/usr/tools/etc" \
    "$APP/usr/tools/libdata" "$APP/usr/share/licenses" "$APP/usr/share/doc"
cp "$W/build/vagrantstory" "$W/build/libvs_editor.so" "$W/build/vagrantstory.types" "$APP/usr/game/"
cp -L "$(find "$W/sdl-install" -name libSDL3.so.0)" "$APP/usr/game/"
strip --strip-debug "$APP/usr/game/vagrantstory" "$APP/usr/game/libvs_editor.so" "$APP/usr/game/libSDL3.so.0"
for t in modbuild mpdtool mpdgeom gltfimport enemies scripttool bot navigator guard forge roomnames; do
    cp "$SRC/port/tools/$t.py" "$APP/usr/port/tools/"
done
cp "$SRC/port/tools/room_memory.json" "$APP/usr/port/tools/"
cp "$SRC"/src/BATTLE/BATTLE.PRG/{battleUi,4DEA8}.c "$APP/usr/src/BATTLE/BATTLE.PRG/"
cp "$SRC/tools/etc/vsString.py" "$APP/usr/tools/etc/"
cp "$SRC/tools/libdata/yaml.py" "$APP/usr/tools/libdata/"
cp "$SRC/port/README.md" "$SRC/port/editor/MODDING.md" "$APP/usr/share/doc/"
cp "$HERE/python3" "$APP/usr/bin/"
cp "$HERE/AppRun" "$HERE/vagrantstory.desktop" "$HERE/vagrantstory.png" "$APP/"
ln -sf vagrantstory.png "$APP/.DirIcon"
mkdir -p "$APP/usr/share/applications" "$APP/usr/share/icons/hicolor/256x256/apps"
cp "$HERE/vagrantstory.desktop" "$APP/usr/share/applications/"
cp "$HERE/vagrantstory.png" "$APP/usr/share/icons/hicolor/256x256/apps/"

"${VS_PYTHON:-/usr/bin/python3}" "$HERE/bundle_python.py" "$APP/usr/python" "$APP/usr/share/licenses"
cp "$SRC/LICENSE" "$APP/usr/share/licenses/port-CC0.txt"
cp "$SDL/LICENSE.txt" "$APP/usr/share/licenses/SDL3.txt"
cp "$SRC/port/editor/imgui/LICENSE.txt" "$APP/usr/share/licenses/DearImGui.txt"
for p in libstdc++6 libgcc-s1; do
    if [ -e "/usr/share/doc/$p/copyright" ]; then cp -L "/usr/share/doc/$p/copyright" "$APP/usr/share/licenses/$p.txt"; fi
done
cp "$HERE/launcher.txt" "$HERE"/licenses/*.txt "$APP/usr/share/licenses/"
if [ -e /usr/share/common-licenses/LGPL-2.1 ]; then cp -L /usr/share/common-licenses/LGPL-2.1 "$APP/usr/share/licenses/launcher-libfuse-LGPL-2.1.txt"; fi
if [ -e /usr/share/doc/libzstd1/copyright ]; then cp -L /usr/share/doc/libzstd1/copyright "$APP/usr/share/licenses/launcher-zstd.txt"; fi
