#!/bin/sh
# Builds the Windows launcher: sh launcher/pc/build.sh  ->  build/launcher/Dave Mirra 2 GC Launcher.exe
# llvm-mingw with static SDL3 in its deps/ (TOOLCHAIN, default C:/RecompDev/Toolchain), as the game's build.sh.
set -e
cd "$(dirname "$0")/../.."     # relative paths below: the project folder's name has spaces
TC=${TOOLCHAIN:-/c/RecompDev/Toolchain}
O=build/launcher
mkdir -p $O/obj
cc() { "$TC/bin/clang++.exe" -std=c++20 -O2 -Wall -Ilauncher/pc/imgui -Ilauncher/pc/imgui/backends "-I$TC/deps/include" "$@"; }
for f in imgui imgui_draw imgui_tables imgui_widgets backends/imgui_impl_sdl3 backends/imgui_impl_sdlrenderer3; do
    o=$O/obj/$(basename $f).o
    # kept while newer than its source and every ImGui header
    if [ ! -f $o ] || [ -n "$(find launcher/pc/imgui -name '*.h' -newer $o)" ] || [ launcher/pc/imgui/$f.cpp -nt $o ]; then
        cc -w -c launcher/pc/imgui/$f.cpp -o $o
    fi
done
cc -c launcher/pc/main.cpp -o $O/obj/main.o
cc $O/obj/*.o -o "$O/Dave Mirra 2 GC Launcher.exe" -static -mwindows "-L$TC/deps/lib" -lSDL3 \
    -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion -luuid -ladvapi32 -lsetupapi -lshell32 -ldinput8 -lcomdlg32
echo "built $O/Dave Mirra 2 GC Launcher.exe"
