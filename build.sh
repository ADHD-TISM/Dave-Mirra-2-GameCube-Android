#!/bin/sh
# Build the PC test bed: sh build.sh [extra clang flags, e.g. -DPPC_TRACE]
# Regenerates gen/ only when tools/ or the DOL are newer than gen/report.txt.
set -e
cd "$(dirname "$0")"
export PATH=/c/RecompDev/Toolchain/bin:$PATH
if [ ! -f gen/report.txt ] || [ -n "$(find tools disc/sys/main.dol extra.txt -newer gen/report.txt 2>/dev/null)" ]; then
  python -I tools/recomp_ppc.py disc/sys/main.dol gen --extra extra.txt
fi
mkdir -p build/obj
FLAGS="${OPT:--O1} -w -Iruntime -Igen $*"
# gen objects depend on flags too: tag them
TAG=$(echo "$FLAGS" | cksum | cut -d' ' -f1)
ls gen/*.c | xargs -P 16 -I{} sh -c '
  o=build/obj/$(basename "{}" .c).$0.o
  if [ ! -f "$o" ] || [ "{}" -nt "$o" ] || [ runtime/ppc.h -nt "$o" ]; then clang '"$FLAGS"' -c "{}" -o "$o"; fi' "$TAG"
clang $FLAGS -O2 runtime/*.c build/obj/*.$TAG.o -o build/dm2gc.exe -I/c/RecompDev/Toolchain/deps/include -L/c/RecompDev/Toolchain/deps/lib -lSDL3 -lpthread -lm -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion -luuid -ladvapi32 -lsetupapi -lshell32 -ldinput8
echo built build/dm2gc.exe
