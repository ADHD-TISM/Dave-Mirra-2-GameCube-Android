/* DSP interface block at 0xCC005000: mailboxes, CSR, ARAM DMA (instant), AI DMA regs.
   The DSP itself (ucode) is not emulated yet: mailbox traffic is logged. */
#include <stdlib.h>
#include "rt.h"
#include "hw.h"

uint8_t *ARAM;            /* 16 MB auxiliary RAM */
#define ARAM_SIZE 0x01000000u

enum { CSR = 0x500A, MB_IN_H = 0x5000, MB_IN_L = 0x5002, MB_OUT_H = 0x5004, MB_OUT_L = 0x5006,
       AR_MODE = 0x5016, AR_MM_H = 0x5020, AR_AR_H = 0x5024, AR_CNT_H = 0x5028, AR_CNT_L = 0x502A };
#define CSR_RES 0x0001
#define CSR_ARINT 0x0020
#define CSR_INTS (0x0008 | 0x0020 | 0x0080)   /* AIDINT, ARINT, DSPINT: write 1 to clear */

void dsp_init(void) {
    ARAM = calloc(1, ARAM_SIZE);
    if (!ARAM) fatal("out of memory (ARAM)");
    hw_set(AR_MODE, 2, 1);   /* ARAM ready */
}

static void aram_dma(void) {
    uint32_t mm = hw_get(AR_MM_H, 4) & 0x03FFFFE0, ar = hw_get(AR_AR_H, 4) & 0x03FFFFE0;
    uint32_t cnt = hw_get(AR_CNT_H, 4);
    int to_main = cnt >> 31;
    uint32_t n = cnt & 0x7FFFFFE0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t a = (ar + k) & (ARAM_SIZE - 1);
        if (to_main) W8(0x80000000 | (mm + k), ARAM[a]);
        else ARAM[a] = (uint8_t)R8(0x80000000 | (mm + k));
    }
    hw_set(AR_CNT_H, 4, cnt & 0x80000000u);
    hw_set(CSR, 2, hw_get(CSR, 2) | CSR_ARINT);
    dsp_irq_update();
}

/* DSP -> CPU mail queue. Reading the high half shows bit 15 while mail waits;
   reading the low half pops it. */
static uint32_t outq[64]; static unsigned out_r, out_w;
void dsp_send_mail(uint32_t m) {
    if (out_w - out_r < 64) outq[out_w++ & 63] = m;
}

/* Mail to the CPU with the DSP interrupt. */
void dsp_mail_irq(uint32_t m) {
    dsp_send_mail(m);
    hw_set(CSR, 2, hw_get(CSR, 2) | 0x80);   /* DSPINT */
    P.irq = 1;
}

/* AX command list: parsed here once the mixer exists. */
void ax_command_list(uint32_t addr);   /* ax.c */

/* CPU -> DSP mail: the ROM boot loader protocol, then ucode traffic. */
static uint32_t boot[16]; static int nboot, booted;
static void mail_in(uint32_t m) {
    if (log_mmio) logf_("dsp mail in %08x\n", m);
    if (!booted) {
        boot[nboot++] = m;
        if (nboot == 10) {
            /* 80F3A001 iram_mmem, 80F3C002 iram_addr, 80F3A002 iram_len, 80F3B002 dram_len?, 80F3D001 init_vec */
            uint32_t mmem = boot[1], len = boot[5];
            uint32_t h = 2166136261u;
            for (uint32_t k = 0; k < len; k++) h = (h ^ R8(0x80000000 | ((mmem + k) & 0x01FFFFFF))) * 16777619u;
            logf_("dsp ucode at %08x len %x fnv1a %08x\n", mmem, len, h);
            booted = 1;
            nboot = 0;
            dsp_mail_irq(0xDCD10000);   /* task manager: init done */
        }
        return;
    }
    /* AX: 0xBABE0000 | list size, then the list address; mixed at once (ax.c). */
    static int want_addr;
    if (want_addr) {
        want_addr = 0;
        ax_command_list(m);
        dsp_mail_irq(0xDCD10002);       /* yield: frame done */
        return;
    }
    if ((m >> 16) == 0xBABE) { want_addr = 1; return; }
    if (m == 0xCDD10001) dsp_mail_irq(0xDCD10001);   /* switch to next task: resume (only one task) */
}

/* AI DMA (0x5030 address, 0x5036 bit 15 enable + length in 32-byte blocks, 0x503A blocks left).
   Each buffer plays for len*32/4 stereo frames; at its start the next one is latched and AIDINT
   is raised, as on hardware. The PCM is handed to audio_push (big-endian s16 stereo). */
static uint64_t aid_next;   /* host ns when the current buffer ends */
static uint32_t aid_addr, aid_len;
void audio_push(const uint8_t *be_pcm, uint32_t bytes, int rate);

static int aid_rate(void) { return (hw_get(0x6C00, 4) & 0x40) ? 32000 : 48000; }

static void aid_start(uint64_t now) {
    aid_addr = hw_get(0x5030, 4) & 0x03FFFFE0;
    aid_len = (hw_get(0x5036, 2) & 0x7FFF) * 32;
    if ((aid_addr & 0x0FFFFFFF) + aid_len <= 0x01800000) audio_push(MEM1 + aid_addr, aid_len, aid_rate());
    aid_next = now + (uint64_t)aid_len / 4 * 1000000000ull / (uint64_t)aid_rate();
    hw_set(CSR, 2, hw_get(CSR, 2) | 0x08);   /* AIDINT */
    P.irq = 1;
}

void dsp_tick(uint64_t now) {
    if (!(hw_get(0x5036, 2) & 0x8000) || !aid_len) return;
    if (now >= aid_next) aid_start(aid_next + 2000000 < now ? now : aid_next);
}

uint32_t dsp_read(uint32_t off, int size) {
    if (off == 0x503A && size == 2) {
        if (!(hw_get(0x5036, 2) & 0x8000) || !aid_len) return 0;
        uint64_t now = host_ticks_ns();
        uint64_t left = aid_next > now ? (aid_next - now) * (uint64_t)aid_rate() * 4 / 1000000000ull / 32 : 0;
        return (uint32_t)left;
    }
    if (off == MB_IN_H && size == 2) return 0;          /* DSP has read our mail */
    if (off == MB_OUT_H) {
        uint32_t m = out_r != out_w ? (outq[out_r & 63] | 0x80000000u) : 0;
        if (size == 4) { if (out_r != out_w) out_r++; return m; }
        return m >> 16;
    }
    if (off == MB_OUT_L && size == 2) {
        uint32_t m = out_r != out_w ? outq[out_r++ & 63] : 0;
        return m & 0xFFFF;
    }
    return hw_get(off, size);
}

void dsp_write(uint32_t off, int size, uint32_t v) {
    if (off == CSR && size == 2) {
        uint16_t old = (uint16_t)hw_get(CSR, 2);
        uint16_t nv = (uint16_t)((v & ~CSR_INTS) | (old & CSR_INTS & ~v));
        nv &= ~CSR_RES;   /* reset finishes at once */
        if ((old & 4) && !(nv & 4)) {   /* HALT released: the ROM says hello */
            booted = 0; nboot = 0;
            dsp_send_mail(0x8071FEED);
        }
        hw_set(CSR, 2, nv);
        dsp_irq_update();
        return;
    }
    uint32_t was = hw_get(0x5036, 2);
    hw_set(off, size, v);
    if (off == 0x5036 && (v & 0x8000) && !(was & 0x8000)) aid_start(host_ticks_ns());
    if ((off == AR_CNT_L && size == 2) || (off == AR_CNT_H && size == 4)) aram_dma();
    if ((off == MB_IN_L && size == 2) || (off == MB_IN_H && size == 4))
        mail_in(hw_get(MB_IN_H, 4));
}
