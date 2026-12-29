/* Guest memory: MEM1, locked cache, and the MMIO block at 0xCC000000. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "hw.h"

uint8_t MEM1[0x02000000 + 256] __attribute__((aligned(64)));   /* slack: vertex/texture readers may run a few bytes past the mask */
static uint8_t lcache[0x4000];
uint8_t hwreg[0x10000];   /* shadow of 0xCC000000-0xCC00FFFF, big-endian */
int log_mmio;

uint8_t *mem_slow(uint32_t a, int write) {
    if ((a >> 14) == (0xE0000000u >> 14)) return lcache + (a & 0x3FFF);
    if ((a & 0xFFFF0000u) == 0xCC000000u) return NULL;
    if ((a >> 24) == 0xC8) {   /* direct EFB access (peek/poke): not backed yet; reads 0 */
        static uint8_t scratch[8]; static int warned;
        if (!warned++) logf_("mem: EFB %s at 0x%08x is not emulated (reads 0)\n", write ? "write" : "read", a);
        memset(scratch, 0, sizeof scratch);
        return scratch;
    }
    fatal("%s of unmapped address 0x%08x", write ? "write" : "read", a);
    return NULL;
}

static uint8_t seen[0x10000 / 2];
static void note(const char *what, uint32_t a, uint32_t v) {
    if (log_mmio > 1 || (log_mmio && !seen[(a & 0xFFFF) / 2])) {
        seen[(a & 0xFFFF) / 2] = 1;
        logf_("mmio %s %08x = %08x\n", what, a, v);
    }
}

uint32_t hw_get(uint32_t off, int size) {
    uint32_t v = 0;
    for (int k = 0; k < size; k++) v = (v << 8) | hwreg[(off + k) & 0xFFFF];
    return v;
}
void hw_set(uint32_t off, int size, uint32_t v) {
    for (int k = size - 1; k >= 0; k--, v >>= 8) hwreg[(off + k) & 0xFFFF] = (uint8_t)v;
}

static uint32_t rd(uint32_t a, int size) {
    uint32_t off = a & 0xFFFF;
    uint32_t v = hw_read(off, size);
    note(size == 4 ? "r32" : size == 2 ? "r16" : "r8", a, v);
    return v;
}
static void wgp_write(const uint8_t *b, int size);
static void wr(uint32_t a, uint32_t v, int size) {
    uint32_t off = a & 0xFFFF;
    if (log_mmio || off < 0x8000 || off >= 0x9000) note(size == 4 ? "w32" : size == 2 ? "w16" : "w8", a, v);
    if (off >= 0x8000 && off < 0x9000) {  /* write-gather pipe -> GX FIFO */
        uint8_t b[4];
        for (int k = 0; k < size; k++) b[k] = (uint8_t)(v >> (8 * (size - 1 - k)));
        wgp_write(b, size);
        return;
    }
    hw_write(off, size, v);
}

/* Write-gather pipe: bytes go to RAM at the PI FIFO write pointer (wrapping between base and
   end; bit 26 flags a wrap). While the PI FIFO is also the CP's FIFO, the GPU reads them at
   once; otherwise (GXRedirectWriteGatherPipe, display-list building) they only land in RAM. */
static void wgp_write(const uint8_t *b, int size) {
    uint32_t base = hw_get(0x300C, 4) & 0x03FFFFE0, end = hw_get(0x3010, 4) & 0x03FFFFE0;
    uint32_t wp = hw_get(0x3014, 4), ptr = wp & 0x03FFFFFF & ~0x04000000u;
    if ((!end || ptr + size < end + 32) && ptr + size <= 0x01800000) {   /* no wrap, all in RAM: the loop below in one go */
        if (size == 4) memcpy(MEM1 + ptr, b, 4); else memcpy(MEM1 + ptr, b, size);   /* 4: inline, no call */
        ptr += size;
    } else for (int k = 0; k < size; k++) {
        if (ptr < 0x01800000) MEM1[ptr] = b[k];
        ptr++;
        if (end && ptr >= end + 32) { ptr = base; wp ^= 0x04000000; }   /* end is the last 32-byte line */
    }
    hw_set(0x3014, 4, (wp & 0x04000000) | ptr);
    uint32_t cp_base = ((hw_get(0x0022, 2) << 16) | hw_get(0x0020, 2)) & 0x03FFFFE0;
    if (cp_base == base) {
        gx_fifo_write(b, size);
        hw_set(0x0034, 2, ptr & 0xFFFF); hw_set(0x0036, 2, ptr >> 16);   /* CP write pointer */
        hw_set(0x0038, 2, ptr & 0xFFFF); hw_set(0x003A, 2, ptr >> 16);   /* CP read pointer: consumed */
        hw_set(0x0030, 2, 0); hw_set(0x0032, 2, 0);                       /* read/write distance */
    }
}

uint32_t mmio_r32(uint32_t a) { return rd(a, 4); }
uint16_t mmio_r16(uint32_t a) { return (uint16_t)rd(a, 2); }
uint8_t mmio_r8(uint32_t a) { return (uint8_t)rd(a, 1); }
void mmio_w32(uint32_t a, uint32_t v) { wr(a, v, 4); }
void mmio_w16(uint32_t a, uint16_t v) { wr(a, v, 2); }
void mmio_w8(uint32_t a, uint8_t v) { wr(a, v, 1); }

void mem_init(void) {
}
