/* CPU helpers for the generated code: CR/XER/SPR, paired-single quantization, cache ops,
   indirect calls. */
#include <stdio.h>
#include <stdlib.h>
#include "ppc.h"
#include "rt.h"

PPCState P;


uint32_t cr_get(void) {
    uint32_t v = 0;
    for (int f = 0; f < 8; f++) v |= (uint32_t)(P.crf[f] & 15) << (28 - 4 * f);
    return v;
}
void cr_put(uint32_t v, uint32_t mask) {
    for (int f = 0; f < 8; f++)
        if (mask & (0xF0000000u >> (4 * f))) P.crf[f] = (v >> (28 - 4 * f)) & 15;
}
uint32_t xer_get(void) { return (P.so << 31) | (P.ov << 30) | (P.ca << 29) | (P.xer_bc & 0x7F); }
void xer_put(uint32_t v) { P.so = v >> 31; P.ov = (v >> 30) & 1; P.ca = (v >> 29) & 1; P.xer_bc = v & 0x7F; }

/* Time base runs at bus clock / 4 = 40.5 MHz. */
uint64_t tb_now(void) { return host_ticks_ns() * 81 / 2000; }
static uint64_t tb_base;  /* guest TB at tb_set time, minus host */
uint32_t tb_lower(void) { return (uint32_t)(tb_now() + tb_base); }
uint32_t tb_upper(void) { return (uint32_t)((tb_now() + tb_base) >> 32); }

static uint32_t dec_set_val; static uint64_t dec_set_tb;
uint32_t dec_read(void) { return dec_set_val - (uint32_t)(tb_now() - dec_set_tb); }

uint32_t spr_read(int n) {
    switch (n) {
    case 22: return dec_read();
    case 268: return tb_lower();
    case 269: return tb_upper();
    }
    return P.spr[n & 1023];
}

static void lc_dma(void);
void spr_write(int n, uint32_t v) {
    switch (n) {
    case 22: dec_set_val = v; dec_set_tb = tb_now(); dec_armed(); return;
    case 284: { uint64_t t = tb_now() + tb_base; tb_base += (uint64_t)v - (uint32_t)t; return; }  /* TBL */
    case 285: { uint64_t t = tb_now() + tb_base; tb_base += ((uint64_t)v << 32) - (t & 0xFFFFFFFF00000000ull); return; }
    case 921: P.spr[n] = v; gx_fifo_reset_wpar(v); return;   /* WPAR */
    case 923: P.spr[n] = v; if (v & 2) lc_dma(); return;      /* DMA_L trigger */
    }
    P.spr[n & 1023] = v;
}

/* Locked cache DMA: DMA_U = mem addr | len hi, DMA_L = lc addr | load | len lo | trigger. */
static void lc_dma(void) {
    uint32_t u = P.spr[922], l = P.spr[923];
    uint32_t len = ((u & 0x1F) << 2) | ((l >> 2) & 3);
    if (!len) len = 128;
    uint32_t mem = u & ~0x1Fu, lc = l & ~0x1Fu;
    for (uint32_t k = 0; k < len * 32; k += 4) {
        if (l & 0x10) W32(lc + k, R32(mem + k));
        else W32(mem + k, R32(lc + k));
    }
    P.spr[923] &= ~2u;
}

void dcbz(uint32_t a) { a &= ~31u; for (int k = 0; k < 32; k += 4) W32(a + k, 0); }
void dcbz_l(uint32_t a) { dcbz(a); }

/* GQR: store type bits 0-2, store scale 8-13; load type 16-18, load scale 24-29. */
/* 2^n for n = -32..31 (quantizer scales) */
static inline double pow2(int n) { uint64_t u = (uint64_t)(1023 + n) << 52; double d; memcpy(&d, &u, 8); return d; }
static double deq(uint32_t a, int type, int scale, int *sz) {
    double v;
    switch (type) {
    case 4: v = (uint8_t)R8(a); *sz = 1; break;
    case 5: v = (uint16_t)R16(a); *sz = 2; break;
    case 6: v = (int8_t)R8(a); *sz = 1; break;
    case 7: v = (int16_t)R16(a); *sz = 2; break;
    default: *sz = 4; return RF32(a);
    }
    if (scale & 32) scale -= 64;
    return RS(v * pow2(-scale));
}
void psq_load_q(int fr, uint32_t a, int w, int i) {
    uint32_t g = P.gqr[i];
    int type = (g >> 16) & 7, scale = (g >> 24) & 63, sz;
    P.ps0[fr] = deq(a, type, scale, &sz);
    P.ps1[fr] = w ? 1.0 : deq(a + sz, type, scale, &sz);
}
static void q(uint32_t a, double v, int type, int scale, int *sz) {
    if (scale & 32) scale -= 64;
    double s = type >= 4 ? v * pow2(scale) : v;
    int32_t iv;
    switch (type) {
    case 4: iv = s < 0 ? 0 : s > 255 ? 255 : (int32_t)s; W8(a, iv); *sz = 1; return;
    case 5: iv = s < 0 ? 0 : s > 65535 ? 65535 : (int32_t)s; W16(a, iv); *sz = 2; return;
    case 6: iv = s < -128 ? -128 : s > 127 ? 127 : (int32_t)s; W8(a, iv); *sz = 1; return;
    case 7: iv = s < -32768 ? -32768 : s > 32767 ? 32767 : (int32_t)s; W16(a, iv); *sz = 2; return;
    }
    WF32(a, v); *sz = 4;
}
void psq_store_q(int fr, uint32_t a, int w, int i) {
    uint32_t g = P.gqr[i];
    int type = g & 7, scale = (g >> 8) & 63, sz;
    q(a, P.ps0[fr], type, scale, &sz);
    if (!w) q(a + sz, P.ps1[fr], type, scale, &sz);
}

ppcfn ppc_lookup(uint32_t a) {
    unsigned lo = 0, hi = game.count;
    while (lo < hi) {
        unsigned m = (lo + hi) / 2;
        if (game.addr[m] < a) lo = m + 1; else hi = m;
    }
    return lo < game.count && game.addr[lo] == a ? game.ptr[lo] : NULL;
}

void call_indirect(uint32_t a) {
    ppcfn f = hle_lookup(a);
    if (!f) f = ppc_lookup(a);
    if (!f) fatal("indirect call to 0x%08x (not a known function; add it to extra.txt)", a);
    f();
}

void ppc_bad_branch(uint32_t from, uint32_t to) { fatal("branch from 0x%08x to 0x%08x left recompiled code", from, to); }
void ppc_trap(uint32_t pc) { fatal("trap at 0x%08x", pc); }
void ppc_sc(void) {}  /* OS syscall 0xC00 only syncs caches (DCFlushRange etc.) */
void ppc_rfi(void) { fatal("rfi reached outside HLE"); }
