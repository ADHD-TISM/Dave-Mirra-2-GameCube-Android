/* Hardware register blocks, PI interrupt cause/mask, VI retrace timing, decrementer.
   Unknown registers are plain shadow registers (hwreg). */
#include <pthread.h>
#include <unistd.h>
#include "rt.h"
#include "hw.h"

enum { PI_INTSR = 0x3000, PI_INTMR = 0x3004, VI_POS = 0x202C, VI_DI0 = 0x2030 };

/* ---- VI: one field every 1/59.94 s; all enabled display interrupts fire once per field. */
static uint64_t vi_t0, vi_field;
#define FIELD_NS 16683350ull

static void vi_tick(uint64_t now) {
    uint64_t f = (now - vi_t0) / FIELD_NS;
    if (f == vi_field) return;
    vi_field = f;
    si_poll();
    for (int i = 0; i < 4; i++) {
        uint32_t r = hw_get(VI_DI0 + 4 * i, 4);
        if (r & (1u << 28)) hw_set(VI_DI0 + 4 * i, 4, r | 0x80000000u);
    }
}

static uint32_t vi_pos(uint64_t now) {
    uint32_t line = 1 + (uint32_t)(((now - vi_t0) % FIELD_NS) * 263 / FIELD_NS);
    return line << 16 | 1;
}

/* ---- PI cause register, built from each block's own status. */
static uint32_t pi_cause(void) {
    uint32_t c = 1u << 16;   /* reset switch not pressed */
    for (int i = 0; i < 4; i++) {
        uint32_t r = hw_get(VI_DI0 + 4 * i, 4);
        if ((r & 0x80000000u) && (r & (1u << 28))) c |= 1u << 8;
    }
    uint32_t csr = hw_get(0x500A, 2);
    if (((csr & 0x08) && (csr & 0x10)) || ((csr & 0x20) && (csr & 0x40)) || ((csr & 0x80) && (csr & 0x100)))
        c |= 1u << 6;
    for (int ch = 0; ch < 3; ch++) {
        uint32_t cpr = hw_get(0x6800 + 0x14 * ch, 4);
        if (((cpr & 2) && (cpr & 1)) || ((cpr & 8) && (cpr & 4)) || ((cpr & 0x800) && (cpr & 0x400)))
            c |= 1u << 4;
    }
    if (di_irq()) c |= 1u << 2;
    if (si_irq()) c |= 1u << 3;
    if (pe_irq_token()) c |= 1u << 9;
    if (pe_irq_finish()) c |= 1u << 10;
    c |= hw_get(PI_INTSR, 4) & 0x0828;   /* DI, SI, AI, PE token/finish, CP: set by their blocks */
    return c;
}

int pi_pending(void) { return (pi_cause() & hw_get(PI_INTMR, 4) & 0xFFFF) != 0; }
void pi_raise(int bit) { hw_set(PI_INTSR, 4, hw_get(PI_INTSR, 4) | (1u << bit)); P.irq = 1; }
void pi_clear(int bit) { hw_set(PI_INTSR, 4, hw_get(PI_INTSR, 4) & ~(1u << bit)); }

/* ---- decrementer: fires once when it passes zero after a write. */
static int dec_live;
void dec_armed(void) { dec_live = 1; P.irq = 1; }
int dec_pending(void) {
    if (dec_live && (int32_t)dec_read() < 0) { dec_live = 0; return 1; }
    return 0;
}

/* ---- AI: sample counter runs while PSTAT is set, at 48 kHz (AFR=1) or 32 kHz. */
static uint64_t ai_t0; static uint32_t ai_base;
static uint32_t ai_count(void) {
    uint32_t cr = hw_get(0x6C00, 4);
    if (!(cr & 1)) return ai_base;
    uint64_t rate = (cr & 2) ? 48000 : 32000;
    return ai_base + (uint32_t)((host_ticks_ns() - ai_t0) * rate / 1000000000ull);
}
static void ai_write(uint32_t v) {
    uint32_t old = hw_get(0x6C00, 4);
    uint32_t n = ai_count();
    if (v & 0x20) n = 0;                       /* SCRESET */
    ai_base = n; ai_t0 = host_ticks_ns();
    uint32_t ints = 8;                         /* AIINT: write 1 to clear */
    hw_set(0x6C00, 4, (v & ~0x20u & ~ints) | (old & ints & ~v));
}

uint64_t vi_field_count(void) { return vi_field; }

void hw_tick(void) { uint64_t now = host_ticks_ns(); vi_tick(now); dsp_tick(now); gx_kick(); pe_take(); }

uint32_t hw_read(uint32_t off, int size) {
    if (off >= 0x6800 && off < 0x6840) return exi_read(off, size);
    if (off >= 0x5000 && off < 0x5200) return dsp_read(off, size);
    if (off >= 0x6000 && off < 0x6040) return di_read(off, size);
    if (off >= 0x6400 && off < 0x6500) return si_read(off, size);
    if (off == PI_INTSR && size == 4) return pi_cause();
    if (off >= 0x1000 && off < 0x1100) { gx_kick(); pe_take(); }
    if (off == 0x6C08 && size == 4) return ai_count();
    if (off == VI_POS) { uint32_t p = vi_pos(host_ticks_ns()); return size == 4 ? p : p >> 16; }
    return hw_get(off, size);
}

void hw_write(uint32_t off, int size, uint32_t v) {
    if (off >= 0x6800 && off < 0x6840) { exi_write(off, size, v); return; }
    if (off >= 0x5000 && off < 0x5200) { dsp_write(off, size, v); return; }
    if (off >= 0x6000 && off < 0x6040) { di_write(off, size, v); return; }
    if (off >= 0x6400 && off < 0x6500) { si_write(off, size, v); return; }
    if (off >= 0x1000 && off < 0x1100 && pe_write(off, size, v)) return;
    if (off == 0x6C00 && size == 4) { ai_write(v); return; }
    if (off == PI_INTSR) {   /* write 1 clears the latched causes */
        hw_set(PI_INTSR, 4, hw_get(PI_INTSR, 4) & ~v);
        return;
    }
    hw_set(off, size, v);
    if (off == PI_INTMR || (off >= VI_DI0 && off < VI_DI0 + 16)) P.irq = 1;
}

void exi_irq_update(void) { P.irq = 1; }
void dsp_irq_update(void) { P.irq = 1; }


ppcfn hle_lookup(uint32_t a) { (void)a; return 0; }

/* A 1 kHz ticker makes the recompiled code look at interrupts (IRQ_CHECK on back edges). */
static void *ticker(void *arg) {
    (void)arg;
    for (;;) { usleep(1000); P.irq = 1; }
    return NULL;
}
#ifdef _WIN32
#include <windows.h>
#endif
void hw_init(void) {
#ifdef _WIN32
    timeBeginPeriod(1);   /* else usleep(1000) sleeps a whole 15.6 ms scheduler tick */
#endif
    vi_t0 = host_ticks_ns();
    pthread_t t; pthread_create(&t, NULL, ticker, NULL);
}
