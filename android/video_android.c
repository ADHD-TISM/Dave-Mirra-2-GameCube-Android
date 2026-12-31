/* Android video: OpenGL ES 3.0 through EGL on the app's surface (what video.c does with SDL on PC).
   The app hands over the surface (android_surface); while there is none (app in the
   background) presenting waits, which holds the game where it is, unless the app lets it run on
   to finish a memory card save (android_headless). The graphics thread (gx.c) makes the
   context current at its first draw and keeps it. */
#include <EGL/egl.h>
#include <android/native_window.h>
#include <pthread.h>
#include <time.h>
#include "rt.h"
#include "gl.h"

int video_on;
volatile int video_quit;
static EGLDisplay dpy = EGL_NO_DISPLAY;
static EGLContext ctx = EGL_NO_CONTEXT;
static EGLSurface surf = EGL_NO_SURFACE;
static EGLConfig cfg;
static pthread_t owner; static int have_owner;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static ANativeWindow *window, *pending;   /* pending: a new surface from the app, taken at the next present */
static volatile int surface_gone;
/* headless: the app lets the game run on with no surface (a memory card save being finished in the
   background), drawing into a 1x1 pbuffer and showing nothing */
static int headless, headless_frames;
static EGLSurface pbuf = EGL_NO_SURFACE;

/* Returns whether the game can run on (no pbuffer, or video not started yet: it stays held). */
int android_headless(int on) {
    pthread_mutex_lock(&lock);
    on = on && pbuf != EGL_NO_SURFACE;
    if (on && !headless) logf_("video: no screen mid-save: the game runs on to finish it\n");
    if (!on && headless) logf_("video: held again after %d frames with no screen\n", __atomic_exchange_n(&headless_frames, 0, __ATOMIC_RELAXED));
    headless = on;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
    return on;
}

static void sleep_ms(int ms) { struct timespec t = {0, ms * 1000000L}; nanosleep(&t, NULL); }

/* From the app's UI thread: a new surface, or NULL when it goes (returns once it is let go). */
void android_surface(ANativeWindow *w) {
    pthread_mutex_lock(&lock);
    if (w) { pending = w; surface_gone = 0; }
    else {
        surface_gone = 1;
        while (window) pthread_cond_wait(&cond, &lock);   /* the drawing thread lets it go */
    }
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
}

int video_init(void) {
    pthread_mutex_lock(&lock);
    while (!pending) pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(dpy, NULL, NULL)) { logf_("video: eglInitialize failed\n"); return 0; }
    EGLint ca[] = {EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */, EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
                   EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    EGLint n = 0, pb = 1;
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1) {   /* no pbuffer: the game is always held in the background */
        ca[3] = EGL_WINDOW_BIT; pb = 0;
        if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1) { logf_("video: no ES 3 config\n"); return 0; }
    }
    const EGLint xa[] = {0x3098 /* EGL_CONTEXT_CLIENT_VERSION */, 3, EGL_NONE};
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if (ctx == EGL_NO_CONTEXT) { logf_("video: no ES 3 context (%x)\n", eglGetError()); return 0; }
    if (pb) {
        const EGLint pa[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        EGLSurface p = eglCreatePbufferSurface(dpy, cfg, pa);
        pthread_mutex_lock(&lock); pbuf = p; pthread_mutex_unlock(&lock);   /* the UI thread reads it */
        if (p == EGL_NO_SURFACE) logf_("video: no pbuffer (%x): the game is held in the background\n", eglGetError());
    }
    video_on = 1;
    return 1;
}

/* Takes a new surface or lets the old one go; waits while the app is in the background. */
static void surface_check(void) {
    pthread_mutex_lock(&lock);
    if (surface_gone && window) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
        eglDestroySurface(dpy, surf); surf = EGL_NO_SURFACE;
        ANativeWindow_release(window); window = NULL;
        pthread_cond_broadcast(&cond);
    }
    while (surface_gone && !pending) {
        if (headless && pbuf != EGL_NO_SURFACE) {   /* run on, drawing into the pbuffer */
            if (surf != pbuf) {
                if (!eglMakeCurrent(dpy, pbuf, pbuf, ctx)) logf_("video: eglMakeCurrent on the pbuffer failed (%x)\n", eglGetError());
                surf = pbuf; owner = pthread_self(); have_owner = 1;
            }
            break;
        }
        pthread_cond_wait(&cond, &lock);
    }
    if (pending) {
        window = pending; pending = NULL;
        surf = eglCreateWindowSurface(dpy, cfg, window, NULL);
        if (surf == EGL_NO_SURFACE) logf_("video: eglCreateWindowSurface failed (%x)\n", eglGetError());
        eglMakeCurrent(dpy, surf, surf, ctx);
        eglSwapInterval(dpy, 1);
        owner = pthread_self(); have_owner = 1;
    }
    pthread_mutex_unlock(&lock);
}

void video_bind(void) {
    pthread_t me = pthread_self();
    if (window && have_owner && pthread_equal(me, owner)) return;
    surface_check();
    if (have_owner && pthread_equal(me, owner)) return;
    if (!eglMakeCurrent(dpy, surf, surf, ctx)) fatal("video: eglMakeCurrent failed (%x)", eglGetError());
    owner = me; have_owner = 1;
}

void video_present(GLuint tex, int w, int h) {
    static GLuint fbo;
    video_bind();
    if (!window) { __atomic_fetch_add(&headless_frames, 1, __ATOMIC_RELAXED); sleep_ms(16); return; }   /* running on with no screen: about 60 frames a second, nothing shown */
    if (!fbo) glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    EGLint ww = 0, wh = 0;
    eglQuerySurface(dpy, surf, EGL_WIDTH, &ww); eglQuerySurface(dpy, surf, EGL_HEIGHT, &wh);
    int dw = ww, dh = ww * 3 / 4;
    if (dh > wh) { dh = wh; dw = wh * 4 / 3; }
    /* The 4:3 box is a 480-line TV picture; a shorter XFB (this game: 448) sits centred in it with black above and below, as the VI shows it. */
    int lines = h * 640 / w; if (lines < 480) dh = dh * lines / 480;
    int x0 = (ww - dw) / 2, y0 = (wh - dh) / 2;
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, ww, wh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBlitFramebuffer(0, 0, w, h, x0, y0 + dh, x0 + dw, y0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    { extern uint64_t perf_swap_ns; void android_frame(void); void prof_tick(uint64_t frame); prof_tick(gxr_frames);
      uint64_t t = host_ticks_ns(); eglSwapBuffers(dpy, surf); perf_swap_ns += host_ticks_ns() - t; android_frame(); }
    if (surface_gone) surface_check();   /* app went to the background: wait here */
}
