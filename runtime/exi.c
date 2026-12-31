/* EXI bus: three channels at 0xCC006800 + 0x14*n (CPR, MAR, LENGTH, CR, DATA).
   Devices work byte by byte between chip select and deselect, as on hardware:
   - channel 0 device 0: memory card in slot A (file-backed, 59 blocks), see card_*;
   - channel 0 device 1: the "MX" chip: RTC, SRAM, IPL ROM (fonts not provided);
   - slot B (channel 1) and the rest: nothing attached.
   Transfers finish at once: TSTART clears and TCINT is set. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif
#include "rt.h"
#include "hw.h"

/* ------------------------------------------------------------ MX chip */
static uint8_t sram[64];

static void sram_init(void) {
    memset(sram, 0, sizeof sram);
    sram[0x12] = 0;      /* language: English */
    sram[0x13] = 0x2C;   /* flags: stereo, as Dolphin's default */
    /* SRAM-ex (from 0x14): flashID[2][12] stays zero; flashIDCheckSum[2] at 0x3a/0x3b must be
       ~sum(flashID) or the CARD library calls the card damaged. */
    sram[0x3A] = sram[0x3B] = 0xFF;
    uint16_t c = 0, ci = 0;
    for (int i = 0x0C; i < 0x14; i += 2) {
        uint16_t v = (uint16_t)(sram[i] << 8 | sram[i + 1]);
        c += v; ci += (uint16_t)~v;
    }
    sram[0] = c >> 8; sram[1] = (uint8_t)c; sram[2] = ci >> 8; sram[3] = (uint8_t)ci;
}

/* RTC counts seconds since 2000-01-01; the OS adds the SRAM counter bias. */
static uint32_t rtc(void) { return (uint32_t)(time(NULL) - 946684800); }

/* The first 4 bytes after select are the command (bit 31 write; 0x20000000 RTC,
   0x20000100 SRAM + (offset << 6), below that IPL ROM at cmd >> 6). */
static uint32_t mx_cmd, mx_pos;
static void mx_select(void) { mx_cmd = 0; mx_pos = 0; }
static uint8_t mx_xfer(uint8_t in) {
    uint32_t p = mx_pos++;
    if (p < 4) { mx_cmd = mx_cmd << 8 | in; return 0; }
    p -= 4;
    uint32_t a = mx_cmd & 0x7FFFFFFF;
    int wr = mx_cmd >> 31;
    if ((a & 0x7FFFFF00) == 0x20000000) return !wr && p < 4 ? (uint8_t)(rtc() >> (24 - 8 * p)) : 0;
    if ((a & 0x7FFFFF00) == 0x20000100) {
        p += (a - 0x20000100) >> 6;
        if (p >= 64) return 0;
        if (wr) { sram[p] = in; return 0; }
        return sram[p];
    }
    return 0;
}

/* ------------------------------------------------------------ memory card (slot A)
   59-block card: EXI ID 0x00000004 (4 Mbit, latency 4 bytes, 8 KB sectors), vendor ID 0xC221.
   Commands: 0x00 0x00 + ID read, 0x52 read array (4 address bytes, 4 dummy, data),
   0xF2 page program (4 address bytes, data), 0xF1 sector erase (2 address bytes),
   0xF4 chip erase, 0x83 read status, 0x89 clear status, 0x81 interrupt enable, 0x85 vendor ID,
   0x87 wake, 0x88 sleep. Program and erase raise EXIINT when deselected. */
#define CARD_SIZE 0x80000u
static uint8_t *card;
static FILE *card_file;
const char *card_path = "memcard/MemoryCardA.raw";
static uint8_t card_cmd, card_status = 0x41;   /* status: unlocked + ready */
static uint32_t card_pos, card_addr, card_args;
extern int log_exi;
static int card_wrote;

static void card_open(void) {
    card = malloc(CARD_SIZE);
    if (!card) fatal("out of memory (card)");
    memset(card, 0xFF, CARD_SIZE);   /* a blank card: the game offers to format it */
    card_file = fopen(card_path, "r+b");
    if (card_file) {
        size_t n = fread(card, 1, CARD_SIZE, card_file);
        if (n != CARD_SIZE) logf_("card: %s is %zu bytes, expected %u; the rest reads blank\n", card_path, n, CARD_SIZE);
    } else {
        char dir[1024]; snprintf(dir, sizeof dir, "%s", card_path);
        char *s = strrchr(dir, '/');
        if (s) { *s = 0;
#ifdef _WIN32
            _mkdir(dir);
#else
            mkdir(dir, 0755);
#endif
        }
        card_file = fopen(card_path, "w+b");
        if (!card_file) { logf_("card: cannot create %s: card works for this session only\n", card_path); return; }
        fwrite(card, 1, CARD_SIZE, card_file);
        fflush(card_file);
    }
}

int card_writes;   /* card writes so far: the phone app waits for these to stop before it quits */
static void card_save(uint32_t off, uint32_t n) {
    __atomic_fetch_add(&card_writes, 1, __ATOMIC_RELAXED);
    if (!card_file) return;
    fseek(card_file, (long)off, SEEK_SET);
    fwrite(card + off, 1, n, card_file);
    fflush(card_file);
}

static void card_select(void) { card_pos = 0; card_cmd = 0; card_args = 0; card_wrote = 0; }

static uint32_t rw_address(uint32_t a) {   /* 4 address bytes as the CARD library packs them */
    return (((a >> 24) & 0x7F) << 17) | (((a >> 16) & 0xFF) << 9) | (((a >> 8) & 3) << 7) | (a & 0x7F);
}

static uint8_t card_xfer(uint8_t in) {
    uint32_t p = card_pos++;
    if (p == 0) { card_cmd = in; return 0xFF; }
    switch (card_cmd) {
    case 0x00:   /* EXI ID: 0x00 0x00, then 4 bytes */
        if (p >= 2 && p < 6) return (uint8_t)(0x00000004u >> (8 * (5 - p)));
        return 0;
    case 0x83: return card_status;
    case 0x89: card_status &= ~0x18; return 0;
    case 0x81: return 0;   /* interrupt enable: completion always flags EXIINT; the CPR mask gates it */
    case 0x85: return p == 1 ? 0xC2 : p == 2 ? 0x21 : 0;
    case 0x87: case 0x88: return 0;
    case 0x52:   /* read array */
        if (p <= 4) { card_args = card_args << 8 | in; if (p == 4) card_addr = rw_address(card_args); return 0; }
        if (p < 9) return 0;   /* latency bytes */
        return card[card_addr++ & (CARD_SIZE - 1)];
    case 0xF2:   /* page program: data is ANDed in like flash; the page wraps at 128 bytes */
        if (p <= 4) { card_args = card_args << 8 | in; if (p == 4) card_addr = rw_address(card_args); return 0; }
        {
            uint32_t a = (card_addr & ~127u) | ((card_addr + (p - 5)) & 127u);
            card[a & (CARD_SIZE - 1)] = in;
            card_wrote = 1;
        }
        return 0;
    case 0xF1:   /* sector erase */
        if (p <= 2) { card_args = card_args << 8 | in; if (p == 2) card_addr = ((card_args >> 8) & 0x7F) << 17 | (card_args & 0xFF) << 9; }
        return 0;
    case 0xF4: return 0;
    default: {
        static int warned; if (warned++ < 8) logf_("card: unknown command %02x\n", card_cmd);
        return 0;
    }
    }
}

static void card_deselect(void) {
    int done = 0;
    if (card_cmd == 0xF2 && card_wrote) { card_save(card_addr & ~127u & (CARD_SIZE - 1), 128); done = 1; }
    if (card_cmd == 0xF1 && card_pos >= 3) {
        uint32_t s = card_addr & ~0x1FFFu & (CARD_SIZE - 1);
        memset(card + s, 0xFF, 0x2000); card_save(s, 0x2000); done = 1;
    }
    if (card_cmd == 0xF4 && card_pos >= 3) { memset(card, 0xFF, CARD_SIZE); card_save(0, CARD_SIZE); done = 1; }
    if (done) {   /* completion: EXIINT on channel 0 (CPR bit 0 masks it) */
        hw_set(0x6800, 4, hw_get(0x6800, 4) | 2);
        exi_irq_update();
    }
    if (log_mmio || log_exi) logf_("card: cmd %02x addr %05x bytes %u\n", card_cmd, card_addr, card_pos);
}

/* ------------------------------------------------------------ bus */
typedef struct { void (*sel)(void); uint8_t (*xfer)(uint8_t); void (*desel)(void); } Dev;
static const Dev dev_card = {card_select, card_xfer, card_deselect};
static const Dev dev_mx = {mx_select, mx_xfer, NULL};
static const Dev *cur_dev[3];

static const Dev *device(int ch, uint32_t cpr) {
    uint32_t cs = (cpr >> 7) & 7;
    if (ch == 0 && (cs & 1)) return &dev_card;
    if (ch == 0 && (cs & 2)) return &dev_mx;
    return NULL;
}

static void transfer(int ch) {
    uint32_t base = 0x6800 + 0x14 * ch;
    uint32_t cr = hw_get(base + 0xC, 4);
    const Dev *d = cur_dev[ch];
    int rw = (cr >> 2) & 3, dma = (cr >> 1) & 1;
    if (dma) {
        uint32_t mar = hw_get(base + 4, 4) & 0x03FFFFE0, len = hw_get(base + 8, 4);
        for (uint32_t k = 0; k < len; k++) {
            uint32_t a = 0x80000000 | (mar + k);
            if (rw == 0) W8(a, d ? d->xfer(0) : 0xFF);
            else if (d) d->xfer((uint8_t)R8(a));
        }
    } else {
        int n = ((cr >> 4) & 3) + 1;
        uint32_t data = hw_get(base + 0x10, 4), out = 0;
        for (int k = 0; k < n; k++) {
            uint8_t in = rw == 0 ? 0 : (uint8_t)(data >> (24 - 8 * k));
            uint8_t o = d ? d->xfer(in) : 0xFF;
            out |= (uint32_t)o << (24 - 8 * k);
        }
        if (rw != 1) hw_set(base + 0x10, 4, out);
    }
    hw_set(base + 0xC, 4, cr & ~1u);
    hw_set(base, 4, hw_get(base, 4) | 8);   /* TCINT */
    exi_irq_update();
}

uint32_t exi_read(uint32_t off, int size) {
    uint32_t v = hw_get(off, size);
    int ch = (off - 0x6800) / 0x14, reg = (off - 0x6800) % 0x14;
    extern int log_exi;
    if (log_exi && ch == 0 && reg == 0) logf_("exi0 r cpr %08x\n", v);
    if (ch < 3 && reg == 0 && size == 4) {
        /* EXT bit 12: a card is in slot A (channel 0); slot B is empty */
        v &= ~0x1000u;
        if (ch == 0 && card) v |= 0x1000;
    }
    return v;
}

int log_exi;
void exi_write(uint32_t off, int size, uint32_t v) {
    int ch = (off - 0x6800) / 0x14, reg = (off - 0x6800) % 0x14;
    if (log_exi && ch == 0) logf_("exi0 w%d reg %02x = %08x\n", size * 8, reg, v);
    uint32_t base = 0x6800 + 0x14 * ch;
    if (ch >= 3) { hw_set(off, size, v); return; }
    if (reg == 0 && size == 4) {
        uint32_t old = hw_get(base, 4);
        /* interrupt status bits (1, 3, 11) clear by writing 1 */
        uint32_t keep = old & 0x80A & ~(v & 0x80A);
        uint32_t nv = (v & ~0x80Au) | keep;
        hw_set(base, 4, nv);   /* before the hooks: a deselect may set EXIINT */
        if (((nv >> 7) & 7) != ((old >> 7) & 7)) {
            if (cur_dev[ch] && cur_dev[ch]->desel) cur_dev[ch]->desel();
            cur_dev[ch] = device(ch, nv);
            if (cur_dev[ch]) cur_dev[ch]->sel();
        }
        exi_irq_update();
        return;
    }
    hw_set(off, size, v);
    if (reg == 0xC && (v & 1)) transfer(ch);
}

void exi_init(void) { sram_init(); card_open(); }
