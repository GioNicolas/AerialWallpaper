#!/bin/sh
# Builds AerialWallpaper.exe, AerialTaskbar.dll and the measurement tools with llvm-mingw
# (static binaries, no runtime dependencies). Run from Git Bash / MSYS2.
#   CXX=/path/to/x86_64-w64-mingw32-clang++ ./build.sh
set -e
cd "$(dirname "$0")"
CXX="${CXX:-x86_64-w64-mingw32-clang++}"
COMMON="-std=c++17 -O2 -s -static -Wall -Wno-unknown-pragmas"

# unit tests (run first: a failure stops the build)
"$CXX" $COMMON -fno-exceptions -fno-rtti tests/assign_test.cpp -o tests/assign_test.exe
tests/assign_test.exe

# player
"$CXX" $COMMON -municode -mwindows -fno-exceptions -fno-rtti \
  src/AerialWallpaper.cpp -o AerialWallpaper.exe \
  -ld3d11 -ldxgi -ldcomp -lmfplat -lmfuuid -lmf -lwtsapi32 -ldwmapi -lavrt -lole32 -loleaut32 -lshell32 -luser32 -lgdi32 -luuid

# taskbar module (loaded into Explorer through the XAML diagnostics API)
"$CXX" $COMMON -shared -fno-exceptions -fno-rtti \
  src/TaskbarTAP.cpp src/TaskbarTAP.def -o AerialTaskbar.build.dll -lole32 -loleaut32 -luser32 -luuid
# A DLL in use by Explorer cannot be overwritten, but it can be renamed (until Explorer restarts).
rm -f AerialTaskbar.old-*.dll 2>/dev/null || true
if [ -f AerialTaskbar.dll ] && ! cmp -s AerialTaskbar.build.dll AerialTaskbar.dll; then
  rm -f AerialTaskbar.dll 2>/dev/null || mv AerialTaskbar.dll "AerialTaskbar.old-$(date +%s).dll"
fi
mv -f AerialTaskbar.build.dll AerialTaskbar.dll

# measurement / development tools
mkdir -p tools
"$CXX" $COMMON -municode -mwindows src/FlashProbe.cpp -o tools/FlashProbe.exe -ld3d11 -ldxgi -lwtsapi32 -luser32 -luuid
"$CXX" $COMMON -municode src/TapInject.cpp -o tools/TapInject.exe -luser32

ls -la AerialWallpaper.exe AerialTaskbar.dll tools/FlashProbe.exe tools/TapInject.exe
