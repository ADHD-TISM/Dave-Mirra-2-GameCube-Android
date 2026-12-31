/* The app's native side: starts the runtime, hands over the surface, pause and pad 1. */
#include <jni.h>
#include <android/native_window_jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>

int dm2gc_main(int argc, char **argv);
void android_surface(ANativeWindow *w);
void android_audio_pause(int on);
void android_pad_set(uint32_t buttons, int sx, int sy, int cx, int cy, int l, int r);

static JavaVM *vm;
static jclass activity_class;   /* GameActivity, for restartLater() */

/* The game reset itself (OSResetSystem): have the app start again shortly, then end. */
void android_restart(void) {
    JNIEnv *e;
    if (vm && activity_class && (*vm)->AttachCurrentThread(vm, &e, NULL) == JNI_OK) {
        jmethodID m = (*e)->GetStaticMethodID(e, activity_class, "restartLater", "()V");
        if (m) (*e)->CallStaticVoidMethod(e, activity_class, m);
    }
    fflush(NULL);
    _exit(5);
}

static char *dup_str(JNIEnv *e, jstring s) {
    const char *c = (*e)->GetStringUTFChars(e, s, NULL);
    char *r = strdup(c);
    (*e)->ReleaseStringUTFChars(e, s, c);
    return r;
}

/* Runs the game on the calling thread; the process ends with it. */
JNIEXPORT jint JNICALL Java_dm2gc_app_Native_run(JNIEnv *e, jclass c, jstring log, jobjectArray args) {
    (void)c;
    (*e)->GetJavaVM(e, &vm);
    jclass a = (*e)->FindClass(e, "dm2gc/app/GameActivity");
    if (a) activity_class = (*e)->NewGlobalRef(e, a);
    char *l = dup_str(e, log);
    if (!freopen(l, "w", stderr)) return -1;
    setvbuf(stderr, NULL, _IOLBF, 0);
    jsize n = (*e)->GetArrayLength(e, args);
    char **v = calloc((size_t)n + 2, sizeof *v);
    v[0] = "dm2gc";
    for (jsize i = 0; i < n; i++) v[i + 1] = dup_str(e, (jstring)(*e)->GetObjectArrayElement(e, args, i));
    int r = dm2gc_main((int)n + 1, v);
    fflush(NULL);
    _exit(r);
}

/* A new surface, or null when it goes (returns once the game has let it go). */
JNIEXPORT void JNICALL Java_dm2gc_app_Native_surface(JNIEnv *e, jclass c, jobject surface) {
    (void)c;
    android_surface(surface ? ANativeWindow_fromSurface(e, surface) : NULL);
}

JNIEXPORT void JNICALL Java_dm2gc_app_Native_pause(JNIEnv *e, jclass c, jboolean on) {
    (void)e; (void)c;
    android_audio_pause(on);
}

/* Lets the game run on with no surface (on) or holds it at its next frame (off) while the app is in the background. */
JNIEXPORT jboolean JNICALL Java_dm2gc_app_Native_headless(JNIEnv *e, jclass c, jboolean on) {
    (void)e; (void)c;
    int android_headless(int on);
    return (jboolean)android_headless(on);
}

/* How many memory card writes the game has made: a save is many writes over several frames. */
JNIEXPORT jint JNICALL Java_dm2gc_app_Native_cardWrites(JNIEnv *e, jclass c) {
    (void)e; (void)c;
    extern int card_writes;
    return __atomic_load_n(&card_writes, __ATOMIC_RELAXED);
}

/* The in-game menu's volume, 0-10: the mixer reads it for each buffer. */
JNIEXPORT void JNICALL Java_dm2gc_app_Native_volume(JNIEnv *e, jclass c, jint v) {
    (void)e; (void)c;
    extern int audio_volume;
    __atomic_store_n(&audio_volume, v < 0 ? 0 : v > 10 ? 10 : v, __ATOMIC_RELAXED);   /* read by the game thread */
}

/* Pad 1 in GameCube terms: buttons (B_* bits), sticks 0-255 centred on 128, triggers 0-255. */
JNIEXPORT void JNICALL Java_dm2gc_app_Native_pad(JNIEnv *e, jclass c, jint buttons, jint sx, jint sy, jint cx, jint cy, jint l, jint r) {
    (void)e; (void)c;
    android_pad_set((uint32_t)buttons, sx, sy, cx, cy, l, r);
}

JNIEXPORT void JNICALL Java_dm2gc_app_Native_quit(JNIEnv *e, jclass c) { (void)e; (void)c; fflush(NULL); _exit(0); }
