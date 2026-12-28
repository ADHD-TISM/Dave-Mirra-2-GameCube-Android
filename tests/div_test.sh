#!/bin/sh
# after sh build.sh: links the recompiled code with the test
cd "$(dirname "$0")/.." && export PATH=/c/RecompDev/Toolchain/bin:$PATH
D=/c/RecompDev/Toolchain/deps
clang -O1 -w -Iruntime -Igen -Dmain=unused_main -I$D/include -c runtime/main.c -o build/main_t.o &&
clang -O1 -w -Iruntime -Igen -I$D/include tests/div_test.c build/main_t.o $(ls runtime/*.c | grep -v main.c) gen/ppc_*.c gen/functable.c -o build/div_test.exe -L$D/lib -lSDL3 -lpthread -lm -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion -luuid -ladvapi32 -lsetupapi -lshell32 -ldinput8 && build/div_test.exe
