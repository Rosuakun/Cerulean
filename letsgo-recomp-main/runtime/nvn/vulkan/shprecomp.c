// Shader precompile at setup (the interface and its limits: shprecomp.h). One pass: shscan.c finds the distinct
// stages in romfs.bin and exefs/main, then workers translate each with the keys of shscan_keys and compile the GLSL
// with vk_glsl_to_spirv, which writes cache/spirv/<hash of the text>.spv. That cache is keyed on the GLSL text alone,
// so a stage compiled here is found by the renderer whenever the draw's real key gives the same text - 216 of the 248
// programs of the warm list's recorded route on Pikachu 1.0.0 (host test runtime/nvn/tests/shprecomp_test.c,
// 2026-11-27); the rest are stages in no file, effects' vertex shaders left out, and one fragment shader whose vertex
// shader leaves a varying out.
//
// Cost on the PC (host test): 5,145 distinct stages found in ~4 s, 2,735 texts translated in ~4 s. SPIR-V: ~210 MB
// for those texts [estimate: glslc -O0 sizes of the same texts on the PC, the vertex ones before NoContraction].
// On a device the time is the compile, ~18 ms a text [estimate: task 5's cold route, 5.2 s of SPIR-V CPU for ~290
// texts], spread over the workers.
//
// The stamp (cache/shprecomp.txt): written when a pass finishes (not cancelled, not failed); it names the game files
// (sizes and times), the translator (maxwell_translation_sig), the SPIR-V optimisation mode, the heap and the keys'
// settings. A pass with another stamp runs again; what is in the cache already is read instead of compiled.
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "../../settings.h"
#include "../nvn.h"
#include "shaders.h"
#include "shprecomp.h"
#include "shscan.h"

#define SHP_VERSION 1u
#define SHP_STAMP "cache/shprecomp.txt"
#define SHP_SCAN_SHARE 0.2f  // (of the progress bar: the scan; the rest is the compiles)

extern _Thread_local bool maxwell_glc_bypass;  // maxwell/translate.c
extern uint64_t maxwell_translation_sig(void);

static _Atomic int g_state = SHP_IDLE, g_cancel;
static _Atomic bool g_running;
static _Atomic uint64_t g_scan_done, g_scan_total;
static _Atomic int g_done, g_total;
static _Atomic unsigned long g_texts, g_failed;
static char g_dir[1024];
static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static char g_result[192];  // (under g_lk)
// the pass's own (its threads only)
static ShStageSet g_set;
static int *g_work;  // indices into g_set of the stages built ahead
static _Atomic int g_next;
static bool g_jitter;

static bool jitter_keys(void) { return g_settings.antialias == AA_TAA || g_settings.antialias == AA_FSR3; }

static bool file_id(const char *path, uint64_t v[2]) {
    struct stat st;
    if (stat(path, &st)) return false;
    v[0] = (uint64_t)st.st_size, v[1] = (uint64_t)st.st_mtime;
    return true;
}
static uint64_t signature(const char *dir, bool *ok) {
    char p[1100];
    uint64_t rom[2] = {0}, main_[2] = {0};
    snprintf(p, sizeof p, "%s/romfs.bin", dir);
    *ok = file_id(p, rom);
    snprintf(p, sizeof p, "%s/exefs/main", dir);
    file_id(p, main_);  // (a missing main: the RomFS's stages still count)
    uint64_t v[] = {SHP_VERSION, maxwell_translation_sig(), (uint64_t)vk_spirv_opt_mode(), HEAP_BASE, HEAP_MAX,
                    (uint64_t)jitter_keys(), SHSCAN_EFFECT_VS_FILES, rom[0], rom[1], main_[0], main_[1]};
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < sizeof v; i++) h = (h ^ ((const uint8_t *)v)[i]) * 0x100000001B3ull;
    return h;
}

bool shprecomp_needed(const char *game_dir) {
    bool ok;
    uint64_t sig = signature(game_dir, &ok);
    if (!ok) return false;  // (no game files: nothing to precompile)
    FILE *f = fopen(SHP_STAMP, "r");
    if (!f) return true;
    unsigned long long had = 0;
    bool same = fscanf(f, "shprecomp %llx", &had) == 1 && had == sig;
    fclose(f);
    return !same;
}

static void scan_progress(void *ctx, uint64_t done, uint64_t total) {
    (void)ctx;
    atomic_store(&g_scan_done, done), atomic_store(&g_scan_total, total);
}

static void compile_text(const ShaderInfo *ti, int stage) {
    size_t nw = 0;
    uint32_t *spv = ti->msl ? vk_glsl_to_spirv(ti->msl, stage, stage == STAGE_VERTEX ? "vs" : "fs", &nw) : NULL;
    atomic_fetch_add(spv ? &g_texts : &g_failed, 1);
    free(spv);
}

static void *worker(void *arg) {
    (void)arg;
    maxwell_glc_bypass = true;  // (no glsl.pak records: see shprecomp.h)
    while (!atomic_load(&g_cancel)) {
        int w = atomic_fetch_add(&g_next, 1);
        if (w >= atomic_load(&g_total)) break;
        const ShStage *g = &g_set.v[g_work[w]];
        ShaderKey base = shscan_base_key(g->stage), k[SHSCAN_MAX_KEYS];
        ShaderInfo *bi = maxwell_translate(g->bytes, g->len, g->stage, &base);
        if (!bi->msl) {  // (one in Pikachu 1.0.0's files: the renderer fails it the same way)
            atomic_fetch_add(&g_failed, 1);
        } else {
            int nk = shscan_keys(g->stage, bi, g_jitter, k);  // (k[0] is the base key: bi is its translation)
            compile_text(bi, g->stage);
            for (int j = 1; j < nk && !atomic_load(&g_cancel); j++) {
                ShaderInfo *ti = maxwell_translate(g->bytes, g->len, g->stage, &k[j]);
                compile_text(ti, g->stage);
                maxwell_free(ti);
            }
        }
        maxwell_free(bi);
        int done = atomic_fetch_add(&g_done, 1) + 1, total = atomic_load(&g_total);
        if (done * 10 / total != (done - 1) * 10 / total)  // (a line at every tenth)
            LOG("[shprecomp] %d of %d shaders (%lu texts)\n", done, total, atomic_load(&g_texts));
    }
    maxwell_glc_bypass = false;
    return NULL;
}

static void finish(int state, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void finish(int state, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&g_lk);
    vsnprintf(g_result, sizeof g_result, fmt, ap);
    pthread_mutex_unlock(&g_lk);
    va_end(ap);
    LOG("[shprecomp] %s\n", g_result);
    atomic_store(&g_state, state);
}

static void *pass(void *arg) {
    (void)arg;
    uint64_t t0 = SDL_GetTicksNS();
    VkSpirvCounts c0, c1;
    vk_spirv_cache_counts(&c0);
    bool sig_ok;
    uint64_t sig = signature(g_dir, &sig_ok);
    char p[1100], why[256] = "";
    snprintf(p, sizeof p, "%s/romfs.bin", g_dir);
    memset(&g_set, 0, sizeof g_set);
    bool ok = shscan_romfs(&g_set, p, scan_progress, NULL, &g_cancel, why, sizeof why);
    snprintf(p, sizeof p, "%s/exefs/main", g_dir);
    if (ok && !shscan_nso(&g_set, p)) LOG("[shprecomp] %s: not read (its shaders are compiled when first drawn)\n", p);
    uint64_t t_scan = SDL_GetTicksNS();
    if (atomic_load(&g_cancel)) finish(SHP_CANCELLED, "cancelled while reading the game files");
    else if (!ok) finish(SHP_FAILED, "%s", why);
    else if (!g_set.n) finish(SHP_FAILED, "no shaders found in %s", g_dir);
    if (!ok || !g_set.n || atomic_load(&g_cancel)) {
        shscan_free(&g_set);
        atomic_store(&g_running, false);
        return NULL;
    }
    g_work = malloc(sizeof *g_work * (size_t)g_set.n);
    int n = 0;
    for (int i = 0; i < g_set.n; i++) if (shscan_ahead(&g_set.v[i])) g_work[n++] = i;
    g_jitter = jitter_keys();
    // the heap the renderer translates with (exec.c translate_program): in the GLSL of shaders that read memory. Set
    // the same way there, before every translation, so a game running beside this pass sees no change.
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    atomic_store(&g_next, 0), atomic_store(&g_done, 0), atomic_store(&g_total, n);
    atomic_store(&g_state, SHP_COMPILING);
    LOG("[shprecomp] %d distinct stages in the game files (%llu containers, %.2f GB read, %.1f s); %d built ahead%s\n",
        g_set.n, (unsigned long long)g_set.containers, g_set.bytes_read / 1e9, (t_scan - t0) / 1e9, n,
        g_jitter ? ", with the jittered vertex keys" : "");
    // all cores but one (the setup screen keeps drawing), at most 8
    int nt = SDL_GetNumLogicalCPUCores() - 1;
    if (nt < 1) nt = 1;
    if (nt > 8) nt = 8;
    pthread_t th[8];
    int started = 0;
    for (int i = 0; i < nt; i++) if (!pthread_create(&th[started], NULL, worker, NULL)) started++;
    if (!started) worker(NULL);  // (no thread could be made: this one does the work)
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
    vk_spirv_cache_counts(&c1);
    unsigned long unstored = c1.unstored - c0.unstored;
    unsigned long texts = atomic_load(&g_texts), failed = atomic_load(&g_failed);
    double secs = (SDL_GetTicksNS() - t0) / 1e9;
    if (atomic_load(&g_cancel)) {
        finish(SHP_CANCELLED, "cancelled: %d of %d shaders done (%lu texts) in %.1f s", atomic_load(&g_done), n, texts, secs);
    } else if (!texts) {
        finish(SHP_FAILED, "no shader compiled (%lu failed)", failed);
    } else if (unstored) {  // (no stamp: a later start tries again, and reads what did get stored)
        finish(SHP_FAILED, "%lu of %lu compiled shaders could not be stored in cache/spirv (is the storage full?)", unstored,
               c1.compiled - c0.compiled);
    } else {
        // (the counts include anything the renderer compiled meanwhile, if the game runs beside this)
        char msg[sizeof g_result];
        snprintf(msg, sizeof msg, "%d shaders, %lu texts (%lu compiled: %.1f MB stored; %lu already in the cache; %lu failed) "
                 "in %.1f s", n, texts, c1.compiled - c0.compiled, (c1.stored_bytes - c0.stored_bytes) / 1e6,
                 c1.read - c0.read, failed, secs);
        // the stamp before the state: whoever sees SHP_DONE finds shprecomp_needed false
        FILE *f = sig_ok ? fopen(SHP_STAMP ".tmp", "w") : NULL;
        bool w = f && fprintf(f, "shprecomp %016llx\n%s\n", (unsigned long long)sig, msg) > 0;
        if (f) w = fclose(f) == 0 && w;
        if (w) remove(SHP_STAMP);  // (Windows' rename does not replace)
        if (!w || rename(SHP_STAMP ".tmp", SHP_STAMP) != 0) remove(SHP_STAMP ".tmp"), LOG("[shprecomp] %s not written\n", SHP_STAMP);
        finish(SHP_DONE, "%s", msg);
    }
    free(g_work), g_work = NULL;
    shscan_free(&g_set);
    atomic_store(&g_running, false);
    return NULL;
}

bool shprecomp_start(const char *game_dir) {
    char p[1100];
    struct stat st;
    snprintf(p, sizeof p, "%s/romfs.bin", game_dir);
    if (strlen(game_dir) >= sizeof g_dir || stat(p, &st)) return false;
    bool idle = false;
    if (!atomic_compare_exchange_strong(&g_running, &idle, true)) return false;
    snprintf(g_dir, sizeof g_dir, "%s", game_dir);
    atomic_store(&g_cancel, 0), atomic_store(&g_texts, 0), atomic_store(&g_failed, 0);
    atomic_store(&g_scan_done, 0), atomic_store(&g_scan_total, 0), atomic_store(&g_done, 0), atomic_store(&g_total, 0);
    pthread_mutex_lock(&g_lk);
    g_result[0] = 0;
    pthread_mutex_unlock(&g_lk);
    atomic_store(&g_state, SHP_SCANNING);
    mkdir("cache", 0755);
    pthread_t t;
    if (pthread_create(&t, NULL, pass, NULL)) {
        finish(SHP_FAILED, "could not start a thread");
        atomic_store(&g_running, false);
        return false;
    }
    pthread_detach(t);
    return true;
}

int shprecomp_state(void) { return atomic_load(&g_state); }
bool shprecomp_running(void) { return atomic_load(&g_running); }
void shprecomp_cancel(void) { atomic_store(&g_cancel, 1); }

float shprecomp_progress(void) {
    int st = atomic_load(&g_state);
    if (st == SHP_SCANNING) {
        uint64_t d = atomic_load(&g_scan_done), t = atomic_load(&g_scan_total);
        return t ? SHP_SCAN_SHARE * (float)((double)d / (double)t) : 0.0f;
    }
    if (st == SHP_COMPILING) {
        int d = atomic_load(&g_done), t = atomic_load(&g_total);
        return SHP_SCAN_SHARE + (1.0f - SHP_SCAN_SHARE) * (t ? (float)d / (float)t : 1.0f);
    }
    return st == SHP_DONE ? 1.0f : 0.0f;
}

void shprecomp_debug_start(void) {
    char v[92] = "";
#ifdef __ANDROID__
    __system_property_get("debug.lgpe.shprecomp", v);
#endif
    if (getenv("LARECOMP_SHPRECOMP")) snprintf(v, sizeof v, "%s", getenv("LARECOMP_SHPRECOMP"));
    int mode = atoi(v);
    if (mode <= 0) return;
    static const char dir[] = "extracted";  // (runtime/gamesetup.c: the game files in the data root)
    bool need = shprecomp_needed(dir);
    LOG("[shprecomp] debug.lgpe.shprecomp %d: %s\n", mode,
        mode < 2 && !need ? "done for these files already" : shprecomp_start(dir) ? "started" : "could not start");
}

void shprecomp_status(char *out, size_t n) {
    int st = atomic_load(&g_state);
    if (st == SHP_SCANNING) snprintf(out, n, "Looking for shaders in the game files");
    else if (st == SHP_COMPILING) snprintf(out, n, "%d of %d shaders", atomic_load(&g_done), atomic_load(&g_total));
    else {
        pthread_mutex_lock(&g_lk);
        snprintf(out, n, "%s", g_result);
        pthread_mutex_unlock(&g_lk);
    }
}
