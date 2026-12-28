#!/bin/sh
# Exhaustive check of the guest memory fast path (runtime/ppc.h MOFF) against the old test.
cd "$(dirname "$0")/.." || exit 1
export PATH=/c/RecompDev/Toolchain/bin:$PATH
clang -O2 -w -Iruntime tests/moff_test.c -o build/moff_test.exe && build/moff_test.exe
