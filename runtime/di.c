/* Disc interface at 0xCC006000, reading the ISO. Commands finish at once (TCINT). */
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "hw.h"
#ifdef _WIN32
#define FSEEK64 _fseeki64
#else
#define FSEEK64 fseeko
#endif

enum { DISR = 0x6000, DICVR = 0x6004, CMD0 = 0x6008, CMD1 = 0x600C, CMD2 = 0x6010,
       DIMAR = 0x6014, DILEN = 0x6018, DICR = 0x601C, DIIMM = 0x6020, DICFG = 0x6024 };

static FILE *iso;
const char *iso_path;

void di_init(void) {
    if (!iso_path) return;
    iso = fopen(iso_path, "rb");
    if (!iso) fatal("cannot open disc image %s", iso_path);
}

static void dma_from_disc(uint64_t off, uint32_t mar, uint32_t len) {
    static uint8_t buf[1 << 16];
    if (!iso) fatal("disc read with no --image");
    if (FSEEK64(iso, (long long)off, SEEK_SET)) fatal("disc seek to %llx failed", (unsigned long long)off);
    while (len) {
        uint32_t n = len < sizeof buf ? len : sizeof buf;
        size_t got = fread(buf, 1, n, iso);
        if (got < n) memset(buf + got, 0, n - got);
        if ((mar & 0x0FFFFFFF) + n > 0x01800000) fatal("disc DMA past MEM1 (%08x + %x)", mar, n);
        memcpy(MEM1 + (mar & 0x01FFFFFF), buf, n);
        mar += n; len -= n;
    }
}

static void command(void) {
    uint32_t c0 = hw_get(CMD0, 4), c1 = hw_get(CMD1, 4), c2 = hw_get(CMD2, 4);
    uint32_t mar = hw_get(DIMAR, 4) & 0x03FFFFE0, len = hw_get(DILEN, 4);
    uint32_t cr = hw_get(DICR, 4);
    switch (c0 >> 24) {
    case 0xA8:   /* read: c1 = offset / 4, c2 = length */
        if (log_mmio) logf_("di read %09llx len %x -> %08x\n", (unsigned long long)c1 << 2, c2, mar);
        if (cr & 2) dma_from_disc((uint64_t)c1 << 2, mar, len);
        hw_set(DILEN, 4, 0);
        break;
    case 0x12: { /* inquiry: revision/date block */
        static const uint8_t inq[32] = {0, 0, 0, 2, 0x20, 0x01, 0x06, 0x08, 0x61};
        for (uint32_t k = 0; k < len && k < 32; k++) W8(0x80000000 | (mar + k), inq[k]);
        hw_set(DILEN, 4, 0);
        break;
    }
    case 0xE0: hw_set(DIIMM, 4, 0); break;            /* request error: none */
    case 0xE2: hw_set(DIIMM, 4, 0); break;            /* audio stream status: idle */
    case 0xAB: case 0xE1: case 0xE3: case 0xE4: break; /* seek, stream, stop motor, stream config */
    default:
        logf_("di: unknown command %08x %08x %08x\n", c0, c1, c2);
    }
    hw_set(DICR, 4, cr & ~1u);
    hw_set(DISR, 4, hw_get(DISR, 4) | 0x10);   /* TCINT */
    P.irq = 1;
}

uint32_t di_read(uint32_t off, int size) { return hw_get(off, size); }

void di_write(uint32_t off, int size, uint32_t v) {
    if (off == DISR && size == 4) {
        uint32_t old = hw_get(DISR, 4);
        uint32_t ints = 0x54;   /* BRKINT, TCINT, DEINT: write 1 to clear */
        hw_set(DISR, 4, (v & ~ints & ~1u) | (old & ints & ~v));
        P.irq = 1;
        return;
    }
    if (off == DICVR && size == 4) {
        uint32_t old = hw_get(DICVR, 4);
        hw_set(DICVR, 4, (v & 2) | (old & 4 & ~v));   /* cover closed; CVRINT write-1-clear */
        return;
    }
    hw_set(off, size, v);
    if (off == DICR && (v & 1)) command();
}

int di_irq(void) {
    uint32_t s = hw_get(DISR, 4), c = hw_get(DICVR, 4);
    return ((s & 0x10) && (s & 0x08)) || ((s & 0x04) && (s & 0x02)) || ((s & 0x40) && (s & 0x20)) ||
           ((c & 4) && (c & 2));
}

/* Plain read for start-up (boot.bin, DOL, FST); 1 on success. */
int disc_read(uint64_t off, void *dst, uint32_t n) {
    if (!iso || FSEEK64(iso, (long long)off, SEEK_SET)) return 0;
    return fread(dst, 1, n, iso) == n;
}
