/* GX command processor: parses the FIFO stream the CPU writes through the write-gather pipe
   (and display lists it calls). Keeps CP/XF/BP register state. Drawing is not done yet:
   primitives are walked (their size comes from the vertex descriptor) and counted.
   PE draw-done / token raise the PE interrupts. */
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>
#include <semaphore.h>
#include <unistd.h>
#include "rt.h"
#include "hw.h"

uint32_t cp_reg[256];
uint32_t bp_reg[256];
uint32_t xf_mem[0x1000];   /* XF memory: 0x0000-0x0fff matrices/lights; registers at 0x1000+ */
uint32_t xf_reg[0x100];

uint64_t gx_prims, gx_verts, gx_dl_calls;

enum { PE_CTRL = 0x100A, PE_TOKEN = 0x100E };

/* ---- vertex size from VCD + VAT */
static const int comp_size[8] = {1, 1, 2, 2, 4, 0, 0, 0};

static int vertex_size(int fmt) {
    uint32_t lo = cp_reg[0x50], hi = cp_reg[0x60];
    uint32_t a = cp_reg[0x70 + fmt], b = cp_reg[0x80 + fmt], c = cp_reg[0x90 + fmt];
    int size = 0;
    size += lo & 1;                                   /* position matrix index */
    for (int t = 0; t < 8; t++) size += (lo >> (1 + t)) & 1;   /* tex matrix indices */
    int pos = (lo >> 9) & 3, nrm = (lo >> 11) & 3, c0 = (lo >> 13) & 3, c1 = (lo >> 15) & 3;
    static const int idx[4] = {0, 0, 1, 2};
    /* position */
    if (pos == 1) size += ((a & 1) ? 3 : 2) * comp_size[(a >> 1) & 7];
    else size += idx[pos];
    /* normal: NBT with "normal index 3" has three indices */
    if (nrm == 1) size += ((a >> 9) & 1 ? 9 : 3) * comp_size[(a >> 10) & 7];
    else if (nrm >= 2) size += idx[nrm] * (((a >> 9) & 1) && ((a >> 31) & 1) ? 3 : 1);
    /* colours */
    static const int col_size[8] = {2, 3, 4, 2, 3, 4, 0, 0};
    if (c0 == 1) size += col_size[(a >> 14) & 7]; else size += idx[c0];
    if (c1 == 1) size += col_size[(a >> 18) & 7]; else size += idx[c1];
    /* texture coordinates: count bit and format per unit */
    int tcnt[8] = {(a >> 21) & 1, b & 1, (b >> 9) & 1, (b >> 18) & 1, (b >> 27) & 1, (c >> 5) & 1, (c >> 14) & 1, (c >> 23) & 1};
    int tfmt[8] = {(a >> 22) & 7, (b >> 1) & 7, (b >> 10) & 7, (b >> 19) & 7, (b >> 28) & 7, (c >> 6) & 7, (c >> 15) & 7, (c >> 24) & 7};
    for (int t = 0; t < 8; t++) {
        int m = (hi >> (2 * t)) & 3;
        if (m == 1) size += (tcnt[t] ? 2 : 1) * comp_size[tfmt[t]];
        else size += idx[m];
    }
    return size;
}

/* ---- register writes */
/* Graphics thread -> game thread: PE events wait here until the game thread takes them
   (pe_take, from hw_tick and PE reads), so hwreg has one writer. Bits 2 token, 3 finish,
   8 new token value. */
static _Atomic uint32_t pe_events, pe_token_val;
static void pe_signal(uint32_t ev, uint32_t token) {
    if (ev & 0x100) atomic_store(&pe_token_val, token & 0xFFFF);
    atomic_fetch_or(&pe_events, ev);
    P.irq = 1;
}
void pe_take(void) {
    if (!atomic_load_explicit(&pe_events, memory_order_relaxed)) return;
    uint32_t ev = atomic_exchange(&pe_events, 0);
    if (ev & 0x100) hw_set(PE_TOKEN, 2, atomic_load(&pe_token_val));
    if (ev & 12) hw_set(PE_CTRL, 2, hw_get(PE_CTRL, 2) | (ev & 12));
}

/* --tl-compare: one frame's top-level commands are recorded and replayed through both
   transform paths (gxr.c). Indexed XF loads are recorded as the words they loaded. */
int gx_replaying;
static uint8_t *rec_buf; static size_t rec_n, rec_cap; static int recording;
static void rec_add(const uint8_t *p, size_t n) {
    if (rec_n + n > rec_cap) { rec_cap = (rec_n + n) * 2; rec_buf = realloc(rec_buf, rec_cap); if (!rec_buf) fatal("oom"); }
    memcpy(rec_buf + rec_n, p, n); rec_n += n;
}
void gx_rec_start(void) { rec_n = 0; recording = 1; }
void gx_rec_stop(void) { recording = 0; }

static void bp_write(uint32_t v) {
    uint32_t reg = v >> 24, val = v & 0xFFFFFF;
    if (reg == 0xFE) { bp_reg[0xFE] = val; return; }           /* mask for the next write */
    uint32_t mask = bp_reg[0xFE] ? bp_reg[0xFE] : 0xFFFFFF;
    bp_reg[0xFE] = 0;
    uint32_t was = bp_reg[reg];
    bp_reg[reg] = (bp_reg[reg] & ~mask) | (val & mask);
    if (bp_reg[reg] != was && !(reg >= 0xE0 && reg <= 0xE7)) gxr_dirty = 1;
    gxr_bp(reg, bp_reg[reg]);
    if (gx_replaying) return;   /* the game already had these events */
    switch (reg) {
    case 0x45: pe_signal(8, 0); break;                          /* PE_DONE: draw done */
    case 0x47: pe_signal(0x100, val); break;        /* token, no interrupt */
    case 0x48: pe_signal(0x104, val); break;                        /* token with interrupt */
    }
}

static void xf_write(uint32_t addr, uint32_t v) {
    if (addr < 0x1000) { if (xf_mem[addr] != v) { xf_mem[addr] = v; gxr_xf_touch(addr); } }
    else if (addr < 0x1100) {
        if (addr >= 0x101A && addr <= 0x101F && xf_reg[addr - 0x1000] != v) gxr_dirty = 1;
        xf_reg[addr - 0x1000] = v;
    }
}

/* ---- stream parser. Returns bytes used, 0 if the command is not complete yet. */
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }

static int run_dl(uint32_t addr, uint32_t size, int depth);

static int want;   /* after a 0 result: how many bytes the command needs before it is worth another look */
static int command_(const uint8_t *p, int n, int depth);
static int command(const uint8_t *p, int n, int depth) {
    int used = command_(p, n, depth);
    if (!recording || depth || !used) return used;
    if (p[0] >= 0x20 && p[0] <= 0x38 && !(p[0] & 7)) {   /* indexed XF load -> plain XF write of what it loaded */
        uint32_t v = rd32(p + 1), len = ((v >> 12) & 15) + 1, xa = v & 0xFFF;
        uint8_t h[5] = {0x10, 0, (uint8_t)(len - 1), (uint8_t)(xa >> 8), (uint8_t)xa};
        rec_add(h, 5);
        for (uint32_t k = 0; k < len; k++) { uint32_t w = xa + k < 0x1000 ? xf_mem[xa + k] : xf_reg[xa + k - 0x1000]; uint8_t b[4] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w}; rec_add(b, 4); }
    } else rec_add(p, (size_t)used);
    return used;
}
/* Replay the recorded commands (no PE events). */
int gx_dl_depth;   /* > 0 while a display list runs */
void gx_replay(void) {
    if (recording) return;
    uint64_t c[3] = {gx_prims, gx_verts, gx_dl_calls};
    gx_replaying = 1;
    for (size_t pos = 0; pos < rec_n;) { int u = command_(rec_buf + pos, (int)(rec_n - pos), 0); if (!u) break; pos += (size_t)u; }
    gx_replaying = 0;
    gx_prims = c[0]; gx_verts = c[1]; gx_dl_calls = c[2];   /* replays are not the game's work */
}
static int command_(const uint8_t *p, int n, int depth) {
    uint8_t op = p[0];
    switch (op) {
    case 0x00: return 1;
    case 0x08: if (n < 6) { want = 6; return 0; } cp_reg[p[1]] = rd32(p + 2); return 6;
    case 0x10: {
        if (n < 5) { want = 5; return 0; }
        int cnt = (int)rd16(p + 1) + 1;
        uint32_t addr = rd16(p + 3);
        if (n < 5 + 4 * cnt) { want = 5 + 4 * cnt; return 0; }
        for (int k = 0; k < cnt; k++) xf_write(addr + k, rd32(p + 5 + 4 * k));
        return 5 + 4 * cnt;
    }
    case 0x20: case 0x28: case 0x30: case 0x38:
        if (n < 5) { want = 5; return 0; }
        {   /* indexed XF load: index 16, size-1 4 bits, address 12 bits; array 0xC + (op-0x20)/8 */
            uint32_t v = rd32(p + 1), index = v >> 16, len = ((v >> 12) & 15) + 1, xa = v & 0xFFF;
            int arr = 0xC + ((op - 0x20) >> 3);
            uint32_t base = cp_reg[0xA0 + arr] & 0x03FFFFFF, stride = cp_reg[0xB0 + arr] & 0xFF;
            for (uint32_t k = 0; k < len; k++) xf_write(xa + k, R32(0x80000000 | (base + index * stride + 4 * k)));
        }
        return 5;
    case 0x40:
        if (n < 9) { want = 9; return 0; }
        gx_dl_calls++;
        if (depth < 4) { gx_dl_depth++; run_dl(rd32(p + 1), rd32(p + 5), depth + 1); gx_dl_depth--; }
        return 9;
    case 0x44: case 0x48: return 1;
    case 0x61: if (n < 5) { want = 5; return 0; } bp_write(rd32(p + 1)); return 5;
    }
    if (op >= 0x80 && op < 0xC0) {
        if (n < 3) { want = 3; return 0; }
        int cnt = (int)rd16(p + 1);
        int vs = vertex_size(op & 7);
        if (n < 3 + cnt * vs) { want = 3 + cnt * vs; return 0; }
        gx_prims++; gx_verts += cnt;
        gxr_draw(op, cnt, p + 3);
        return 3 + cnt * vs;
    }
    static int warned;
    if (warned++ < 8) logf_("gx: unknown command %02x (depth %d)\n", op, depth);
    return 1;
}

static int run_dl(uint32_t addr, uint32_t size, int depth) {
    if ((addr & 0x0FFFFFFF) + size > 0x01800000) { logf_("gx: display list %08x+%x outside MEM1\n", addr, size); return 0; }
    const uint8_t *p = MEM1 + (addr & 0x01FFFFFF);
    uint32_t pos = 0;
    while (pos < size) {
        int used = command(p + pos, (int)(size - pos), depth);
        if (!used) break;
        pos += used;
    }
    return 1;
}

/* ---- FIFO input: bytes arrive in pieces; keep the unparsed tail. */
static uint8_t *fifo; static int fifo_len, fifo_cap, fifo_need;

static void consume(const void *data, int n) {
    if (fifo_len + n > fifo_cap) {
        fifo_cap = (fifo_len + n) * 2 + 4096;
        fifo = realloc(fifo, fifo_cap);
        if (!fifo) fatal("out of memory (gx fifo)");
    }
    memcpy(fifo + fifo_len, data, n);
    fifo_len += n;
    if (fifo_len < fifo_need) return;   /* the command at the front is still arriving */
    fifo_need = 0;
    int pos = 0;
    while (pos < fifo_len) {
        int used = command(fifo + pos, fifo_len - pos, 0);
        if (!used) { fifo_need = want; break; }
        pos += used;
    }
    if (pos) { if (fifo_len > pos) memmove(fifo, fifo + pos, fifo_len - pos); fifo_len -= pos; }
}

/* ---- the graphics thread: the game thread queues FIFO bytes, this thread parses and draws,
   as the GameCube's GPU runs beside its CPU (the game already syncs with draw-done and tokens).
   It owns the GL context. Without a window everything runs on the game thread. */
#define RING (4u << 20)
static uint8_t *ring;
static _Atomic uint32_t head, tail;      /* bytes ever written / read */
static uint32_t pending;                 /* game thread: written but not yet shown to the other side */
static _Atomic int asleep; static sem_t wake;
uint64_t gx_wait_ns;                     /* time the graphics thread had nothing to do */

static void *gx_main(void *arg) {
    (void)arg;
#ifdef __ANDROID__
    android_thread_started();
#endif
    for (;;) {
        uint32_t t = atomic_load_explicit(&tail, memory_order_relaxed), h = atomic_load_explicit(&head, memory_order_acquire);
        if (h == t) {
            uint64_t t0 = host_ticks_ns();
            atomic_store(&asleep, 1);
            if (atomic_load(&head) == t) while (sem_wait(&wake) != 0) {}
            else if (!atomic_exchange(&asleep, 0)) while (sem_wait(&wake) != 0) {}   /* a wake-up is on its way: take it */
            gx_wait_ns += host_ticks_ns() - t0;
            continue;
        }
        uint32_t n = h - t, at = t & (RING - 1);
        if (n > RING - at) n = RING - at;
        if (n > 65536) n = 65536;
        consume(ring + at, (int)n);
        atomic_store_explicit(&tail, t + n, memory_order_release);
    }
    return NULL;
}
void gx_init(int threaded) {
    if (!threaded) return;
    ring = malloc(RING);
    if (!ring) fatal("out of memory (gx ring)");
    sem_init(&wake, 0, 0);
    pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 8 << 20);
    if (pthread_create(&t, &a, gx_main, NULL)) fatal("pthread_create failed (graphics thread)");
}
/* Show the queued bytes to the graphics thread (also from hw_tick, so nothing waits long). */
void gx_kick(void) {
    if (!pending) return;
    atomic_fetch_add(&head, pending); pending = 0;
    if (atomic_exchange(&asleep, 0)) sem_post(&wake);
}
void gx_fifo_write(const void *data, int n) {
    if (!ring) { consume(data, n); return; }
    const uint8_t *d = data;
    uint32_t h = atomic_load_explicit(&head, memory_order_relaxed) + pending;
    if (h + n - atomic_load_explicit(&tail, memory_order_acquire) > RING) {
        gx_kick();
        while (h + n - atomic_load_explicit(&tail, memory_order_acquire) > RING) usleep(100);
    }
    uint32_t at = h & (RING - 1);
    if (at + n <= RING) { if (n == 4) memcpy(ring + at, d, 4); else memcpy(ring + at, d, n); }   /* 4: inline */
    else for (int k = 0; k < n; k++) ring[(h + k) & (RING - 1)] = d[k];
    pending += n;
    /* big enough, or maybe a draw-done / token write (BP 0x45, 0x48) the game will wait for */
    if (pending >= 4096 || (n == 4 && (d[0] == 0x45 || d[0] == 0x48))) gx_kick();
}

void gx_fifo_reset_wpar(uint32_t v) { (void)v; }

/* PE registers: interrupt status bits 2 (token) and 3 (finish) clear by writing 1. */
int pe_write(uint32_t off, int size, uint32_t v) {
    if (off != PE_CTRL || size != 2) return 0;
    uint32_t old = hw_get(PE_CTRL, 2);
    hw_set(PE_CTRL, 2, (v & 3) | (old & 0xC & ~v));
    P.irq = 1;
    return 1;
}
int pe_irq_token(void) { uint32_t c = hw_get(PE_CTRL, 2); return (c & 4) && (c & 1); }
int pe_irq_finish(void) { uint32_t c = hw_get(PE_CTRL, 2); return (c & 8) && (c & 2); }
