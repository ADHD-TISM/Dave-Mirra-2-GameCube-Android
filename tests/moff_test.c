/* Exhaustive check: ppc.h's MOFF fast-path test picks the same addresses and offsets as the old one.
   sh tests/moff_test.sh */
#include <stdio.h>
#include "ppc.h"
PPCState P;
uint8_t MEM1[1];
int main(void) {
    unsigned long long bad = 0;
    uint32_t a = 0;
    do {
        int old = ((a >> 28) == 0x8 || (a >> 28) == 0xC) && (a & 0x0FFFFFFF) < 0x01800000;
        uint32_t o = MOFF(a);
        int now = o < 0x01800000u;
        if (old != now || (old && o != (a & 0x01FFFFFF))) { if (bad++ < 5) printf("differs at %08x\n", a); }
    } while (++a);
    printf("%s: %llu addresses differ\n", bad ? "FAIL" : "PASS", bad);
    return bad != 0;
}
