/* HLE replacements for SDK functions that only talk to the developer: OSReport. */
#include <stdio.h>
#include <string.h>
#include "rt.h"

static void guest_str(uint32_t a, char *out, int n) {
    int k = 0;
    while (k < n - 1) { char c = (char)R8(a + k); if (!c) break; out[k++] = c; }
    out[k] = 0;
}

/* Format a guest printf call: format at fmt, integer args from GPR gi.., then the caller's
   stack (r1 + 8); float args from FPR 1... */
int guest_format(char *out, int n, uint32_t fmt, int gi) {
    int fi = 1, o = 0;
    uint32_t stack = P.r[1] + 8;
    #define NEXT_INT() (gi <= 10 ? P.r[gi++] : (stack += 4, R32(stack - 4)))
    char f[64];
    for (uint32_t p = fmt;; p++) {
        char c = (char)R8(p);
        if (!c || o >= n - 1) break;
        if (c != '%') { out[o++] = c; continue; }
        int k = 0;
        f[k++] = '%';
        for (;;) {
            c = (char)R8(++p);
            if (!c || k >= 60) break;
            if (strchr("-+ #0123456789.", c)) { f[k++] = c; continue; }
            if (c == 'l' || c == 'h') continue;   /* 32-bit guest: drop length modifiers */
            break;
        }
        f[k++] = c; f[k] = 0;
        int room = n - o, w = 0;
        switch (c) {
        case 'd': case 'i': w = snprintf(out + o, room, f, (int)NEXT_INT()); break;
        case 'u': case 'x': case 'X': case 'o': case 'c': w = snprintf(out + o, room, f, (unsigned)NEXT_INT()); break;
        case 'p': f[k - 1] = 'x'; w = snprintf(out + o, room, f, (unsigned)NEXT_INT()); break;
        case 's': { char s[512]; guest_str(NEXT_INT(), s, sizeof s); w = snprintf(out + o, room, f, s); break; }
        case 'f': case 'g': case 'e': case 'F': case 'G': case 'E':
            w = snprintf(out + o, room, f, fi <= 8 ? P.ps0[fi++] : 0.0); break;
        case '%': out[o] = '%'; w = 1; break;
        default: w = 0; break;
        }
        if (w > 0) o += w < room ? w : room - 1;
        if (!c) break;
    }
    out[o < n ? o : n - 1] = 0;
    return o;
}

void hle_OSReport(void) {
    char buf[2048];
    guest_format(buf, sizeof buf, P.r[3], 4);
    logf_("%s", buf);
    size_t l = strlen(buf);
    if (l && buf[l - 1] != '\n') logf_("\n");
}

/* HLE: OSGetResetButtonState. The PC has no reset button: never pressed. (The game reboots
   itself when it sees the button go down and up; random-input crawls hit that somehow.) */
void hle_OSGetResetButtonState(void) { P.r[3] = 0; }

/* HLE: __AI_SRC_INIT (0x8010548c). It times the AI sample counter's edges in 32 and 48 kHz
   modes and retries until they fall in a narrow window; our counter needs no calibration, and
   on slow clocks (the Android emulator) the timing never passes. It stores nothing else. */
void hle_AI_SRC_INIT(void) {}
