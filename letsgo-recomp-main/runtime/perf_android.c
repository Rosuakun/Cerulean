// Frame-time plumbing for handhelds: see perf.h. Android only; the other platforms get the no-op versions at the end.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // (pthread_setname_np on desktop Linux)
#endif
#include "perf.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rt.h"
#include "settings.h"

uint64_t perf_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t perf_thread_cpu_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void perf_thread_name(const char *name) {
    char n[16];
    snprintf(n, sizeof n, "%s", name);
#if defined(__APPLE__)
    pthread_setname_np(n);
#elif !defined(_WIN32)
    pthread_setname_np(pthread_self(), n);
#endif
}

#ifdef __ANDROID__
#include <SDL3/SDL.h>
#include <android/choreographer.h>
#include <android/looper.h>
#include <android/performance_hint.h>
#include <android/thermal.h>
#include <dlfcn.h>
#include <jni.h>
#include <sys/system_properties.h>

// ---------------------------------------------------------------- the vsync clock
// A thread of our own with a looper runs the choreographer: each vsync's time (CLOCK_MONOTONIC) and the refresh period.
// The period from the refresh-rate callback when the system gives one, else from the vsyncs themselves (median-free
// smoothing: deltas within 25 % of the current estimate only, so a skipped callback does not count).
// The period is measured, not taken from the mode: the RP6's "60 Hz" panel really refreshes every 16.705 ms (59.86 Hz;
// display timing agrees), and pacing the game at the nominal 16.667 ms made it produce faster than the panel shows,
// filling the queue. The refresh-rate callback only resets the measurement when the mode changes.
static _Atomic uint64_t vs_last, vs_period, vs_count;
static double vs_meas;  // (choreographer thread) smoothed vsync period, ns
static _Atomic uint64_t vs_nominal;
static void vs_frame(int64_t t, void *data);
static void vs_rate(int64_t period, void *data) {
    (void)data;
    if (period > 2000000 && period < 50000000 && (uint64_t)period != atomic_load(&vs_nominal)) {
        atomic_store(&vs_nominal, (uint64_t)period);
        atomic_store(&vs_period, (uint64_t)period);
        vs_meas = 0;  // (a new mode: measure again)
        LOG("[perf] display refresh %.3f Hz (nominal)\n", 1e9 / (double)period);
    }
}
static void vs_frame(int64_t t, void *data) {
    AChoreographer *c = data;
    uint64_t prev = atomic_load(&vs_last), p = atomic_load(&vs_period);
    if (prev && (uint64_t)t > prev) {
        uint64_t d = (uint64_t)t - prev;
        double ref = vs_meas ? vs_meas : (double)p;
        if (!ref && d > 2000000 && d < 50000000) ref = (double)d;
        // one vsync apart (a late callback that skipped some is left out; whole multiples would also do, but this is enough)
        if (ref && d > ref * 0.8 && d < ref * 1.2) {
            static unsigned n;
            vs_meas = vs_meas ? vs_meas + ((double)d - vs_meas) / 256.0 : (double)d;
            if (++n % 1024 == 0) LOG("[perf] measured vsync %.4f ms (%.3f Hz)\n", vs_meas / 1e6, 1e9 / vs_meas);
            atomic_store(&vs_period, (uint64_t)(vs_meas + 0.5));
        }
    }
    atomic_store(&vs_last, (uint64_t)t);
    atomic_fetch_add(&vs_count, 1);
    AChoreographer_postFrameCallback64(c, vs_frame, c);
}
static void *vs_main(void *arg) {
    (void)arg;
    perf_thread_name("lgpe-vsyncclk");
    ALooper_prepare(0);
    AChoreographer *c = AChoreographer_getInstance();
    if (!c) { LOG("[perf] no choreographer: pacing without the panel's vsync clock\n"); return NULL; }
    AChoreographer_registerRefreshRateCallback(c, vs_rate, NULL);
    AChoreographer_postFrameCallback64(c, vs_frame, c);
    for (;;) ALooper_pollOnce(-1, NULL, NULL, NULL);
    return NULL;
}

// Display-locked pacing (default) or the earlier game-timer pacing with MAILBOX (debug.lgpe.pace=0), read twice a
// second so it can be switched for A/B runs while the game plays.
bool perf_pace_locked(void) {
    static _Atomic uint64_t at;
    static _Atomic bool locked = true;
    uint64_t now = perf_now_ns();
    if (now - atomic_load(&at) > 500000000ull) {
        atomic_store(&at, now);
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.pace", v);
        bool l = strcmp(v, "0") != 0;
        if (l != atomic_load(&locked)) LOG("[perf] pacing: %s\n", l ? "display-locked" : "game timer + mailbox");
        atomic_store(&locked, l);
    }
    return atomic_load(&locked);
}

bool perf_vsync_grid(uint64_t *last_ns, uint64_t *period_ns) {
    if (atomic_load(&vs_count) < 4) return false;
    *last_ns = atomic_load(&vs_last);
    *period_ns = atomic_load(&vs_period);
    return *period_ns != 0;
}

// ---------------------------------------------------------------- ADPF
// One session for the game's present thread and the render thread. Each frame reports the larger of the two threads'
// CPU time (the frame's critical path on the CPU) against the frame period. debug.lgpe.adpf=0 turns it off (A/B).
static pthread_mutex_t hint_lk = PTHREAD_MUTEX_INITIALIZER;
static APerformanceHintSession *hint_session;
static int32_t hint_tids[PERF_ROLES];
static uint64_t hint_target = 33333333, hint_work[PERF_ROLES];
static bool hint_off;
static int (*p_set_threads)(APerformanceHintSession *, const int32_t *, size_t);  // API 34

static void hint_rebuild(void) {  // (hint_lk)
    if (hint_off) return;
    int32_t tids[PERF_ROLES];
    size_t n = 0;
    for (int i = 0; i < PERF_ROLES; i++) if (hint_tids[i]) tids[n++] = hint_tids[i];
    if (!n) return;
    if (hint_session && p_set_threads && p_set_threads(hint_session, tids, n) == 0) return;
    if (hint_session) APerformanceHint_closeSession(hint_session), hint_session = NULL;
    APerformanceHintManager *m = APerformanceHint_getManager();
    if (m) hint_session = APerformanceHint_createSession(m, tids, n, (int64_t)hint_target);
    LOG("[perf] ADPF session %s (%zu threads, target %.2f ms)\n", hint_session ? "created" : "unavailable", n, hint_target / 1e6);
}

void perf_hint_join(int role) {
    static __thread int joined = -1;
    if (joined == role || role < 0 || role >= PERF_ROLES) return;
    joined = role;
    pthread_mutex_lock(&hint_lk);
    if (hint_tids[role] != gettid()) {
        hint_tids[role] = gettid();
        hint_rebuild();
    }
    pthread_mutex_unlock(&hint_lk);
}

void perf_frame_work(int role, uint64_t cpu_ns) {
    if (role < 0 || role >= PERF_ROLES) return;
    pthread_mutex_lock(&hint_lk);
    hint_work[role] = cpu_ns;
    if (role == PERF_RENDER && hint_session) {
        uint64_t w = hint_work[PERF_GAME] > hint_work[PERF_RENDER] ? hint_work[PERF_GAME] : hint_work[PERF_RENDER];
        if (w) APerformanceHint_reportActualWorkDuration(hint_session, (int64_t)w);
    }
    pthread_mutex_unlock(&hint_lk);
}

void perf_set_target(uint64_t period_ns) {
    pthread_mutex_lock(&hint_lk);
    if (period_ns && period_ns != hint_target) {
        hint_target = period_ns;
        if (hint_session) APerformanceHint_updateTargetWorkDuration(hint_session, (int64_t)period_ns);
    }
    pthread_mutex_unlock(&hint_lk);
}

// ---------------------------------------------------------------- sampling
// Four times a second: the GPU's clock, load and temperature (kgsl sysfs, when the app may read it), the prime core's
// clock; once a second: the thermal status and the 10-second headroom forecast (the API rate-limits it).
static _Atomic int s_gpu_mhz = -1, s_gpu_busy = -1, s_gpu_temp = -1, s_thermal = -1, s_cpu_mhz = -1;
static _Atomic uint32_t s_headroom_bits = 0x7fc00000;  // NaN

static long read_long(const char *path, long *b) {  // first number (and the second into b, if any); -1 unreadable
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    long a = -1, c = -1;
    int n = fscanf(f, "%ld %ld", &a, &c);
    fclose(f);
    if (b) *b = n == 2 ? c : -1;
    return n >= 1 ? a : -1;
}

static void *sample_main(void *arg) {
    (void)arg;
    perf_thread_name("lgpe-perfmon");
    AThermalManager *tm = AThermal_acquireManager();
    bool logged = false;
    for (unsigned tick = 0;; tick++) {
        long f = read_long("/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq", NULL);
        long total = -1, busy = read_long("/sys/class/kgsl/kgsl-3d0/gpubusy", &total);
        long temp = read_long("/sys/class/kgsl/kgsl-3d0/temp", NULL);
        long cpu = read_long("/sys/devices/system/cpu/cpu7/cpufreq/scaling_cur_freq", NULL);
        atomic_store(&s_gpu_mhz, f > 0 ? (int)(f / 1000000) : -1);
        atomic_store(&s_gpu_busy, busy >= 0 && total > 0 ? (int)(busy * 100 / total) : -1);
        atomic_store(&s_gpu_temp, temp > 0 ? (int)(temp > 1000 ? temp / 1000 : temp) : -1);
        atomic_store(&s_cpu_mhz, cpu > 0 ? (int)(cpu / 1000) : -1);
        if (!logged) {
            logged = true;
            LOG("[perf] sysfs: GPU clock %s, load %s, temperature %s, CPU clock %s\n", f > 0 ? "yes" : "no",
                total > 0 ? "yes" : "no", temp > 0 ? "yes" : "no", cpu > 0 ? "yes" : "no");
        }
        if (tm && tick % 4 == 0) {
            atomic_store(&s_thermal, (int)AThermal_getCurrentThermalStatus(tm));
            float h = AThermal_getThermalHeadroom(tm, 10);
            uint32_t bits;
            memcpy(&bits, &h, 4);
            atomic_store(&s_headroom_bits, bits);
        }
        usleep(250000);
    }
    return NULL;
}

void perf_sample(PerfSample *s) {
    s->gpu_mhz = atomic_load(&s_gpu_mhz);
    s->gpu_busy_pct = atomic_load(&s_gpu_busy);
    s->gpu_temp_c = atomic_load(&s_gpu_temp);
    s->thermal_status = atomic_load(&s_thermal);
    s->cpu_big_mhz = atomic_load(&s_cpu_mhz);
    uint32_t bits = atomic_load(&s_headroom_bits);
    memcpy(&s->headroom, &bits, 4);
}

// ---------------------------------------------------------------- the panel's refresh rate
// GameActivity.setPreferredRefreshRate(hz): the display mode of the window's size closest to hz, on the UI thread.
// hz < 0 (display_hz = auto): twice the game's rate, up to 120 - 60 Hz at 30 fps; 120 Hz at 60, where an image that
// misses its vsync goes on screen 8.3 ms later instead of 16.7 (runtime/hle/fps60.c pace_quanta keeps the world's step
// to what is shown). The system's own display setting still caps it: with the RP6's "60 Hz" setting (peak_refresh_rate
// 60) the panel stays at 60 and nothing changes. Asked again when the game's rate changes (fps60.c follow_setting).
void perf_set_refresh_hz(int hz) {
    if (hz < 0) hz = g_settings.fps >= 60 ? 120 : 60;
    if (hz <= 0) return;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!env || !activity) return;
    jclass cls = (*env)->GetObjectClass(env, activity);
    jmethodID m = (*env)->GetMethodID(env, cls, "setPreferredRefreshRate", "(F)V");
    if (m) (*env)->CallVoidMethod(env, activity, m, (jfloat)hz);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, activity);
    LOG("[perf] preferred refresh rate %d Hz\n", hz);
}

void perf_init(void) {
    static bool done;
    if (done) return;
    done = true;
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.lgpe.adpf", v);
    hint_off = !strcmp(v, "0");
    p_set_threads = (int (*)(APerformanceHintSession *, const int32_t *, size_t))dlsym(RTLD_DEFAULT, "APerformanceHint_setThreads");
    pthread_t t;
    pthread_create(&t, NULL, vs_main, NULL);
    pthread_create(&t, NULL, sample_main, NULL);
    LOG("[perf] vsync clock and sampler started; ADPF %s\n", hint_off ? "off (debug.lgpe.adpf=0)" : "on");
}

#else  // ---------------------------------------------------------------- other platforms
bool perf_pace_locked(void) { return false; }
bool perf_vsync_grid(uint64_t *last_ns, uint64_t *period_ns) { (void)last_ns, (void)period_ns; return false; }
void perf_hint_join(int role) { (void)role; }
void perf_frame_work(int role, uint64_t cpu_ns) { (void)role, (void)cpu_ns; }
void perf_set_target(uint64_t period_ns) { (void)period_ns; }
void perf_sample(PerfSample *s) { memset(s, 0, sizeof *s); s->gpu_mhz = s->gpu_busy_pct = s->gpu_temp_c = s->thermal_status = s->cpu_big_mhz = -1; s->headroom = NAN; }
void perf_set_refresh_hz(int hz) { (void)hz; }
void perf_init(void) {}
#endif
