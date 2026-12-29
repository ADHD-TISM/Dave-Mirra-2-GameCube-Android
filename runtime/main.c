/* Start-up: load the DOL and FST, fill the OS boot globals, run the game's entry point.
   usage: dm2gc --disc DIR [--log-mmio 1|2] [--seconds N]
   DIR is the folder tools/gcdisc.py wrote (sys/main.dol, sys/fst.bin, sys/boot.bin, files/). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "hw.h"
int video_init(void);
#include <pthread.h>
#ifdef _WIN32
#include <process.h>
#endif
#ifndef __ANDROID__
#include <SDL3/SDL.h>
#endif
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

const char *disc_dir;   /* --disc DIR: extracted sys/ files; else they come from the ISO */
FILE *logfp;

void logf_(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(logfp ? logfp : stderr, fmt, ap); va_end(ap);
}

void ppc_trace_dump(void);
void fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "FATAL: "); vfprintf(stderr, fmt, ap); fprintf(stderr, "\n");
    va_end(ap);
    fprintf(stderr, "lr=%08x r1=%08x r3=%08x r4=%08x\n", P.lr, P.r[1], P.r[3], P.r[4]);
    {   /* show it too: a player started from a shortcut sees no terminal */
        extern int video_on;
#ifndef __ANDROID__
        if (video_on) {
            char msg[1024]; va_list ap2; va_start(ap2, fmt);
            int n = vsnprintf(msg, sizeof msg, fmt, ap2); va_end(ap2);
            if (n >= 0) snprintf(msg + (n < 900 ? n : 900), sizeof msg - 900, "\n\nThe game has to stop. Please report this message.");
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Dave Mirra 2 (GameCube recomp)", msg, NULL);
        }
#else
        (void)video_on;
#endif
    }
    ppc_trace_dump();
    fflush(stderr);
    exit(1);
}

uint64_t host_ticks_ns(void) {
#ifdef _WIN32
    static LARGE_INTEGER f; LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
#elif defined(__aarch64__)
    /* the CPU's own counter: no system call, read very often */
    static uint64_t hz; uint64_t c;
    if (!hz) __asm__("mrs %0, cntfrq_el0" : "=r"(hz));
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(c));
    return c / hz * 1000000000ull + c % hz * 1000000000ull / hz;
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
#endif
}

#ifdef PPC_TRACE
uint32_t ppc_trace_ring[64]; unsigned ppc_trace_pos;
void ppc_trace_dump(void) {
    fprintf(stderr, "last functions entered (oldest first):\n");
    for (int k = 0; k < 64; k++) {
        uint32_t a = ppc_trace_ring[(ppc_trace_pos + k) & 63];
        if (a) fprintf(stderr, "  %08x\n", a);
    }
}
#else
void ppc_trace_dump(void) {}
#endif

static uint8_t *read_file(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) fatal("cannot open %s", path);
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n ? *n : 1);
    if (!b || fread(b, 1, *n, f) != *n) fatal("cannot read %s", path);
    fclose(f);
    return b;
}
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* boot.bin, main.dol or fst.bin: from --disc DIR/sys, else straight from the ISO. */
int disc_read(uint64_t off, void *dst, uint32_t n);
static uint8_t *sys_file(const char *name, size_t *n) {
    if (disc_dir) {
        char p[1024]; snprintf(p, sizeof p, "%s/sys/%s", disc_dir, name);
        return read_file(p, n);
    }
    uint8_t hdr[0x440];
    if (!disc_read(0, hdr, sizeof hdr)) fatal("cannot read the disc image header");
    uint64_t off; uint32_t size;
    if (!strcmp(name, "boot.bin")) { off = 0; size = sizeof hdr; }
    else if (!strcmp(name, "fst.bin")) { off = be32(hdr + 0x424); size = be32(hdr + 0x428); }
    else {   /* main.dol: its size is the furthest end of its 18 sections */
        uint8_t dh[0x100]; off = be32(hdr + 0x420);
        if (!disc_read(off, dh, sizeof dh)) fatal("cannot read the DOL header");
        size = 0x100;
        for (int i = 0; i < 18; i++) { uint32_t e = be32(dh + 4 * i) + be32(dh + 0x90 + 4 * i); if (be32(dh + 0x90 + 4 * i) && e > size) size = e; }
    }
    if (size > 0x02000000) fatal("disc image: %s is too big (%u bytes)", name, size);
    uint8_t *b = malloc(size);
    if (!b || !disc_read(off, b, size)) fatal("cannot read %s from the disc image", name);
    *n = size;
    return b;
}

static void copy_in(uint32_t addr, const uint8_t *src, size_t n) {
    if ((addr & 0x0FFFFFFF) + n > 0x01800000) fatal("load 0x%08x+%zx past MEM1", addr, n);
    memcpy(MEM1 + (addr & 0x01FFFFFF), src, n);
}

static uint32_t load_dol(void) {
    size_t n;
    uint8_t *d = sys_file("main.dol", &n);
    {   /* the recompiled code only fits this exact DOL */
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t k = 0; k < n; k++) h = (h ^ d[k]) * 0x100000001b3ull;
        if (n != game.dol_size || h != game.dol_fnv)
            fatal("This disc image is not the one the game was built for: Dave Mirra Freestyle BMX 2 (USA, GBXE51).");
    }
    for (int i = 0; i < 18; i++) {
        uint32_t off = be32(d + 4 * i), addr = be32(d + 0x48 + 4 * i), size = be32(d + 0x90 + 4 * i);
        if (!size) continue;
        if ((size_t)off + size > n) fatal("DOL section %d past end of file", i);
        copy_in(addr, d + off, size);
    }
    uint32_t entry = be32(d + 0xE0);
    free(d);
    return entry;
}

static void boot_globals(void) {
    size_t n;
    uint8_t *boot = sys_file("boot.bin", &n);
    copy_in(0x80000000, boot, 0x20);          /* disc ID, maker, version */
    free(boot);
    W32(0x80000020, 0x0D15EA5E);              /* boot magic */
    W32(0x80000024, 1);
    W32(0x80000028, 0x01800000);              /* physical memory size */
    W32(0x8000002C, 0x00000003);              /* console type: retail HW2 */
    W32(0x800000CC, 0);                       /* video mode NTSC */
    W32(0x800000F0, 0x01800000);              /* simulated memory size */
    W32(0x800000F8, 162000000);               /* bus clock */
    W32(0x800000FC, 486000000);               /* CPU clock */

    /* The apploader puts the FST at the top of memory; the arena ends below it. */
    uint8_t *fst = sys_file("fst.bin", &n);
    uint32_t at = (0x81800000u - (uint32_t)n) & ~31u;
    copy_in(at, fst, n);
    free(fst);
    W32(0x80000034, at);                      /* arena high */
    W32(0x80000038, at);                      /* FST address */
    W32(0x8000003C, (uint32_t)n);             /* FST max size */
}

/* --seconds N: stop after N seconds and print where the game is (for headless runs). */
static int run_seconds, no_window, reset_exits, gx_sync;
static char **saved_argv;

/* HLE: OSResetSystem(r3 = type, r4 = code, r5 = force menu). The console would reboot the
   game: start this program again with the same arguments. --reset-exits: exit code 4 instead. */
void hle_OSResetSystem(void) {
    logf_("OSResetSystem(%u, %u, %u): restarting\n", P.r[3], P.r[4], P.r[5]);
    if (reset_exits) { ppc_trace_dump(); logf_("0x800030e0: %08x %08x; PI cause %08x mask %08x\n", R32(0x800030E0), R32(0x800030E4), R32(0xCC003000), R32(0xCC003004)); }
    { void audio_close(void); audio_close(); }
    fflush(stderr);
    if (reset_exits) _exit(4);
#if defined(__ANDROID__)
    { void android_restart(void); android_restart(); }   /* asks the app to start again, then ends */
#elif defined(_WIN32)
    {   /* _spawnv joins the arguments with spaces: quote the ones that hold spaces */
        static char *q[64]; int n = 0;
        for (; saved_argv[n] && n < 63; n++) {
            const char *a = saved_argv[n];
            if (!strchr(a, ' ') && !strchr(a, '\t')) { q[n] = (char *)a; continue; }
            q[n] = malloc(strlen(a) + 3);
            if (!q[n]) fatal("out of memory");
            sprintf(q[n], "\"%s\"", a);
        }
        q[n] = NULL;
        if (_spawnv(_P_NOWAIT, saved_argv[0], (const char *const *)q) == -1) fatal("restart failed");
    }
#else
    execv(saved_argv[0], saved_argv);
    fatal("restart failed");
#endif
    _exit(0);
}
static uint32_t peek_addr[8]; static int npeek;   /* --peek ADDR: print the byte there at the watchdog */
static void *watchdog(void *arg) {
    (void)arg;
    uint64_t end = host_ticks_ns() + (uint64_t)run_seconds * 1000000000ull;
    uint64_t last_frames = 0, last_change = host_ticks_ns(), next_report = host_ticks_ns() + 60000000000ull;
    while (host_ticks_ns() < end) {
#ifdef _WIN32
        Sleep(50);
#else
        struct timespec t = {0, 50000000}; nanosleep(&t, NULL);
#endif
        uint64_t now = host_ticks_ns();
        if (gxr_frames != last_frames) { last_frames = gxr_frames; last_change = now; }
        extern int video_on;
        if (video_on && last_frames && now - last_change > 20000000000ull) {
            fprintf(stderr, "HANG: no frame presented for 20 s (frame %llu)\n", (unsigned long long)last_frames);
            ppc_trace_dump();
            fflush(stderr);
            _exit(3);
        }
        if (now >= next_report) { next_report += 60000000000ull; fprintf(stderr, "alive: frame %llu\n", (unsigned long long)gxr_frames); }
    }
    extern uint64_t audio_frames;
    fprintf(stderr, "watchdog: %d s passed; gx prims %llu verts %llu dl calls %llu draws %llu frames %llu; audio frames %llu\n", run_seconds,
            (unsigned long long)gx_prims, (unsigned long long)gx_verts, (unsigned long long)gx_dl_calls,
            (unsigned long long)gxr_draws, (unsigned long long)gxr_frames, (unsigned long long)audio_frames);
    for (int k = 0; k < npeek; k++) fprintf(stderr, "peek %08x = %02x\n", peek_addr[k], R8(peek_addr[k]));
    ppc_trace_dump();
    { void audio_close(void); audio_close(); }
    fflush(stderr);
    _exit(0);
    return NULL;
}

#ifdef __ANDROID__
#define main dm2gc_main   /* called from the app's JNI side */
#endif
int main(int argc, char **argv) {
    saved_argv = argv;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--disc") && i + 1 < argc) disc_dir = argv[++i];
        else if (!strcmp(argv[i], "--log-mmio") && i + 1 < argc) log_mmio = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--image") && i + 1 < argc) iso_path = argv[++i];
        else if (!strcmp(argv[i], "--no-window")) no_window = 1;
        else if (!strcmp(argv[i], "--perf")) { extern int gxr_perf; gxr_perf = 1; }
#ifdef __ANDROID__
        else if (!strcmp(argv[i], "--adpf") && i + 1 < argc) { extern double adpf_ms; adpf_ms = atof(argv[++i]); }
        else if (!strcmp(argv[i], "--prof") && i + 1 < argc) { extern int prof_frame; prof_frame = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--game-lib") && i + 1 < argc) { extern const char *game_lib_path; game_lib_path = argv[++i]; }
#endif
        else if (!strcmp(argv[i], "--reset-exits")) reset_exits = 1;
        else if (!strcmp(argv[i], "--debug-colors")) { extern int debug_colors, gxr_cpu_tl; debug_colors = gxr_cpu_tl = 1; }
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) { extern int gxr_scale; int s = atoi(argv[++i]); gxr_scale = s < 1 ? 1 : s > 4 ? 4 : s; }
        else if (!strcmp(argv[i], "--cpu-tl")) { extern int gxr_cpu_tl; gxr_cpu_tl = 1; }
        else if (!strcmp(argv[i], "--vtx-check")) { extern int gxr_vtx_check; gxr_vtx_check = 1; }
        else if (!strcmp(argv[i], "--tl-compare") && i + 1 < argc) { extern int tlc_every; tlc_every = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--gx-sync")) gx_sync = 1;
        else if (!strcmp(argv[i], "--dump-shaders") && i + 1 < argc) { extern const char *shader_dump_dir; shader_dump_dir = argv[++i]; }
        else if (!strcmp(argv[i], "--peek") && i + 1 < argc && npeek < 8) peek_addr[npeek++] = (uint32_t)strtoul(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "--pad-random") && i + 1 < argc) {
            extern uint32_t pad_random_seed; extern uint64_t random_from; char *e;
            pad_random_seed = (uint32_t)strtoul(argv[++i], &e, 10);
            if (*e == ':') random_from = strtoull(e + 1, NULL, 10);
        }
        else if (!strcmp(argv[i], "--log-exi")) { extern int log_exi; log_exi = 1; }
        else if (!strcmp(argv[i], "--card") && i + 1 < argc) { extern const char *card_path; card_path = argv[++i]; }
        else if (!strcmp(argv[i], "--volume") && i + 1 < argc) { extern int audio_volume; audio_volume = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) { extern const char *wav_path; wav_path = argv[++i]; }
        else if (!strcmp(argv[i], "--pad-script") && i + 1 < argc) pad_script(argv[++i]);
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot_dir = argv[++i];
        else if (!strcmp(argv[i], "--shot-every") && i + 1 < argc) { extern int shot_every; shot_every = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--shot-max") && i + 1 < argc) { extern int shot_max; shot_max = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--log-threads") && i + 1 < argc) log_threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) run_seconds = atoi(argv[++i]);
        else fatal("unknown argument %s", argv[i]);
    }
    setvbuf(stderr, NULL, _IONBF, 0);
    if (!iso_path) fatal("no disc image: start with --image PATH-TO-ISO");
    { const char *err = game_link(); if (err) fatal("cannot load the game code: %s", err); }
    mem_init();
    di_init();
    exi_init();
    dsp_init();
    thread_init();
    uint32_t entry = load_dol();
    boot_globals();
    P.msr = 0x00002032;  /* FP on, IR/DR on (as after the apploader) */
    logf_("entry 0x%08x\n", entry);
    if (!no_window && !video_init()) logf_("no window: running headless\n");
    { extern int video_on; gx_init(video_on && !gx_sync); }
    hw_init();
    if (run_seconds) { pthread_t t; pthread_create(&t, NULL, watchdog, NULL); }
    call_indirect(entry);
    logf_("entry function returned\n");
    return 0;
}
