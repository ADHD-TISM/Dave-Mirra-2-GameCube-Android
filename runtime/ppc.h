/* Guest CPU state and helpers used by the generated code (gen/). */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <setjmp.h>

typedef struct {
    uint32_t r[32];
    double ps0[32], ps1[32];
    uint8_t crf[8];          /* each field: LT=8 GT=4 EQ=2 SO=1 */
    uint32_t lr, ctr;
    uint32_t ca, so, ov;     /* XER bits */
    uint32_t xer_bc;         /* XER byte count (lswx/stswx) */
    uint32_t gqr[8];
    uint32_t msr, fpscr;
    uint32_t spr[1024];      /* everything else */
    volatile int irq;        /* nonzero: an interrupt or decrementer may be due */
} PPCState;

extern PPCState P;
typedef void (*ppcfn)(void);

/* memory.c */
extern uint8_t MEM1[];                      /* 24 MB main RAM (an array: its address is not reloaded after every store) */
uint32_t mmio_r32(uint32_t a); uint16_t mmio_r16(uint32_t a); uint8_t mmio_r8(uint32_t a);
void mmio_w32(uint32_t a, uint32_t v); void mmio_w16(uint32_t a, uint16_t v); void mmio_w8(uint32_t a, uint8_t v);
uint8_t *mem_slow(uint32_t a, int write);   /* NULL: MMIO */

/* 0x80000000 and 0xC0000000 mirrors of MEM1 take the fast path: clearing bit 30 folds 0xC into 0x8,
   and the offset is below 24 MB only for those two. Anything else goes to mem_slow. */
static inline uint32_t MOFF(uint32_t a) { return (a & 0xBFFFFFFFu) - 0x80000000u; }
#define MFAST(o) __builtin_expect((o) < 0x01800000u, 1)
static inline uint8_t *HP(uint32_t a, int write) { uint32_t o = MOFF(a); return MFAST(o) ? MEM1 + o : mem_slow(a, write); }
static inline uint32_t R32(uint32_t a) { uint32_t o = MOFF(a), v; uint8_t *p = MEM1 + o; if (!MFAST(o) && !(p = mem_slow(a, 0))) return mmio_r32(a); memcpy(&v, p, 4); return __builtin_bswap32(v); }
static inline uint32_t R16(uint32_t a) { uint32_t o = MOFF(a); uint16_t v; uint8_t *p = MEM1 + o; if (!MFAST(o) && !(p = mem_slow(a, 0))) return mmio_r16(a); memcpy(&v, p, 2); return __builtin_bswap16(v); }
static inline uint32_t R8(uint32_t a)  { uint32_t o = MOFF(a); uint8_t *p = MEM1 + o; if (!MFAST(o) && !(p = mem_slow(a, 0))) return mmio_r8(a); return *p; }
static inline void W32(uint32_t a, uint32_t v) { uint32_t o = MOFF(a); uint8_t *p = MEM1 + o; if (!MFAST(o) && !(p = mem_slow(a, 1))) { mmio_w32(a, v); return; } v = __builtin_bswap32(v); memcpy(p, &v, 4); }
static inline void W16(uint32_t a, uint32_t v) { uint32_t o = MOFF(a); uint8_t *p = MEM1 + o; if (!MFAST(o) && !(p = mem_slow(a, 1))) { mmio_w16(a, (uint16_t)v); return; } uint16_t h = __builtin_bswap16((uint16_t)v); memcpy(p, &h, 2); }
static inline void W8(uint32_t a, uint32_t v)  { uint32_t o = MOFF(a); uint8_t *p = MEM1 + o; if (!MFAST(o) && !(p = mem_slow(a, 1))) { mmio_w8(a, (uint8_t)v); return; } *p = (uint8_t)v; }
static inline double RF32(uint32_t a) { uint32_t u = R32(a); float f; memcpy(&f, &u, 4); return f; }
static inline double RF64(uint32_t a) { uint64_t u = ((uint64_t)R32(a) << 32) | R32(a + 4); double d; memcpy(&d, &u, 8); return d; }
static inline void WF32(uint32_t a, double d) { float f = (float)d; uint32_t u; memcpy(&u, &f, 4); W32(a, u); }
static inline void WF64(uint32_t a, double d) { uint64_t u; memcpy(&u, &d, 8); W32(a, (uint32_t)(u >> 32)); W32(a + 4, (uint32_t)u); }
static inline uint64_t FBITS(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static inline double BITSF(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
static inline double RS(double d) { return (double)(float)d; }   /* round to single */

static inline void CR_S(int f, int32_t a, int32_t b) { P.crf[f] = (a < b ? 8 : a > b ? 4 : 2) | (P.so & 1); }
static inline void CR_U(int f, uint32_t a, uint32_t b) { P.crf[f] = (a < b ? 8 : a > b ? 4 : 2) | (P.so & 1); }
static inline void CR_F(int f, double a, double b) { P.crf[f] = (a < b ? 8 : a > b ? 4 : a == b ? 2 : 1); }
#define CRBIT(b) ((P.crf[(b) >> 2] >> (3 - ((b) & 3))) & 1)
static inline void CRSET(int b, int v) { uint8_t m = 8 >> (b & 3); P.crf[b >> 2] = v ? (P.crf[b >> 2] | m) : (P.crf[b >> 2] & ~m); }
static inline uint32_t MASK(int mb, int me) {
    uint32_t a = 0xFFFFFFFFu >> mb, b = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
    return mb <= me ? (a & b) : (a | b);
}
static inline uint32_t ROTL(uint32_t v, int n) { n &= 31; return n ? (v << n) | (v >> (32 - n)) : v; }

/* runtime hooks (cpu.c) */
uint32_t cr_get(void); void cr_put(uint32_t v, uint32_t mask);
uint32_t xer_get(void); void xer_put(uint32_t v);
uint32_t spr_read(int n); void spr_write(int n, uint32_t v);
uint32_t tb_lower(void); uint32_t tb_upper(void);
void psq_load_q(int fr, uint32_t a, int w, int i);
void psq_store_q(int fr, uint32_t a, int w, int i);
void dcbz(uint32_t a); void dcbz_l(uint32_t a);
void call_indirect(uint32_t a);
void ppc_rfi(void); void ppc_sc(void); void ppc_trap(uint32_t pc);
void ppc_irq_check(uint32_t pc);
void ppc_bad_branch(uint32_t from, uint32_t to);
/* Paired-single quantized load/store. GQR types 0-3 are plain floats (done here, inline); 4-7 are
   8/16-bit integers with a scale (cpu.c). Load type is GQR bits 16-18, store type bits 0-2. */
static inline void psq_load(int fr, uint32_t a, int w, int i) {
    if (__builtin_expect(P.gqr[i] & 0x40000u, 0)) { psq_load_q(fr, a, w, i); return; }
    P.ps0[fr] = RF32(a); P.ps1[fr] = w ? 1.0 : RF32(a + 4);
}
static inline void psq_store(int fr, uint32_t a, int w, int i) {
    if (__builtin_expect(P.gqr[i] & 4u, 0)) { psq_store_q(fr, a, w, i); return; }
    WF32(a, P.ps0[fr]); if (!w) WF32(a + 4, P.ps1[fr]);
}
#define IRQ_CHECK(pc) do { if (__builtin_expect(P.irq, 0)) ppc_irq_check(pc); } while (0)

#ifdef PPC_TRACE
extern uint32_t ppc_trace_ring[64]; extern unsigned ppc_trace_pos;
#define FN_ENTER(a) (ppc_trace_ring[ppc_trace_pos++ & 63] = (a))
#else
#define FN_ENTER(a) ((void)0)
#endif
void resume_point(uint32_t ctx, jmp_buf *jb);
void hle_OSLoadContext(void); void hle_OSSwitchFPUContext(void); void hle_pre_OSInitContext(void);
void hle_OSReport(void);
void hle_OSResetSystem(void);
void hle_OSGetResetButtonState(void);
void hle_AI_SRC_INIT(void);

/* The compiler's 64-bit division helpers (r3:r4 / r5:r6 -> r3:r4), done by the host. 0: divisor is zero. */
static inline int native_div2u(void) {
    uint64_t a = (uint64_t)P.r[3] << 32 | P.r[4], b = (uint64_t)P.r[5] << 32 | P.r[6];
    if (!b) return 0;
    a /= b; P.r[3] = (uint32_t)(a >> 32); P.r[4] = (uint32_t)a;
    return 1;
}
static inline int native_div2i(void) {
    uint64_t a = (uint64_t)P.r[3] << 32 | P.r[4], b = (uint64_t)P.r[5] << 32 | P.r[6];
    if (!b) return 0;
    int neg = (int)((P.r[3] ^ P.r[5]) >> 31);
    if (a >> 63) a = 0 - a;
    if (b >> 63) b = 0 - b;
    a /= b; if (neg) a = 0 - a;
    P.r[3] = (uint32_t)(a >> 32); P.r[4] = (uint32_t)a;
    return 1;
}
