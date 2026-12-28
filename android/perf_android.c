/* Phone speed: sleeping in the guest's idle loop, and Android's performance hints (ADPF,
   Android 13+), which keep the CPU clocks up for the threads that run the game.
   Work per frame = the busier of the game thread (minus idle sleep) and the graphics thread (minus
   waiting and the swap). The hint session holds
   every guest host thread; it is made again when a new one starts (movies start threads).
   --adpf MS: target work per frame (default 8, half a frame; 0 = off). */
#define _GNU_SOURCE   /* Dl_info, sched_getcpu */
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include "rt.h"

double adpf_ms = 8;
uint64_t perf_idle_ns, perf_swap_ns;   /* running totals */

#define MAXT 64
static int32_t tids[MAXT]; static int ntids; static volatile int changed;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static void *(*get_manager)(void);
static void *(*create)(void *, const int32_t *, size_t, int64_t);
static int (*report)(void *, int64_t);
static void (*close_)(void *);
static void *session; static int state;   /* 0 not tried, 1 on, -1 off */

void android_thread_started(void) {
    pthread_mutex_lock(&lock);
    if (ntids < MAXT) { tids[ntids++] = gettid(); changed = 1; }
    pthread_mutex_unlock(&lock);
}

/* The guest has nothing to run: give the core back for a moment (interrupts are due in ms). */
void android_idle(void) {
    uint64_t t = host_ticks_ns();
    struct timespec ts = {0, 300000}; nanosleep(&ts, NULL);
    perf_idle_ns += host_ticks_ns() - t;
}

/* Once per present, on the graphics thread. */
void android_frame(void) {
    static uint64_t last, li, ls, lw, sum_c, sum_g; static int n;
    uint64_t now = host_ticks_ns(), idle = perf_idle_ns, swap = perf_swap_ns, wait = gx_wait_ns;
    uint64_t all = last ? now - last : 0, ci = idle - li, gi = swap - ls + wait - lw;
    uint64_t cw = all > ci ? all - ci : 0, gw = all > gi ? all - gi : 0, work = cw > gw ? cw : gw;
    last = now; li = idle; ls = swap; lw = wait; sum_c += cw; sum_g += gw;
    extern int gxr_perf;
    if (++n == 300) { if (gxr_perf) logf_("frame ms: game %.2f graphics %.2f\n", sum_c / 300e6, sum_g / 300e6); n = 0; sum_c = sum_g = 0; }
    if (state < 0) return;
    if (!state) {
        void *l = dlopen("libandroid.so", RTLD_NOW);
        get_manager = l ? dlsym(l, "APerformanceHint_getManager") : NULL;
        create = l ? dlsym(l, "APerformanceHint_createSession") : NULL;
        report = l ? dlsym(l, "APerformanceHint_reportActualWorkDuration") : NULL;
        close_ = l ? dlsym(l, "APerformanceHint_closeSession") : NULL;
        if (adpf_ms <= 0 || !get_manager || !create || !report || !close_) { state = -1; logf_("adpf: off\n"); return; }
        state = 1;
    }
    if (changed) {
        pthread_mutex_lock(&lock);
        changed = 0;
        if (session) close_(session);
        void *m = get_manager();
        session = m ? create(m, tids, (size_t)ntids, (int64_t)(adpf_ms * 1e6)) : NULL;
        logf_("adpf: %s, %d threads\n", session ? "on" : "refused", ntids);
        pthread_mutex_unlock(&lock);
    }
    if (session && work) report(session, (int64_t)work);
}

/* --prof FRAME: from that presented frame on, sample the program counter every ms of CPU time for
   8 s, then write module offsets and core numbers to the log ("prof LIB OFFSET COUNT", "prof core N COUNT").
   Symbolise on the PC with tools/prof.py. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/time.h>
#include <ucontext.h>
int prof_frame;
static uintptr_t *pcs; static volatile unsigned npc; static volatile unsigned cores[16];
#define MAXPC 40000
static void on_prof(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si;
    unsigned i = __sync_fetch_and_add(&npc, 1);
#ifdef __aarch64__
    if (i < MAXPC) pcs[i] = ((ucontext_t *)uc)->uc_mcontext.pc;
#endif
    int c = sched_getcpu(); if (c >= 0 && c < 16) cores[c]++;
}
static int cmp(const void *a, const void *b) { uintptr_t x = *(const uintptr_t *)a, y = *(const uintptr_t *)b; return x < y ? -1 : x > y; }
void prof_tick(uint64_t frame) {
    static uint64_t end;
    if (!prof_frame || frame < (uint64_t)prof_frame) return;
    if (!end) {
        pcs = calloc(MAXPC, sizeof *pcs);
        struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = on_prof; sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGPROF, &sa, NULL);
        struct itimerval it = {{0, 1000}, {0, 1000}}; setitimer(ITIMER_PROF, &it, NULL);
        end = host_ticks_ns() + 8000000000ull;
    } else if (host_ticks_ns() > end) {
        struct itimerval it = {{0, 0}, {0, 0}}; setitimer(ITIMER_PROF, &it, NULL);
        prof_frame = 0;
        unsigned n = npc < MAXPC ? npc : MAXPC;
        qsort(pcs, n, sizeof *pcs, cmp);
        for (unsigned i = 0; i < n; ) {
            unsigned j = i; while (j < n && pcs[j] == pcs[i]) j++;
            Dl_info d; memset(&d, 0, sizeof d); dladdr((void *)pcs[i], &d);
            const char *l = d.dli_fname ? strrchr(d.dli_fname, '/') : NULL;
            logf_("prof %s %lx %u\n", l ? l + 1 : "?", (unsigned long)(pcs[i] - (uintptr_t)d.dli_fbase), j - i);
            i = j;
        }
        for (int c = 0; c < 16; c++) if (cores[c]) logf_("prof core %d %u\n", c, cores[c]);
    }
}
