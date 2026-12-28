/* Window, GL context and present (SDL3, OpenGL 3.3 core).
   A UI thread owns the window and pumps events. The graphics thread (gx.c) makes the context
   current at its first draw and keeps it. */
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "rt.h"
#include "gl.h"

#define X(r, n, a) r (GLAPI_ *n) a;
GL_FUNCS
#undef X

static SDL_Window *win;
static SDL_GLContext ctx;
static pthread_t gl_owner;
static int have_owner;
static volatile int ui_ready, ui_failed;
int video_on;
volatile int video_quit;

/* Put the window on the widest display, else the primary. */
static SDL_DisplayID pick_display(void) {
    int n = 0; SDL_DisplayID *ids = SDL_GetDisplays(&n), best = 0; int bw = 0;
    for (int i = 0; i < n; i++) {
        SDL_Rect r; if (SDL_GetDisplayBounds(ids[i], &r) && r.w > bw) { bw = r.w; best = ids[i]; }
    }
    SDL_free(ids);
    return best ? best : SDL_GetPrimaryDisplay();
}

static void *ui_main(void *arg) {
    (void)arg;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) { logf_("video: SDL_Init failed: %s\n", SDL_GetError()); ui_failed = 1; return NULL; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_DisplayID d = pick_display();
    SDL_Rect r; SDL_GetDisplayBounds(d, &r);
    int w = 1280, h = 960;
    if (h > r.h - 80) { h = r.h - 80; w = h * 4 / 3; }
    SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetStringProperty(p, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Dave Mirra Freestyle BMX 2 (GameCube recomp)");
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_X_NUMBER, r.x + (r.w - w) / 2);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_Y_NUMBER, r.y + (r.h - h) / 2);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, w);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, h);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, true);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    win = SDL_CreateWindowWithProperties(p);
    SDL_DestroyProperties(p);
    if (!win) { logf_("video: no window: %s\n", SDL_GetError()); ui_failed = 1; return NULL; }
    ctx = SDL_GL_CreateContext(win);
    if (!ctx) { logf_("video: no GL 3.3 context: %s\n", SDL_GetError()); ui_failed = 1; return NULL; }
#define X(r, n, a) n = (r (GLAPI_ *) a)SDL_GL_GetProcAddress(#n); if (!n) { logf_("video: missing %s\n", #n); ui_failed = 1; return NULL; }
    GL_FUNCS
#undef X
    SDL_GL_MakeCurrent(win, NULL);
    ui_ready = 1;
    SDL_Event e;
    while (SDL_WaitEvent(&e)) {
        if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
            video_quit = 1;
            logf_("video: window closed\n");
            { void audio_close(void); audio_close(); }
            _Exit(0);
        }
        if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) pad_key(e.key.scancode, e.type == SDL_EVENT_KEY_DOWN);
    }
    return NULL;
}

int video_init(void) {
    pthread_t t;
    pthread_create(&t, NULL, ui_main, NULL);
    while (!ui_ready && !ui_failed) SDL_Delay(5);
    video_on = ui_ready;
    return video_on;
}

/* Make the context current on the graphics thread (its first draw). */
void video_bind(void) {
    pthread_t me = pthread_self();
    if (have_owner && pthread_equal(me, gl_owner)) return;
    if (!SDL_GL_MakeCurrent(win, ctx)) fatal("video: make current failed: %s", SDL_GetError());
    gl_owner = me; have_owner = 1;
}

/* Show a texture (top row first) 4:3 in the window, then swap. */
void video_present(GLuint tex, int w, int h) {
    static GLuint fbo;
    video_bind();
    if (!fbo) glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    int ww, wh; SDL_GetWindowSizeInPixels(win, &ww, &wh);
    int dw = ww, dh = ww * 3 / 4;
    if (dh > wh) { dh = wh; dw = wh * 4 / 3; }
    /* The 4:3 box is a 480-line TV picture; a shorter XFB (this game: 448) sits centred in it with black above and below, as the VI shows it. */
    int lines = h * 640 / w; if (lines < 480) dh = dh * lines / 480;
    int x0 = (ww - dw) / 2, y0 = (wh - dh) / 2;
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, ww, wh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    /* texture row 0 is the top: flip on the way out */
    glBlitFramebuffer(0, 0, w, h, x0, y0 + dh, x0 + dw, y0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    SDL_GL_SwapWindow(win);
}
