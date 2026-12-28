/* Native 64-bit division against the recompiled originals: sh tests/div_test.sh */
#include <stdio.h>
#include "ppc.h"
void f_800e115c(void); void f_800e115c_orig(void); void f_800e1248(void); void f_800e1248_orig(void);
void mem_init(void);
static uint64_t s = 88172645463325252ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static uint64_t pick(void) {
    static const uint64_t e[] = {0, 1, 2, 3, ~0ull, ~1ull, 1ull << 63, (1ull << 63) - 1, 1ull << 32, (1ull << 32) - 1, 40500000, 1000000};
    uint64_t r = rnd(); return r % 5 == 0 ? e[rnd() % 12] : rnd() >> (rnd() % 64) ^ (r & 64 ? ~0ull : 0);
}
static uint64_t run(void (*f)(void), uint64_t a, uint64_t b) {
    P.r[1] = 0x80100000; P.r[3] = a >> 32; P.r[4] = (uint32_t)a; P.r[5] = b >> 32; P.r[6] = (uint32_t)b; f();
    return (uint64_t)P.r[3] << 32 | P.r[4];
}
int main(void) {
    mem_init();
    for (int i = 0; i < 5000000; i++) {
        uint64_t a = pick(), b = pick();
        uint64_t u = run(f_800e115c, a, b), uo = run(f_800e115c_orig, a, b), d = run(f_800e1248, a, b), o = run(f_800e1248_orig, a, b);
        if (u != uo || d != o) { printf("FAIL %llx / %llx: %llx want %llx, signed %llx want %llx\n", a, b, u, uo, d, o); return 1; }
    }
    puts("div test: 5,000,000 pairs match"); return 0;
}
