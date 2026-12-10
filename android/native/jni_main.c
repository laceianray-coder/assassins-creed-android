/* JNI host for the lifted game: runs tm_run on a big-stack thread, mirrors
 * the runtime log into logcat and a ring the UI polls, reports fatal signals
 * with the guest state of the faulting thread, hands the activity's Surface to
 * the DXVK window-system glue and forwards gamepad/keyboard input. */
#define _GNU_SOURCE
#include "tmrt.h"
#ifdef AC_LAZY_JIT
#include "ac_jit.h"
#endif
#include <jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <pthread.h>
#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_status[512] = "";
#define TAIL_LINES 60
static char g_tail[TAIL_LINES][256];
static int g_tail_n;
static char g_paths[4][1024];
static FILE *g_logfile;

static void log_sink(int level, const char *line) {
    int prio = level == TM_LOG_ERR ? ANDROID_LOG_ERROR : level == TM_LOG_WARN ? ANDROID_LOG_WARN : ANDROID_LOG_INFO;
    __android_log_print(prio, "ACRecomp", "[%u] %s", tm_thread_id(), line);
    pthread_mutex_lock(&g_mu);
    snprintf(g_tail[g_tail_n % TAIL_LINES], 256, "%s", line);
    g_tail_n++;
    if (g_logfile) { fprintf(g_logfile, "[%u] %s\n", tm_thread_id(), line); fflush(g_logfile); }
    pthread_mutex_unlock(&g_mu);
}
static void status_sink(const char *line) {
    pthread_mutex_lock(&g_mu);
    snprintf(g_status, sizeof g_status, "%s", line);
    pthread_mutex_unlock(&g_mu);
}

static void on_signal(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    uintptr_t a = (uintptr_t)si->si_addr, b = (uintptr_t)g_mem_base;
    char msg[256];
    uint32_t fn = tm_cpu_bound() ? g_cur_func : 0;      /* host-only threads have no guest state */
    if (a >= b && a < b + 0x100000000ull)
        snprintf(msg, sizeof msg, "signal %d at guest address %08X in guest function %08X", sig, (unsigned)(a - b), fn);
    else
        snprintf(msg, sizeof msg, "signal %d at host address %p in guest function %08X", sig, si->si_addr, fn);
    status_sink(msg);
    TM_ERR("CRASH: %s", msg);
    tm_dump_state(msg);
    sleep(30);   /* keep the process (and status) visible for the UI poll */
    _exit(128 + sig);
}

static void fatal_hold(const char *why) {
    (void)why;
    /* keep the activity alive with the stop reason on screen */
    for (;;) pause();
}

extern const char *acGetVulkanDriverSummary(void);
extern const char *acGetDetectedGpu(void);
extern int acVulkanSupportsBC(void);
extern int acIsPanvkCustomDriver(void);
static unsigned long g_ram_mb;
static int g_dxvk_vram_mb;
static int g_dxvk_evict;
static int g_dxvk_aniso = 16;
static int g_surface_w;
static int g_surface_h;
static int g_render_w;
static int g_render_h;
void ac_d3d9_set_render_size(unsigned w, unsigned h); /* gfx/d3d9/d3d9_glue.cpp */
extern void ac_d3d9_set_cpu_textures(int on);         /* gfx/d3d9/d3d9_glue.cpp */

static int ac_cpu_textures_enabled(void) {
    const char *e = getenv("AC_FORCE_CPU_TEXTURES");
    return e && strcmp(e, "1") == 0;
}

static int ac_effective_bc(void) {
    return acVulkanSupportsBC() && !ac_cpu_textures_enabled();
}

static void apply_render_scale(void) {
    if (g_surface_w <= 0 || g_surface_h <= 0) return;
    const char *sc = getenv("AC_RENDER_SCALE");
    int rw = 0, rh = 0;
    if (!sc || !*sc || strcmp(sc, "auto") == 0) {
        if (!ac_effective_bc() && g_surface_h > 720) {
            rh = 720;
            rw = ((g_surface_w * 720 / g_surface_h) + 1) & ~1;
        }
    } else if (strcmp(sc, "720") == 0) {
        if (g_surface_h > 720) {
            rh = 720;
            rw = ((g_surface_w * 720 / g_surface_h) + 1) & ~1;
        }
    } else if (strcmp(sc, "75") == 0) {
        rw = (g_surface_w * 3 / 4) & ~1;
        rh = (g_surface_h * 3 / 4) & ~1;
    } else if (strcmp(sc, "50") == 0) {
        rw = (g_surface_w / 2) & ~1;
        rh = (g_surface_h / 2) & ~1;
    }
    if (rw >= 640 && rh >= 360 && rw < g_surface_w && rh < g_surface_h) {
        g_render_w = rw;
        g_render_h = rh;
        ac_d3d9_set_render_size((unsigned)rw, (unsigned)rh);
        __android_log_print(ANDROID_LOG_INFO, "ACRecomp",
            "render scale '%s': %dx%d -> %dx%d", sc ? sc : "auto", g_surface_w, g_surface_h, rw, rh);
    } else {
        g_render_w = 0;
        g_render_h = 0;
        ac_d3d9_set_render_size(0, 0);
    }
}
static void *boot(void *arg) {
    (void)arg;
    tm_path_set_roots(g_paths[1], g_paths[2], g_paths[3]);
    char lp[1100]; snprintf(lp, sizeof lp, "%s/acrecomp.log", g_paths[2]);
    g_logfile = fopen(lp, "w");
    TM_INFO("GPU: %s", acGetDetectedGpu());
    TM_INFO("%s", acGetVulkanDriverSummary());
    if (g_render_w > 0 && g_render_h > 0) TM_INFO("render resolution target: %dx%d (screen %dx%d)", g_render_w, g_render_h, g_surface_w, g_surface_h);
    TM_INFO("device RAM: %lu MB (DXVK maxAvailableMemory=%d MB, aniso=%dx, evictManaged=%s, textureCompressionBC=%d, cpuTextures=%d, lowRamMode=%s)",
            g_ram_mb, g_dxvk_vram_mb, g_dxvk_aniso, g_dxvk_evict ? "on" : "off", acVulkanSupportsBC(), ac_cpu_textures_enabled(),
            (g_ram_mb > 0 && g_ram_mb <= 6656) ? "on" : "off");
    {
        char dp[1100]; snprintf(dp, sizeof dp, "%s/last_diag.txt", g_paths[2]);
        FILE *df = fopen(dp, "w");
        if (df) {
            const char *atom = getenv("PANVK_ATOM_STRIDE");
            const char *heap = getenv("PANVK_HEAP_MB");
            fprintf(df, "GPU: %s\n%s\nDevice RAM: %lu MB (DXVK maxAvailableMemory=%d MB, aniso=%dx, evictManaged=%s, bc=%d, cpuTex=%d)\n",
                    acGetDetectedGpu(), acGetVulkanDriverSummary(), g_ram_mb, g_dxvk_vram_mb,
                    g_dxvk_aniso, g_dxvk_evict ? "on" : "off", acVulkanSupportsBC(), ac_cpu_textures_enabled());
            if (acIsPanvkCustomDriver()) {
                fprintf(df, "PanVK env: PANVK_ATOM_STRIDE=%s PANVK_HEAP_MB=%s\n",
                        atom ? atom : "(auto)", heap ? heap : "(auto)");
            }
            fclose(df);
        }
    }
    int r = tm_run(g_paths[0]);
    tm_status("Guest entry returned %d", r);
    return NULL;
}

static void rumble_init(JNIEnv *env, jclass c);
extern void acLoadCustomVulkanDriver(const char *tempDir);
JNIEXPORT void JNICALL Java_ch_plum_acrecomp_MainActivity_nativeStart(JNIEnv *env, jclass c, jstring exe, jstring game, jstring user, jstring temp) {
    (void)c;
    jstring s[4] = { exe, game, user, temp };
    for (int i = 0; i < 4; i++) { const char *u = (*env)->GetStringUTFChars(env, s[i], NULL); snprintf(g_paths[i], 1024, "%s", u); (*env)->ReleaseStringUTFChars(env, s[i], u); }
    /* Redirect stderr before loading the Vulkan driver so driver startup logs
     * (e.g. PanVK/Turnip diagnostics), DXVK, OpenAL Soft and C++ runtime errors are captured. */
    { char ep[1100]; snprintf(ep, sizeof ep, "%s/stderr.log", g_paths[2]);
      if (freopen(ep, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0); }
    acLoadCustomVulkanDriver(g_paths[3]);
    /* DXVK writes its log and pipeline state cache next to the user data
     * (the process working directory is not writable on Android). */
    setenv("DXVK_LOG_PATH", g_paths[2], 1);
    setenv("DXVK_STATE_CACHE_PATH", g_paths[2], 1);
    {
        const char *hud = getenv("AC_DXVK_HUD");
        if (hud && *hud && strcmp(hud, "off") != 0 && !getenv("DXVK_HUD")) {
            setenv("DXVK_HUD", hud, 1);
        }
    }
    /* Image quality + unified-memory RAM tuning for Android (critical on <=6 GB devices
     * AND on GPUs/drivers lacking hardware textureCompressionBC where CPU DXT->RGBA8
     * expansion multiplies texture VRAM usage by 4x-8x):
     * - evictManagedOnUnlock = True frees redundant staging copies of D3DPOOL_MANAGED textures
     * - numCompilerThreads = 2 caps shader compiler peak RAM during level loads. */
    {
        long pages = sysconf(_SC_PHYS_PAGES);
        long psize = sysconf(_SC_PAGESIZE);
        g_ram_mb = (pages > 0 && psize > 0) ? (unsigned long)(((uint64_t)pages * (uint64_t)psize) >> 20) : 0;
        g_dxvk_vram_mb = (g_ram_mb > 0 && g_ram_mb <= 6656) ? 512 : (g_ram_mb > 0 && g_ram_mb <= 8704) ? 1024 : 2048;
        /* CPU-DXT fallback for drivers/hardware whose BC sampling is broken (Mali-G68 custom
         * PanVK grey-screen): vk_driver.cpp sets AC_FORCE_CPU_TEXTURES=1 for the A54 combo;
         * an explicit launcher env, or its absence, keeps the strict default off. */
        if (!getenv("AC_FORCE_CPU_TEXTURES")) setenv("AC_FORCE_CPU_TEXTURES", "0", 0);
        ac_d3d9_set_cpu_textures(strcmp(getenv("AC_FORCE_CPU_TEXTURES"), "1") == 0);
        const char *vramEnv = getenv("AC_DXVK_MAX_VRAM_MB");
        if (vramEnv && *vramEnv && strcmp(vramEnv, "auto") != 0) {
            int req = atoi(vramEnv);
            if (req >= 256 && req <= 4096) g_dxvk_vram_mb = req;
        }
        const char *anisoEnv = getenv("AC_DXVK_ANISO");
        if (anisoEnv && *anisoEnv && strcmp(anisoEnv, "auto") != 0) {
            int a = atoi(anisoEnv);
            if (a >= 1 && a <= 16) g_dxvk_aniso = a;
        } else {
            g_dxvk_aniso = ac_effective_bc() ? 16 : 4;
        }
        apply_render_scale();
        const char *evictEnv = getenv("AC_DXVK_EVICT");
        if (evictEnv && strcmp(evictEnv, "on") == 0) g_dxvk_evict = 1;
        else if (evictEnv && strcmp(evictEnv, "off") == 0) g_dxvk_evict = 0;
        else g_dxvk_evict = ((g_ram_mb > 0 && g_ram_mb <= 6656) || !ac_effective_bc()) ? 1 : 0;
    }
    if (!getenv("DXVK_CONFIG_FILE")) {
        char cp[1100]; snprintf(cp, sizeof cp, "%s/dxvk-ac.conf", g_paths[2]);
        FILE *cf = fopen(cp, "w");
        if (cf) {
            fprintf(cf, "d3d9.samplerAnisotropy = %d\n", g_dxvk_aniso);
            fprintf(cf, "d3d9.maxAvailableMemory = %d\n", g_dxvk_vram_mb);
            fprintf(cf, "d3d9.floatEmulation = Strict\n");
            fprintf(cf, "d3d9.strictPow = True\n");
            fprintf(cf, "dxvk.numCompilerThreads = 2\n");
            if (g_dxvk_evict) {
                fprintf(cf, "d3d9.evictManagedOnUnlock = True\n");
            }
            fclose(cf);
            setenv("DXVK_CONFIG_FILE", cp, 1);
        }
    }
    tm_log_sink = log_sink;
    tm_status_sink = status_sink;
    rumble_init(env, c);
    tm_fatal_hook = fatal_hold;
    if (getenv("TM_TRACE")) tm_log_level = TM_LOG_TRACE;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGFPE, &sa, NULL);
    pthread_attr_t a; pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 256u << 20);
    pthread_t t; pthread_create(&t, &a, boot, NULL);
    pthread_attr_destroy(&a);
}

JNIEXPORT jstring JNICALL Java_ch_plum_acrecomp_MainActivity_nativeStatus(JNIEnv *env, jclass c) {
    (void)c;
    pthread_mutex_lock(&g_mu);
    jstring r = (*env)->NewStringUTF(env, g_status);
    pthread_mutex_unlock(&g_mu);
    return r;
}

JNIEXPORT jstring JNICALL Java_ch_plum_acrecomp_MainActivity_nativeLogTail(JNIEnv *env, jclass c) {
    (void)c;
    static char buf[TAIL_LINES * 258];
    pthread_mutex_lock(&g_mu);
    size_t k = 0;
    int start = g_tail_n > TAIL_LINES ? g_tail_n - TAIL_LINES : 0;
    for (int i = start; i < g_tail_n; i++) k += (size_t)snprintf(buf + k, sizeof buf - k, "%s\n", g_tail[i % TAIL_LINES]);
    buf[k] = 0;
    pthread_mutex_unlock(&g_mu);
    return (*env)->NewStringUTF(env, buf);
}

/* ---- presentation target + input ---- */
void ac_d3d9_set_window(void *window, int available); /* gfx/d3d9/d3d9_glue.cpp */
uint32_t tm_gfx_present_count(void);                /* gfx/d3d9/d3d9_glue.cpp */
void tm_user32_set_screen(int w, int h);
void tm_user32_set_fill(int on);

JNIEXPORT void JNICALL Java_ch_plum_acrecomp_MainActivity_nativeSetSurface(JNIEnv *env, jclass c, jobject surface) {
    (void)c;
    ANativeWindow *w = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    if (w) {
        int ww = ANativeWindow_getWidth(w), hh = ANativeWindow_getHeight(w);
        g_surface_w = ww;
        g_surface_h = hh;
        if (g_paths[0][0]) apply_render_scale();
        tm_user32_set_screen(ww, hh);
        tm_user32_set_fill(1);          /* the game window is the whole surface */
        __android_log_print(ANDROID_LOG_INFO, "ACRecomp", "surface %dx%d", ww, hh);
        /* Match SurfaceFlinger's frame rate hint to the configured FPS cap (or TM_REFRESH_HZ),
         * instead of clobbering 30/40/45 fps back to 60 Hz on adaptive 60/120 Hz panels. */
        int32_t (*set_rate)(ANativeWindow *, float, int8_t) = (int32_t (*)(ANativeWindow *, float, int8_t))dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
        const char *hz = getenv("TM_REFRESH_HZ");
        float rate = 0.0f;
        if (hz && *hz) {
            rate = (float)atof(hz);
        } else {
            const char *mf = getenv("TM_MAX_FPS");
            int target = (mf && *mf) ? atoi(mf) : 60;
            rate = (target > 0 && target <= 120) ? (float)target : 120.0f;
        }
        if (set_rate && rate > 0.0f) set_rate(w, rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */);
    }
    ac_d3d9_set_window(w, w != NULL);               /* the DXVK window glue takes its own reference */
    if (w) ANativeWindow_release(w);
}

JNIEXPORT jint JNICALL Java_ch_plum_acrecomp_MainActivity_nativePresentCount(JNIEnv *env, jclass c) {
    (void)env; (void)c;
    return (jint)tm_gfx_present_count();
}

JNIEXPORT void JNICALL Java_ch_plum_acrecomp_MainActivity_nativePad(JNIEnv *env, jclass c, jint index, jboolean connected, jint buttons, jint lt, jint rt, jint lx, jint ly, jint rx, jint ry) {
    (void)env; (void)c;
    tm_input_pad_slot(index, connected ? 1 : 0, (uint32_t)buttons, lt, rt, lx, ly, rx, ry);
}

/* Vibration: XInputSetState runs on a game thread; MainActivity.onRumble(slot, low, high)
   is called on it (attached to the VM once, detached when the thread ends). */
static JavaVM *g_vm;
static jclass g_activity_class;
static jmethodID g_on_rumble;
static pthread_key_t g_jni_key;
static void jni_detach(void *p) { (void)p; if (g_vm) (*g_vm)->DetachCurrentThread(g_vm); }
static void rumble_sink(int pad, int low, int high) {
    if (!g_vm || !g_on_rumble) return;
    JNIEnv *e = NULL;
    if ((*g_vm)->GetEnv(g_vm, (void **)&e, JNI_VERSION_1_6) != JNI_OK) {
        if ((*g_vm)->AttachCurrentThread(g_vm, &e, NULL) != JNI_OK) return;
        pthread_setspecific(g_jni_key, (void *)1);
    }
    (*e)->CallStaticVoidMethod(e, g_activity_class, g_on_rumble, pad, low, high);
    if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e);
}
static void rumble_init(JNIEnv *env, jclass c) {
    if (g_vm) return;
    (*env)->GetJavaVM(env, &g_vm);
    g_activity_class = (jclass)(*env)->NewGlobalRef(env, c);
    g_on_rumble = (*env)->GetStaticMethodID(env, c, "onRumble", "(III)V");
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); g_on_rumble = NULL; }
    pthread_key_create(&g_jni_key, jni_detach);
    tm_rumble_sink = rumble_sink;
}

void tm_gfx_set_max_fps(int fps);   /* gfx/d3d9/d3d9_glue.cpp */
JNIEXPORT void JNICALL Java_ch_plum_acrecomp_MainActivity_nativeSetMaxFps(JNIEnv *env, jclass c, jint fps) {
    (void)env; (void)c;
    tm_gfx_set_max_fps(fps);
}

JNIEXPORT void JNICALL Java_ch_plum_acrecomp_MainActivity_nativeMouse(JNIEnv *env, jclass c, jfloat nx, jfloat ny, jint buttons, jint wheel) {
    (void)env; (void)c;
    tm_input_mouse(nx, ny, buttons, wheel);
}

JNIEXPORT void JNICALL Java_ch_plum_acrecomp_MainActivity_nativeKey(JNIEnv *env, jclass c, jint vk, jboolean down) {
    (void)env; (void)c;
    tm_input_key(vk, down ? 1 : 0);
}

/* Development switches (TM_WATCHDOG, TM_TRACE, DXVK_HUD, ...) passed as intent
 * extras: must be set before nativeStart. */
/* Activity paused / resumed: hold the game at its next frame and silence the audio
 * device, so the surface can be destroyed and replaced under a running game. */
void tm_wsi_pause(int paused, int wait_ms);
void tm_audio_pause(int paused);
JNIEXPORT void JNICALL Java_ch_plum_acrecomp_MainActivity_nativePause(JNIEnv *env, jclass c, jboolean paused) {
    (void)env; (void)c;
    __android_log_print(ANDROID_LOG_INFO, "ACRecomp", "%s", paused ? "pause" : "resume");
    tm_wsi_pause(paused ? 1 : 0, 500);
    tm_audio_pause(paused ? 1 : 0);
}

JNIEXPORT void JNICALL Java_ch_plum_acrecomp_MainActivity_nativeSetEnv(JNIEnv *env, jclass c, jstring k, jstring v) {
    (void)c;
    const char *ks = (*env)->GetStringUTFChars(env, k, NULL), *vs = (*env)->GetStringUTFChars(env, v, NULL);
    setenv(ks, vs, 1);
    __android_log_print(ANDROID_LOG_INFO, "ACRecomp", "env %s=%s", ks, vs);
    (*env)->ReleaseStringUTFChars(env, k, ks); (*env)->ReleaseStringUTFChars(env, v, vs);
}

JNIEXPORT jboolean JNICALL Java_ch_plum_acrecomp_MainActivity_nativeIsLazyJit(JNIEnv *env, jclass c) {
    (void)env; (void)c;
#ifdef AC_LAZY_JIT
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

JNIEXPORT jlongArray JNICALL Java_ch_plum_acrecomp_MainActivity_nativeJitStats(JNIEnv *env, jclass c) {
    (void)c;
    jlong vals[2] = { 0, 0 };
#ifdef AC_LAZY_JIT
    uint64_t comp = 0, cached = 0;
    ac_jit_stats(&comp, &cached);
    vals[0] = (jlong)comp;
    vals[1] = (jlong)cached;
#endif
    jlongArray arr = (*env)->NewLongArray(env, 2);
    if (arr) (*env)->SetLongArrayRegion(env, arr, 0, 2, vals);
    return arr;
}

JNIEXPORT jint JNICALL Java_ch_plum_acrecomp_MainActivity_nativeClearJitCache(JNIEnv *env, jclass c, jstring dir) {
    (void)c;
#ifdef AC_LAZY_JIT
    const char *ds = (*env)->GetStringUTFChars(env, dir, NULL);
    int n = ac_jit_clear_cache(ds);
    (*env)->ReleaseStringUTFChars(env, dir, ds);
    return (jint)n;
#else
    (void)env; (void)dir;
    return 0;
#endif
}
