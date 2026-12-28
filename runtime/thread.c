/* Guest threads and exceptions.

   Each guest OSContext runs on its own host thread; one runs at a time (a baton semaphore),
   so the global CPU state P needs no locks. A context is resumed at its last resume point:
   the scheduler's OSSaveContext call site (setjmp in the recompiled caller) or the point
   where an interrupt was taken (setjmp in ppc_irq_check). OSLoadContext loads the guest
   registers from the context in memory and longjmps to that point. FPRs are kept per host
   thread, because the OS switches them lazily through FP-unavailable exceptions we never raise.

   Context layout: gpr 0x00, cr 0x80, lr 0x84, ctr 0x88, xer 0x8c, srr0 0x198, srr1 0x19c,
   state 0x1a2, gqr 0x1a4. OS globals: current context 0x800000d4 (virtual), 0x800000c0 (physical).
   Exception handler table at 0x80003000, called as handler(r3 = number, r4 = context). */
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "hw.h"
void ppc_trace_dump(void);

typedef struct Fiber {
    pthread_t th;
    sem_t go;
    uint32_t ctx;           /* the context this host thread was created for */
    uint32_t load_ctx;      /* context given to the OSLoadContext that woke us */
    double ps0[32], ps1[32];
    jmp_buf top;            /* fiber_main's wait point, for reuse */
    volatile int recycle;   /* set while parked: unwind to top and wait for a new thread */
} Fiber;

#ifndef MAXF
#define MAXF 64
#endif
static Fiber fibers[MAXF];
static int nfibers;
static Fiber *cur;
int log_threads;

/* Saved contexts: which host thread holds each one and where it resumes.
   One host thread can hold several (a thread's own context and the idle context it spins in). */
typedef struct { uint32_t ctx; Fiber *f; jmp_buf *jb; } Saved;
#define MAXS 256
static Saved saved[MAXS];
static int nsaved;

static Saved *find(uint32_t ctx) {
    for (int i = 0; i < nsaved; i++)
        if (saved[i].ctx == ctx) return &saved[i];
    return NULL;
}
static Saved *add(uint32_t ctx) {
    Saved *e = find(ctx);
    if (e) return e;
    if (nsaved == MAXS) fatal("too many saved contexts");
    e = &saved[nsaved++];
    e->ctx = ctx; e->f = NULL; e->jb = NULL;
    return e;
}

static void regs_from_ctx(uint32_t c) {
    for (int i = 0; i < 32; i++) P.r[i] = R32(c + 4 * i);
    cr_put(R32(c + 0x80), 0xFFFFFFFF);
    P.lr = R32(c + 0x84);
    P.ctr = R32(c + 0x88);
    xer_put(R32(c + 0x8C));
    for (int i = 0; i < 8; i++) P.gqr[i] = R32(c + 0x1A4 + 4 * i);
    P.msr = R32(c + 0x19C);
}

static void regs_to_ctx(uint32_t c, uint32_t pc) {
    for (int i = 0; i < 32; i++) W32(c + 4 * i, P.r[i]);
    W32(c + 0x80, cr_get());
    W32(c + 0x84, P.lr);
    W32(c + 0x88, P.ctr);
    W32(c + 0x8C, xer_get());
    for (int i = 0; i < 8; i++) W32(c + 0x1A4 + 4 * i, P.gqr[i]);
    W32(c + 0x198, pc);
    W32(c + 0x19C, P.msr);
    W16(c + 0x1A2, R16(c + 0x1A2) | 2);   /* OS_CONTEXT_STATE_EXC */
}

/* Hand the CPU to f and sleep until someone hands it back. */
static void switch_to(Fiber *f) {
    Fiber *me = cur;
    memcpy(me->ps0, P.ps0, sizeof P.ps0); memcpy(me->ps1, P.ps1, sizeof P.ps1);
    cur = f;
    sem_post(&f->go);
    while (sem_wait(&me->go) != 0) {}
    if (me->recycle) { me->recycle = 0; longjmp(me->top, 1); }   /* touches no guest state: cur is running */
    memcpy(P.ps0, me->ps0, sizeof P.ps0); memcpy(P.ps1, me->ps1, sizeof P.ps1);
}

static void *fiber_main(void *arg) {
    Fiber *f = arg;
#ifdef __ANDROID__
    android_thread_started();
#endif
    setjmp(f->top);
    while (sem_wait(&f->go) != 0) {}
    memcpy(P.ps0, f->ps0, sizeof P.ps0); memcpy(P.ps1, f->ps1, sizeof P.ps1);
    regs_from_ctx(f->load_ctx);
    uint32_t pc = R32(f->load_ctx + 0x198), lr = P.lr;
    logf_("thread start ctx %08x pc %08x\n", f->ctx, pc);
    call_indirect(pc);
    call_indirect(lr);                    /* OSCreateThread sets LR = OSExitThread */
    fatal("guest thread ctx %08x ran off its end", f->ctx);
    return NULL;
}

/* A host thread can be reused when it is parked and every context it holds belongs to a
   guest thread that has ended (OSThread state at ctx + 0x2c8: 0 or 8 = moribund). */
static int owns_live(Fiber *f) {
    for (int i = 0; i < nsaved; i++)
        if (saved[i].f == f) { uint32_t st = R16(saved[i].ctx + 0x2C8); if (st != 0 && st != 8) return 1; }
    return 0;
}
static Fiber *reuse_fiber(void) {
    for (int i = 1; i < nfibers; i++) {
        Fiber *f = &fibers[i];
        if (f == cur || f->recycle || owns_live(f)) continue;
        for (int k = 0; k < nsaved; k++) if (saved[k].f == f) saved[k--] = saved[--nsaved];
        f->recycle = 1;
        sem_post(&f->go);   /* it unwinds to fiber_main's top and waits again */
        if (log_threads) logf_("reusing host thread %d\n", i);
        return f;
    }
    return NULL;
}

static Fiber *new_fiber(uint32_t ctx) {
    Fiber *f = nfibers == MAXF ? reuse_fiber() : NULL;
    if (f) {
        f->ctx = ctx;
        memcpy(f->ps0, P.ps0, sizeof P.ps0); memcpy(f->ps1, P.ps1, sizeof P.ps1);
        return f;
    }
    if (nfibers == MAXF) fatal("too many live guest threads");
    f = &fibers[nfibers++];
    memset(f, 0, sizeof *f);
    f->ctx = ctx;
    memcpy(f->ps0, P.ps0, sizeof P.ps0); memcpy(f->ps1, P.ps1, sizeof P.ps1);
    sem_init(&f->go, 0, 0);
    pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 8 << 20);
    if (pthread_create(&f->th, &a, fiber_main, f)) fatal("pthread_create failed");
    pthread_attr_destroy(&a);
    return f;
}

void thread_init(void) {
    nfibers = 1;
    cur = &fibers[0];
#ifdef __ANDROID__
    android_thread_started();
#endif
    sem_init(&cur->go, 0, 0);
}

/* Called at a resume point (with ctx = the context being saved) before the save runs. */
void resume_point(uint32_t ctx, jmp_buf *jb) {
    Saved *e = add(ctx);
    if (log_threads) logf_("save ctx %08x (fiber %d) lr %08x\n", ctx, (int)(cur - fibers), P.lr);
    e->f = cur;
    e->jb = jb;
}

static void load_context(uint32_t ctx) {
    Saved *e = find(ctx);
    if (!e) { e = add(ctx); e->f = new_fiber(ctx); }   /* a new thread: starts at its srr0 */
    Fiber *f = e->f;
    if (log_threads) logf_("load ctx %08x (fiber %d, cur %d) pc %08x\n", ctx, (int)(f - fibers), (int)(cur - fibers), R32(ctx + 0x198));
    f->load_ctx = ctx;
    if (f != cur) {
        switch_to(f);
        /* someone loaded a context we hold: resume it */
    }
    e = find(cur->load_ctx);
    if (!e || !e->jb) fatal("context %08x loaded but has no resume point", cur->load_ctx);
    jmp_buf *jb = e->jb;
    e->jb = NULL;           /* used up: the frame it points into may return after this */
    regs_from_ctx(cur->load_ctx);
    W16(cur->load_ctx + 0x1A2, R16(cur->load_ctx + 0x1A2) & ~2u);   /* as OSLoadContext: clear STATE_EXC */
    longjmp(*jb, 1);
}

/* HLE: OSLoadContext(r3 = context). */
void hle_OSLoadContext(void) { load_context(P.r[3]); }
/* HLE: the FP-unavailable handler tail: loads context r4 (and swaps FPU state, which we keep per thread). */
void hle_OSSwitchFPUContext(void) { load_context(P.r[4]); }
/* HLE hook run before OSInitContext(r3 = context, r4 = pc, r5 = sp): the context starts over. */
void hle_pre_OSInitContext(void) {
    Saved *e = find(P.r[3]);
    if (e) { *e = saved[--nsaved]; }   /* shortcut: a host thread parked on the old context stays parked forever */
}

/* ---- exceptions */

static int deliver(int exc, uint32_t pc) {
    uint32_t ctx = R32(0x800000D4);
    uint32_t handler = R32(0x80003000 + 4 * exc);
    if (!ctx || !handler) return 0;
    jmp_buf jb;
    regs_to_ctx(ctx, pc);
    resume_point(ctx, &jb);
    if (log_threads) logf_("exception %d at %08x ctx %08x cause %08x mask %08x\n", exc, pc, ctx, R32(0xCC003000), R32(0xCC003004));
    { static int n; if (log_threads > 1 && n++ < 3) ppc_trace_dump(); }
    if (setjmp(jb)) return 1;           /* resumed: registers came from the context */
    P.msr &= ~0x8000u;                  /* EE off inside the handler */
    P.r[3] = exc; P.r[4] = ctx;
    P.lr = 0;
    call_indirect(handler);
    fatal("exception %d handler returned instead of loading a context", exc);
    return 0;
}

void ppc_irq_check(uint32_t pc) {
    P.irq = 0;
    hw_tick();
    if (!(P.msr & 0x8000)) return;
    if (pi_pending()) { deliver(4, pc); return; }
    if (dec_pending()) { deliver(8, pc); return; }
#ifdef __ANDROID__
    /* Waiting loops (recomp_ppc.py IDLE_LOOPS): SelectThread with nothing runnable, the movie player
       waiting until its next frame is due (time base, its stop byte, its clock field: written by the host
       clock and interrupt-side code, which ran above). Sleep instead of spinning, then look again. */
    if (pc == 0x801021cc || pc == 0x800c8350) { android_idle(); P.irq = 1; }
#endif
}
