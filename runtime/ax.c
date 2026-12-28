/* AX ucode HLE (early GameCube AX, as this game's command lists and voice blocks show).

   A command list (u16 words) holds: 0 SETUP(addr), 7 SET_LR(addr), 2 PB_ADDR(addr),
   3 PROCESS, 4/5 MIX_AUXA/B(write, read), 6 UPLOAD_LRS(addr), 0xD MORE(addr),
   0xE OUTPUT(surround addr, LR addr), 0xF END. One list mixes 5 x 32 samples.

   Voice block (PB), u16 word offsets, checked against a live voice of this game:
    0 next hi/lo, 2 this, 4 src_type (0 polyphase, 1 linear, 2 none), 5 coef_select,
    6 mixer_control (1 auxA, 2 auxB, 4 surround, 8 ramp), 7 running, 8 is_stream,
    9-26 mixer: L, dL, R, dR, AL, dAL, AR, dAR, BL, dBL, BR, dBR, BS, dBS, S, dS, AS, dAS,
   27-33 initial time delay, 34-38 updates per ms, 39-40 update data,
   41-49 dpop, 50 vol, 51 vol delta, 52-54 unknown,
   55 looping, 56 format (0 ADPCM, 0x0A PCM16, 0x19 PCM8), 57-58 loop, 59-60 end, 61-62 cur,
   63-78 ADPCM coefs, 79 gain, 80 pred_scale, 81 yn1, 82 yn2,
   83-84 ratio (16.16), 85 frac, 86-89 last samples, 90-92 ADPCM loop pred_scale/yn1/yn2. */
#include <string.h>
#include "rt.h"

extern uint8_t *ARAM;
#define ARAM_MASK 0x00FFFFFFu
#define N 160

static int32_t mainL[N], mainR[N], mainS[N], auxAL[N], auxAR[N], auxAS[N], auxBL[N], auxBR[N], auxBS[N];
static int32_t *bufs[9] = {mainL, mainR, mainS, auxAL, auxAR, auxAS, auxBL, auxBR, auxBS};

static inline uint32_t g16(uint32_t a) { return R16(0x80000000 | (a & 0x01FFFFFF)); }
static inline uint32_t g32(uint32_t a) { return g16(a) << 16 | g16(a + 2); }
static inline int16_t clamp16(int32_t v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }

static void setup(uint32_t a) {
    for (int b = 0; b < 9; b++) {
        int32_t v = (int32_t)g32(a + 6 * b);
        int16_t d = (int16_t)g16(a + 6 * b + 4);
        for (int i = 0; i < N; i++) { bufs[b][i] = v; v += d; }
    }
}

static void set_lr(uint32_t a) {
    for (int i = 0; i < N; i++) { int32_t s = (int32_t)g32(a + 4 * i); mainL[i] = mainR[i] = s; mainS[i] = 0; }
}

static void upload_lrs(uint32_t a) {
    for (int i = 0; i < N; i++) { W32(a + 4 * i, (uint32_t)mainL[i]); W32(a + 4 * N + 4 * i, (uint32_t)mainR[i]); W32(a + 8 * N + 4 * i, (uint32_t)mainS[i]); }
}

/* Aux: the CPU's effect callback gets the aux buffers (L, R, S) at write and gives back
   processed L, R, S at read, which are added to the main buffers. */
static void mix_aux(int which, uint32_t wr, uint32_t rd) {
    int32_t *l = which ? auxBL : auxAL, *r = which ? auxBR : auxAR, *s = which ? auxBS : auxAS;
    if (wr) for (int i = 0; i < N; i++) { W32(wr + 4 * i, (uint32_t)l[i]); W32(wr + 4 * N + 4 * i, (uint32_t)r[i]); W32(wr + 8 * N + 4 * i, (uint32_t)s[i]); }
    if (rd) for (int i = 0; i < N; i++) {
        mainL[i] += (int32_t)g32(rd + 4 * i); mainR[i] += (int32_t)g32(rd + 4 * N + 4 * i); mainS[i] += (int32_t)g32(rd + 8 * N + 4 * i);
    }
}

static void output(uint32_t surround, uint32_t lr) {
    for (int i = 0; i < N; i++) W32(surround + 4 * i, (uint32_t)mainS[i]);
    /* as Dolphin: right first, then left */
    for (int i = 0; i < N; i++) { W16(lr + 4 * i, (uint16_t)clamp16(mainR[i])); W16(lr + 4 * i + 2, (uint16_t)clamp16(mainL[i])); }
}

/* ---- one voice */
typedef struct { uint16_t w[96]; } PB;

static int16_t next_sample(PB *pb) {
    uint16_t *w = pb->w;
    if (!w[7]) return 0;
    uint32_t cur = (uint32_t)w[61] << 16 | w[62], end = (uint32_t)w[59] << 16 | w[60];
    int fmt = w[56];
    int32_t s = 0;
    if (fmt == 0) {   /* ADPCM: addresses count nibbles; each 8-byte frame starts with a header byte */
        if ((cur & 15) == 0) { w[80] = ARAM[(cur >> 1) & ARAM_MASK]; cur += 2; }
        int nib = (ARAM[(cur >> 1) & ARAM_MASK] >> ((cur & 1) ? 0 : 4)) & 15;
        if (nib >= 8) nib -= 16;
        int ps = w[80], scale = 1 << (ps & 15), ci = (ps >> 4) & 7;
        int32_t c1 = (int16_t)w[63 + 2 * ci], c2 = (int16_t)w[64 + 2 * ci];
        int32_t yn1 = (int16_t)w[81], yn2 = (int16_t)w[82];
        s = clamp16(scale * nib + ((0x400 + c1 * yn1 + c2 * yn2) >> 11));
        w[82] = (uint16_t)yn1; w[81] = (uint16_t)s;
    } else if (fmt == 0x0A) {
        uint32_t b = (cur * 2) & ARAM_MASK;
        s = (int16_t)(ARAM[b] << 8 | ARAM[(b + 1) & ARAM_MASK]);
    } else if (fmt == 0x19) {
        s = (int8_t)ARAM[cur & ARAM_MASK] << 8;
    } else {
        static int warned; if (!warned++) logf_("ax: unknown sample format %x\n", fmt);
        w[7] = 0; return 0;
    }
    if (cur == end) {
        if (w[55]) {
            cur = (uint32_t)w[57] << 16 | w[58];
            if (fmt == 0 && !w[8]) { w[80] = w[90]; w[81] = w[91]; w[82] = w[92]; }
        } else { w[7] = 0; }
    } else cur++;
    w[61] = (uint16_t)(cur >> 16); w[62] = (uint16_t)cur;
    return (int16_t)s;
}

static void mix_add(int32_t *out, const int16_t *in, int n, uint16_t *vol, uint16_t *dvol, int ramp, uint16_t *dpop) {
    uint16_t v = *vol; int16_t d = ramp ? (int16_t)*dvol : 0;
    for (int i = 0; i < n; i++) {
        int32_t smp = clamp16((int32_t)(((int64_t)in[i] * v) >> 15));
        out[i] += smp;
        v = (uint16_t)(v + d);
        *dpop = (uint16_t)smp;
    }
    *vol = v;
}

static void process_voice(PB *pb, int ms) {
    uint16_t *w = pb->w;
    int16_t smp[32];
    uint32_t ratio = (uint32_t)w[83] << 16 | w[84], frac = w[85];
    if (w[4] == 2) ratio = 0x10000;
    for (int i = 0; i < 32; i++) {
        /* linear interpolation between the two newest input samples (shortcut: polyphase is done as linear) */
        int32_t a = (int16_t)w[88], b = (int16_t)w[89];
        smp[i] = (int16_t)(a + (((b - a) * (int32_t)frac) >> 16));
        frac += ratio;
        while (frac >= 0x10000) {
            frac -= 0x10000;
            w[86] = w[87]; w[87] = w[88]; w[88] = w[89];
            w[89] = (uint16_t)next_sample(pb);
        }
    }
    w[85] = (uint16_t)frac;
    for (int i = 0; i < 32; i++) {
        smp[i] = clamp16((int32_t)(((int64_t)smp[i] * w[50]) >> 15));
        w[50] = (uint16_t)(w[50] + (int16_t)w[51]);
    }
    int mc = w[6], ramp = (mc & 8) != 0, o = ms * 32;
    mix_add(mainL + o, smp, 32, &w[9], &w[10], ramp, &w[41]);
    mix_add(mainR + o, smp, 32, &w[11], &w[12], ramp, &w[44]);
    if (mc & 4) mix_add(mainS + o, smp, 32, &w[23], &w[24], ramp, &w[47]);
    if (mc & 1) {
        mix_add(auxAL + o, smp, 32, &w[13], &w[14], ramp, &w[42]);
        mix_add(auxAR + o, smp, 32, &w[15], &w[16], ramp, &w[45]);
        if (mc & 4) mix_add(auxAS + o, smp, 32, &w[25], &w[26], ramp, &w[48]);
    }
    if (mc & 2) {
        mix_add(auxBL + o, smp, 32, &w[17], &w[18], ramp, &w[43]);
        mix_add(auxBR + o, smp, 32, &w[19], &w[20], ramp, &w[46]);
        if (mc & 4) mix_add(auxBS + o, smp, 32, &w[21], &w[22], ramp, &w[49]);
    }
}

static void process(uint32_t pb_addr) {
    for (int guard = 0; pb_addr && guard < 256; guard++) {
        /* a stopped voice with no queued updates changes nothing: skip it */
        if (!g16(pb_addr + 14) && !(g16(pb_addr + 68) | g16(pb_addr + 70) | g16(pb_addr + 72) | g16(pb_addr + 74) | g16(pb_addr + 76))) {
            pb_addr = g32(pb_addr);
            continue;
        }
        PB pb;
        for (int i = 0; i < 96; i++) pb.w[i] = (uint16_t)g16(pb_addr + 2 * i);
        uint32_t upd = (uint32_t)pb.w[39] << 16 | pb.w[40];
        for (int ms = 0; ms < 5; ms++) {
            /* parameter updates for this millisecond: pairs (word offset, value) */
            for (int u = 0; u < pb.w[34 + ms]; u++) {
                uint32_t off = g16(upd), val = g16(upd + 2);
                upd += 4;
                if (off < 96) pb.w[off] = (uint16_t)val;
            }
            if (pb.w[7]) process_voice(&pb, ms);
        }
        for (int i = 0; i < 96; i++) W16(pb_addr + 2 * i, pb.w[i]);
        pb_addr = (uint32_t)pb.w[0] << 16 | pb.w[1];
    }
}

void ax_command_list(uint32_t a) {
    uint32_t pb_addr = 0;
    for (int guard = 0; guard < 1024; guard++) {
        uint32_t cmd = g16(a); a += 2;
        switch (cmd) {
        case 0x0: setup(g32(a)); a += 4; break;
        case 0x2: pb_addr = g32(a); a += 4; break;
        case 0x3: process(pb_addr); break;
        case 0x4: case 0x5: mix_aux(cmd - 4, g32(a), g32(a + 4)); a += 8; break;
        case 0x6: upload_lrs(g32(a)); a += 4; break;
        case 0x7: set_lr(g32(a)); a += 4; break;
        case 0x9: mix_aux(1, 0, g32(a)); a += 4; break;
        case 0xA: a += 4; break;
        case 0xD: a = g32(a); break;
        case 0xE: output(g32(a), g32(a + 4)); a += 8; break;
        case 0xF: return;
        default: {
            static int warned; if (warned++ < 4) logf_("ax: unknown command %x\n", cmd);
            return;
        }
        }
    }
}
