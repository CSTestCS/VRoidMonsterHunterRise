#!/usr/bin/env bash
# Builds the plugin DLL (cross-compiled with MinGW-w64) and packages dist/VRoidAvatar_MHRise.zip.
# Players do NOT need this: the ready-made zip is in dist/.
# Requirements (Debian/Ubuntu): apt install mingw-w64 zip g++
set -euo pipefail
cd "$(dirname "$0")"

CXX=${CXX:-x86_64-w64-mingw32-g++-posix}
FLAGS="-std=c++20 -O2 -static -static-libgcc -static-libstdc++ -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -Wall -Wno-unused-function -Wno-missing-field-initializers"
CORE="src/core/vrm.cpp src/core/skeleton_map.cpp src/core/retarget.cpp src/core/materials.cpp src/core/fbx.cpp"
PLUGIN="src/plugin/plugin.cpp src/plugin/game.cpp src/plugin/renderer.cpp src/plugin/re_api.cpp src/plugin/ui_capture.cpp"
LIBS="-ld3d12 -ldxgi -luuid -lole32"

mkdir -p build/win build/host dist

echo "== host tests"
g++ -std=c++20 -O2 tests/core_test.cpp $CORE -o build/host/core_test
if [ -n "${TEST_VRM:-}" ]; then ./build/host/core_test "$TEST_VRM"; fi

echo "== plugin"
$CXX $FLAGS -shared -o build/win/VRoidAvatar.dll $PLUGIN $CORE $LIBS
x86_64-w64-mingw32-strip build/win/VRoidAvatar.dll

echo "== render test (optional, run on Windows or Wine)"
$CXX $FLAGS -o build/win/render_test.exe tests/render_test.cpp src/plugin/renderer.cpp src/plugin/re_api.cpp src/plugin/ui_capture.cpp $CORE $LIBS -lgdi32
$CXX $FLAGS -o build/win/plugin_smoke.exe tests/plugin_smoke.cpp

echo "== package"
STAGE=build/package
rm -rf "$STAGE"
mkdir -p "$STAGE/reframework/plugins"
cp -r mod/reframework "$STAGE/"
cp build/win/VRoidAvatar.dll "$STAGE/reframework/plugins/"
cp mod/README.txt mod/modinfo.ini "$STAGE/"
cp LICENSE "$STAGE/LICENSE.txt"
cp third_party/reframework/LICENSE "$STAGE/LICENSE-REFramework-API.txt"
rm -f dist/VRoidAvatar_MHRise.zip
(cd "$STAGE" && zip -r -X -q ../../dist/VRoidAvatar_MHRise.zip .)
echo "built dist/VRoidAvatar_MHRise.zip"
