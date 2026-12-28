/* Pads on the serial interface (0xCC006400). Port 1 is a standard controller fed by
   the keyboard, the first SDL gamepad, or --pad-script; ports 2-4 report no device.

   SI commands (through COMCSR and the 128-byte buffer at 0x6480): 0x00/0xFF id,
   0x41/0x42 origin/calibrate. Polling (SIPOLL) refreshes INBUFH/L once per field.
   INBUFH: byte0 0 0 0 START Y X B A, byte1 1 L R Z UP DOWN RIGHT LEFT, stick X, stick Y.
   INBUFL: C-stick X, C-stick Y, L analog, R analog.

   Keyboard: arrows = stick + d-pad, Enter = START, X = A, Z = B, C = X, V = Y,
   Q = L, W = R, E = Z, I/J/K/L = C-stick. */
#ifndef __ANDROID__
#include <SDL3/SDL.h>
#endif
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "hw.h"

volatile uint8_t key_down[512];
void pad_key(int scancode, int down) { if (scancode >= 0 && scancode < 512) key_down[scancode] = (uint8_t)down; }

enum { B_LEFT = 1, B_RIGHT = 2, B_DOWN = 4, B_UP = 8, B_Z = 0x10, B_R = 0x20, B_L = 0x40,
       B_A = 0x100, B_B = 0x200, B_X = 0x400, B_Y = 0x800, B_START = 0x1000 };

/* ---- scripted input: "FIELD:KEYS,FIELD:KEYS" with KEYS like A+START or empty (release all) */
typedef struct { uint64_t field; uint32_t buttons; int sx, sy; } ScriptStep;
static ScriptStep script[256]; static int nscript;
uint64_t vi_field_count(void);

void pad_script(const char *s) {
    while (*s && nscript < 256) {
        ScriptStep st = {strtoull(s, (char **)&s, 10), 0, 0, 0};
        if (*s == ':') s++;
        while (*s && *s != ',') {
            static const struct { const char *n; uint32_t b; int sx, sy; } names[] = {
                /* longer names first: "L" would otherwise match the start of "LEFT" */
                {"START", B_START, 0, 0}, {"UP", B_UP, 0, 1}, {"DOWN", B_DOWN, 0, -1}, {"LEFT", B_LEFT, -1, 0},
                {"RIGHT", B_RIGHT, 1, 0}, {"A", B_A, 0, 0}, {"B", B_B, 0, 0}, {"X", B_X, 0, 0}, {"Y", B_Y, 0, 0},
                {"Z", B_Z, 0, 0}, {"L", B_L, 0, 0}, {"R", B_R, 0, 0}};
            int found = 0;
            for (unsigned k = 0; k < sizeof names / sizeof names[0]; k++) {
                size_t l = strlen(names[k].n);
                if (!strncmp(s, names[k].n, l)) { st.buttons |= names[k].b; st.sx += names[k].sx; st.sy += names[k].sy; s += l; found = 1; break; }
            }
            if (!found) fatal("pad script: unknown key at '%s'", s);
            if (*s == '+') s++;
        }
        script[nscript++] = st;
        if (*s == ',') s++;
    }
}

uint32_t pad_random_seed; uint64_t random_from;   /* --pad-random SEED[:FIELD] */
#ifdef __ANDROID__
/* the app hands over pad 1 in GameCube terms (B_* buttons, sticks 0-255 centred on 128, triggers 0-255) */
static volatile uint32_t and_buttons, and_latch;   /* latch: pressed since the last poll (taps shorter than a frame) */
static volatile int and_sx = 128, and_sy = 128, and_cx = 128, and_cy = 128, and_l, and_r;
void android_pad_set(uint32_t buttons, int sx, int sy, int cx, int cy, int l, int r) {
    and_latch |= buttons; and_buttons = buttons; and_sx = sx; and_sy = sy; and_cx = cx; and_cy = cy; and_l = l; and_r = r;
}
#else
static SDL_Gamepad *gp;
static int gp_tried;
#endif

static void read_pad(uint32_t *hi, uint32_t *lo) {
    uint32_t b = 0; int sx = 128, sy = 128, cx = 128, cy = 128, la = 0, ra = 0;
    uint64_t f = vi_field_count();
    if (pad_random_seed && f > random_from) {
        /* crawler: every 30 fields press something for 8 fields (weighted toward A and
           directions), and sometimes hold the stick for a whole period */
        uint32_t per = (uint32_t)(f / 30), h = per * 2654435761u ^ pad_random_seed * 40503u;
        h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
        uint32_t r = h % 100, on = (f % 30) < 8;
        static const uint32_t dirs[4] = {B_UP, B_DOWN, B_LEFT, B_RIGHT};
        if (r < 30) b = on ? B_A : 0;
        else if (r < 60) b = on ? dirs[h >> 8 & 3] : 0;
        else if (r < 70) b = dirs[h >> 8 & 3];   /* held */
        else if (r < 78) b = on ? B_B : 0;
        else if (r < 81) b = on ? B_START : 0;
        else { static const uint32_t o[5] = {B_X, B_Y, B_Z, B_L, B_R}; b = on ? o[(h >> 8) % 5] : 0; }
        if (b & B_UP) sy += 100;
        if (b & B_DOWN) sy -= 100;
        if (b & B_LEFT) sx -= 100;
        if (b & B_RIGHT) sx += 100;
    } else if (nscript) {
        const ScriptStep *cur = NULL;
        for (int i = 0; i < nscript; i++) if (script[i].field <= f) cur = &script[i];
        if (cur) { b = cur->buttons; sx += cur->sx * 100; sy += cur->sy * 100; }
    } else {
#ifdef __ANDROID__
        b = and_buttons | and_latch; and_latch = 0; sx = and_sx; sy = and_sy; cx = and_cx; cy = and_cy; la = and_l; ra = and_r;
#else
        #define K(sc) key_down[SDL_SCANCODE_##sc]
        if (K(LEFT)) { b |= B_LEFT; sx -= 100; }
        if (K(RIGHT)) { b |= B_RIGHT; sx += 100; }
        if (K(UP)) { b |= B_UP; sy += 100; }
        if (K(DOWN)) { b |= B_DOWN; sy -= 100; }
        if (K(RETURN)) b |= B_START;
        if (K(X)) b |= B_A;
        if (K(Z)) b |= B_B;
        if (K(C)) b |= B_X;
        if (K(V)) b |= B_Y;
        if (K(Q)) { b |= B_L; la = 255; }
        if (K(W)) { b |= B_R; ra = 255; }
        if (K(E)) b |= B_Z;
        if (K(J)) cx -= 100;
        if (K(L)) cx += 100;
        if (K(I)) cy += 100;
        if (K(K)) cy -= 100;
        if (!gp && !gp_tried++) {
            int n = 0; SDL_JoystickID *ids = SDL_GetGamepads(&n);
            if (n > 0) gp = SDL_OpenGamepad(ids[0]);
            SDL_free(ids);
        }
        if (gp) {
            #define G(btn, bit) if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_##btn)) b |= bit
            G(SOUTH, B_A); G(EAST, B_B); G(WEST, B_X); G(NORTH, B_Y); G(START, B_START);
            G(DPAD_LEFT, B_LEFT); G(DPAD_RIGHT, B_RIGHT); G(DPAD_UP, B_UP); G(DPAD_DOWN, B_DOWN); G(RIGHT_SHOULDER, B_Z);
            int ax = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX), ay = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
            int bx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX), by = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY);
            int tl = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER), tr = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
            if (abs(ax) > 4000) sx = 128 + ax * 100 / 32767;
            if (abs(ay) > 4000) sy = 128 - ay * 100 / 32767;
            if (abs(bx) > 4000) cx = 128 + bx * 100 / 32767;
            if (abs(by) > 4000) cy = 128 - by * 100 / 32767;
            la = tl * 255 / 32767; ra = tr * 255 / 32767;
            if (la > 200) b |= B_L;
            if (ra > 200) b |= B_R;
        }
#endif
    }
    uint32_t btn = (((b >> 8) & 0x1F) << 8) | 0x80 | (b & 0x7F);
    *hi = btn << 16 | (uint32_t)(sx & 255) << 8 | (uint32_t)(sy & 255);
    *lo = (uint32_t)(cx & 255) << 24 | (uint32_t)(cy & 255) << 16 | (uint32_t)(la & 255) << 8 | (uint32_t)(ra & 255);
}

enum { SIPOLL = 0x6430, COMCSR = 0x6434, SISR = 0x6438, SIBUF = 0x6480 };

static void si_transfer(void) {
    uint32_t cs = hw_get(COMCSR, 4);
    int ch = (cs >> 1) & 3, inlen = (cs >> 8) & 0x7F;
    if (!inlen) inlen = 128;
    uint8_t cmd = hwreg[SIBUF];
    uint8_t resp[128] = {0};
    int ok = 0;
    if (ch == 0) {
        ok = 1;
        if (cmd == 0x00 || cmd == 0xFF) { resp[0] = 0x09; resp[1] = 0x00; resp[2] = 0x00; }
        else if (cmd == 0x41 || cmd == 0x42) { resp[1] = 0x80; resp[2] = resp[3] = resp[4] = resp[5] = 0x80; }
        else if (cmd == 0x40) { uint32_t h, l; read_pad(&h, &l); for (int k = 0; k < 4; k++) { resp[k] = (uint8_t)(h >> (24 - 8 * k)); resp[4 + k] = (uint8_t)(l >> (24 - 8 * k)); } }
        else ok = 0;
    }
    if (ok) memcpy(hwreg + SIBUF, resp, (size_t)inlen);
    cs &= ~1u;
    cs |= 0x80000000u;                         /* TCINT */
    if (!ok) {
        cs |= 0x20000000u;                     /* COMERR */
        hw_set(SISR, 4, hw_get(SISR, 4) | (8u << (24 - 8 * ch)));   /* NOREP */
    }
    hw_set(COMCSR, 4, cs);
    P.irq = 1;
}

/* Called once per VI field: refresh polled channels. */
void si_poll(void) {
    uint32_t poll = hw_get(SIPOLL, 4);
    if (!(poll & 0x80)) return;               /* only port 1 has a pad */
    uint32_t h, l; read_pad(&h, &l);
    hw_set(0x6404, 4, h); hw_set(0x6408, 4, l);
    hw_set(SISR, 4, hw_get(SISR, 4) | (0x20u << 24));   /* RDST ch0 */
    uint32_t cs = hw_get(COMCSR, 4);
    if (cs & 0x08000000u) { hw_set(COMCSR, 4, cs | 0x10000000u); P.irq = 1; }   /* RDSTINT */
}

int si_irq(void) {
    uint32_t cs = hw_get(COMCSR, 4);
    return ((cs & 0x80000000u) && (cs & 0x40000000u)) || ((cs & 0x10000000u) && (cs & 0x08000000u));
}

uint32_t si_read(uint32_t off, int size) {
    uint32_t v = hw_get(off, size);
    if ((off == 0x6404 || off == 0x6410 || off == 0x641C || off == 0x6428) && size == 4) {
        int ch = (off - 0x6404) / 12;
        uint32_t sr = hw_get(SISR, 4) & ~(0x20u << (24 - 8 * ch));
        hw_set(SISR, 4, sr);
        uint32_t cs = hw_get(COMCSR, 4);
        if (!(sr & 0x20202020u)) hw_set(COMCSR, 4, cs & ~0x10000000u);
        if (ch) v = 0x80000000u;   /* no device: error status */
    }
    return v;
}

void si_write(uint32_t off, int size, uint32_t v) {
    if (off == COMCSR && size == 4) {
        uint32_t old = hw_get(COMCSR, 4);
        uint32_t ints = 0x90000000u;   /* TCINT, RDSTINT: write 1 to clear; COMERR is read-only */
        uint32_t nv = (v & ~ints & ~0x20000000u) | (old & ints & ~v) | (old & 0x20000000u);
        if (v & 1) nv &= ~0x20000000u; /* a new transfer starts with no error */
        hw_set(COMCSR, 4, nv);
        if (v & 1) si_transfer();
        P.irq = 1;
        return;
    }
    if (off == SISR && size == 4) {   /* error bits clear by writing 1 */
        hw_set(SISR, 4, hw_get(SISR, 4) & ~(v & 0x0F0F0F0Fu));
        return;
    }
    hw_set(off, size, v);
}
