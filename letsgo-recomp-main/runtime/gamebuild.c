// Builds the game code library on the player's machine (runtime/gamebuild.h).
#include "gamebuild.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gamelib.h"
#include "paths.h"
#include "platform.h"
#include "rt.h"

// From the Makefile: the flags the game code is compiled and linked with (as `make` builds it in a source checkout).
// Android: from tools/dev.py (android/CMakeLists.txt), tools/build_android_gamelib.py's compiler_flags: part of the id.
#ifndef GAMELIB_CFLAGS
#define GAMELIB_CFLAGS "-O1 -fno-strict-aliasing -fvisibility=hidden"
#endif
#ifdef __ANDROID__
// The rest as build_android_gamelib.py builds it: the target API level (GAMELIB_ANDROID_API, android_kit.py), lld,
// the library's name, 16 KB pages.
#define GAMELIB_SHARED "-shared -Wl,-soname," GAMELIB_NAME " -Wl,-z,max-page-size=16384"
// build_android_gamelib.UNOPTIMIZED: "<module>:<NSO build id, hex>:<stem>,<stem> ..." - generated files compiled at -O0
// (miscompiles found on device), for that build of that module only.
#ifndef GAMELIB_UNOPTIMIZED
#define GAMELIB_UNOPTIMIZED ""
#endif
// The programs in the APK's native library folder (tools/clang_kit.py, android/CMakeLists.txt)
#define GAMEBUILD_CLANG "liblgpe-clang.so"
#define GAMEBUILD_LLD "liblgpe-ld-.so"
#define GAMEBUILD_PYTHON "liblgpe-python.so"
#define STR_(x) #x
#define STR(x) STR_(x)
#endif
#ifndef GAMELIB_SHARED
#define GAMELIB_SHARED "-shared"
#endif

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

// ------------------------------------------------------------------ child processes
// Every one running, so that quitting mid-build ends them too (atexit) instead of leaving compilers behind.
#define MAX_PROCS 80
static pthread_mutex_t g_plock = PTHREAD_MUTEX_INITIALIZER;
static PlatProc g_procs[MAX_PROCS];
static int g_nprocs;
static bool g_quitting;

static void end_all(void) {
    pthread_mutex_lock(&g_plock);
    g_quitting = true;
    for (int i = 0; i < g_nprocs; i++) plat_proc_kill(g_procs[i]);
    g_nprocs = 0;
    pthread_mutex_unlock(&g_plock);
}

static PlatProc spawn(char **argv, const char *log) {
    pthread_mutex_lock(&g_plock);
    PlatProc p = g_quitting ? 0 : plat_spawn((const char *const *)argv, log, false);
    if (p && g_nprocs < MAX_PROCS) g_procs[g_nprocs++] = p;
    pthread_mutex_unlock(&g_plock);
    return p;
}

// plat_proc_wait without blocking, then forgotten once it has ended
static int finished(PlatProc p) {
    pthread_mutex_lock(&g_plock);
    int r = plat_proc_wait(p, false);
    if (r >= 0)
        for (int i = 0; i < g_nprocs; i++)
            if (g_procs[i] == p) { g_procs[i] = g_procs[--g_nprocs]; break; }
    pthread_mutex_unlock(&g_plock);
    return r;
}

static void stop(PlatProc p) {  // ends one that is still running, then forgotten
    pthread_mutex_lock(&g_plock);
    bool ours = false;
    for (int i = 0; i < g_nprocs; i++)
        if (g_procs[i] == p) { g_procs[i] = g_procs[--g_nprocs]; ours = true; break; }
    pthread_mutex_unlock(&g_plock);
    if (ours) plat_proc_kill(p);
}

static void sleep_ms(int ms) { plat_sleep_until_ns(plat_now_ns() + (uint64_t)ms * 1000000ull); }

// ------------------------------------------------------------------ argument lists
typedef struct { char **v; int n, cap; } Args;
static void add(Args *a, const char *s) {
    if (a->n + 2 > a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        a->v = (char **)realloc(a->v, sizeof *a->v * a->cap);
    }
    a->v[a->n++] = strdup(s);
    a->v[a->n] = NULL;
}
static void add_split(Args *a, const char *flags) {  // (space-separated, no quoting)
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", flags);
    for (char *t = strtok(buf, " "); t; t = strtok(NULL, " ")) add(a, t);
}
static void args_free(Args *a) {
    for (int i = 0; i < a->n; i++) free(a->v[i]);
    free(a->v);
    memset(a, 0, sizeof *a);
}

// ------------------------------------------------------------------ the tools
typedef struct {
    char gen[1100], gen_script[1100];  // generator: lasgen, or (source checkout) the venv's python + tools/gen.py
    char cc[1100];                     // compiler: zig (as `zig cc`), or LARECOMP_CC / clang
    bool zig;
    char inc[1100], entry[1100], hle[1100];  // headers the game code includes, tools/gamelib_entry.c, HLE names
#ifdef __ANDROID__
    char sysroot[1200], resource[1200], ld[1200];  // the compiler's: --sysroot, -resource-dir, --ld-path
#endif
#ifdef _WIN32
    char implib[1100];  // the .exe's import library (the runtime functions the game code calls)
    char zig_rt[1100];  // the release's zig: its runtime built ahead of time (zig/rt, tools/zig_slim.sh), "" = none
#endif
} Tools;

static bool file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

#ifdef __ANDROID__
// The programs next to liblgpe.so (the APK's native library folder: rt_resource), their files in the kit.
static bool find_tools(Tools *t, const char *kit) {
    memset(t, 0, sizeof *t);
    char ld[1100];
    if (!kit || !rt_resource(GAMEBUILD_PYTHON, NULL, t->gen, sizeof t->gen) ||
        !rt_resource(GAMEBUILD_CLANG, NULL, t->cc, sizeof t->cc) || !rt_resource(GAMEBUILD_LLD, NULL, ld, sizeof ld))
        return false;
    snprintf(t->gen_script, sizeof t->gen_script, "%s/gamelib-src/tools/gen.py", kit);
    snprintf(t->inc, sizeof t->inc, "%s/gamelib-src/runtime", kit);
    snprintf(t->entry, sizeof t->entry, "%s/gamelib-src/tools/gamelib_entry.c", kit);
    snprintf(t->hle, sizeof t->hle, "%s/gamelib-src/runtime/hle/hle_symbols.txt", kit);
    snprintf(t->sysroot, sizeof t->sysroot, "--sysroot=%s/sysroot", kit);
    snprintf(t->resource, sizeof t->resource, "-resource-dir=%s/clang/lib/clang/21", kit);
    snprintf(t->ld, sizeof t->ld, "--ld-path=%s", ld);
    return file_exists(t->gen_script) && file_exists(t->inc) && file_exists(t->entry) && file_exists(t->hle) &&
           file_exists(t->sysroot + 10);
}
#else
static bool find_tools(Tools *t, const char *kit) {
    (void)kit;
    memset(t, 0, sizeof *t);
    const char *e = getenv("LARECOMP_GEN");
    if (e && *e) snprintf(t->gen, sizeof t->gen, "%s", e);
    else if (!rt_resource("lasgen" SEP "lasgen" PLAT_EXE_SUFFIX, NULL, t->gen, sizeof t->gen) &&
             !(rt_resource(NULL, "." PLAT_VENV_PYTHON, t->gen, sizeof t->gen) &&  // (a source checkout: .venv)
               rt_resource(NULL, "tools/gen.py", t->gen_script, sizeof t->gen_script)))
        return false;
    e = getenv("LARECOMP_CC");
    if (e && *e) snprintf(t->cc, sizeof t->cc, "%s", e);
    else if (rt_resource("zig" SEP "zig" PLAT_EXE_SUFFIX, NULL, t->cc, sizeof t->cc)) t->zig = true;
#ifndef _WIN32
    else if (rt_dev_mode() && file_exists("/usr/bin/clang")) snprintf(t->cc, sizeof t->cc, "/usr/bin/clang");
#endif
    else return false;
    if (!rt_resource("gamelib-src" SEP "cpu.h", "runtime/cpu.h", t->inc, sizeof t->inc) ||
        !rt_resource("gamelib-src" SEP "gamelib_entry.c", "tools/gamelib_entry.c", t->entry, sizeof t->entry) ||
        !rt_resource("gamelib-src" SEP "hle_symbols.txt", "runtime/hle/hle_symbols.txt", t->hle, sizeof t->hle))
        return false;
    char *s = strrchr(t->inc, '/'), *b = strrchr(t->inc, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
#ifdef _WIN32
    if (!rt_resource("lasrecomp.dll.a", "build/lasrecomp.dll.a", t->implib, sizeof t->implib)) return false;
    t->zig_rt[0] = 0;
    if (t->zig && rt_resource("zig" SEP "rt" SEP "link.rsp", NULL, t->zig_rt, sizeof t->zig_rt)) {
        char *s = strrchr(t->zig_rt, '/'), *b = strrchr(t->zig_rt, '\\');
        if (b > s) s = b;
        if (s) *s = 0;
        else t->zig_rt[0] = 0;
    }
#endif
    return true;
}
#endif

bool gamebuild_available(const char *kit) {
    Tools t;
    return find_tools(&t, kit);
}

static void compiler(Args *a, const Tools *t) {
    add(a, t->cc);
    if (t->zig) add(a, "cc");
#ifdef __ANDROID__
    add(a, "--target=aarch64-linux-android" STR(GAMELIB_ANDROID_API));
    add(a, t->sysroot);
    add(a, t->resource);
    add(a, t->ld);
#endif
}

// ------------------------------------------------------------------ generator progress (its log)
typedef struct {
    const char *name;
    char log[1100], out[1100];
    PlatProc p;
    int exit;                // -1 while running
    int files;               // chunk files written so far (complete)
    unsigned long long ci, n;  // functions written / all
} Gen;

static void read_gen_log(Gen *g) {
    FILE *f = fopen(g->log, "rb");
    if (!f) return;
    static char buf[1 << 16];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long from = size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0;
    fseek(f, from, SEEK_SET);
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *last = NULL;
    for (const char *p = strstr(buf, ": progress "); p; p = strstr(p + 1, ": progress ")) last = p;
    unsigned long long ci, all;
    int files;
    if (last && sscanf(last, ": progress %llu/%llu files %d", &ci, &all, &files) == 3) {
        g->ci = ci, g->n = all;
        if (files > g->files) g->files = files;
    }
}

static void log_tail(const char *path, char *out, size_t n) {  // the last line of a log (an error message)
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[4096];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
    size_t k = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[k] = 0;
    while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
    char *nl = strrchr(buf, '\n');
    snprintf(out, n, "%s", nl ? nl + 1 : buf);
}

// The end of a failed tool's log, every line into ours: a Python traceback (the generator) ends with its last line,
// the exception, but where it came from is the lines above it.
static void log_tail_all(const char *path, const char *who) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[6144];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
    size_t k = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[k] = 0;
    for (char *l = strtok(buf, "\r\n"); l; l = strtok(NULL, "\r\n"))
        if (!strstr(l, ": progress ")) LOG("[gamebuild]   %s| %s\n", who, l);
}

// ------------------------------------------------------------------ compiling
typedef struct {
    char src[1100], obj[1100], log[1100];
    char include[1100];  // a header put first (-include), or ""
    bool unoptimized;    // -O0
    unsigned long long bytes;
} Unit;

typedef struct {
    Unit *u;
    int n, cap;
} Units;

static void add_unit(Units *us, const char *src, const char *work, const char *stem) {
    if (us->n == us->cap) {
        us->cap = us->cap ? us->cap * 2 : 64;
        us->u = (Unit *)realloc(us->u, sizeof *us->u * us->cap);
    }
    Unit *u = &us->u[us->n++];
    memset(u, 0, sizeof *u);
    snprintf(u->src, sizeof u->src, "%s", src);
    snprintf(u->obj, sizeof u->obj, "%s" SEP "%s.o", work, stem);
    snprintf(u->log, sizeof u->log, "%s" SEP "%s.log", work, stem);
    struct stat st;
    u->bytes = stat(src, &st) == 0 ? (unsigned long long)st.st_size : 0;
}

// The flags the game code is built with: GAMELIB_CFLAGS (part of its id) and this CPU's level (gamelib_cpu_level, the
// rest of the id). zig cc reads -march=<cpu> with its own CPU names (x86_64_v3) and takes "-<feature>" off the end, so
// x86-64-v3 would be CPU "x86": the same CPU as -mcpu there.
static void add_cflags(Args *a, const Tools *t) {
    char buf[1024];
    const char *level = gamelib_cpu_level();
    if (strcmp(level, "base")) snprintf(buf, sizeof buf, "%s -march=x86-64-%s", GAMELIB_CFLAGS, level);
    else snprintf(buf, sizeof buf, "%s", GAMELIB_CFLAGS);
    for (char *f = strtok(buf, " "); f; f = strtok(NULL, " ")) {
        if (t->zig && !strncmp(f, "-march=", 7)) {
            char cpu[128];
            snprintf(cpu, sizeof cpu, "-mcpu=%s", f + 7);
            for (char *c = cpu + 6; *c; c++) if (*c == '-') *c = '_';
            add(a, cpu);
        } else {
            add(a, f);
        }
    }
}

static PlatProc start_compile(const Tools *t, const Unit *u) {
    Args a = {0};
    compiler(&a, t);
    add_cflags(&a, t);
    if (u->unoptimized) add(&a, "-O0");
    char inc[1200];
    snprintf(inc, sizeof inc, "-I%s", t->inc);
    add(&a, inc);
    char id[128];
    snprintf(id, sizeof id, "-DGAMELIB_ID=\"%s\"", gamelib_id());
    add(&a, id);
    if (u->include[0]) {
        add(&a, "-include");
        add(&a, u->include);
    }
    add(&a, "-c");
    add(&a, u->src);
    add(&a, "-o");
    add(&a, u->obj);
    PlatProc p = spawn(a.v, u->log);
    args_free(&a);
    return p;
}

// ------------------------------------------------------------------ Android: the ExeFS the library is for
#ifdef __ANDROID__
// The four modules' NSO build ids (header +0x40), as runtime/gamelib.c match_exefs checks them at load time.
static bool nso_build_id(const char *game_dir, const char *module, uint8_t id[32]) {
    char p[1100];
    snprintf(p, sizeof p, "%s" SEP "exefs" SEP "%s", game_dir, module);
    FILE *f = fopen(p, "rb");
    uint8_t h[0x60];
    bool ok = f && fread(h, 1, sizeof h, f) == sizeof h && !memcmp(h, "NSO0", 4);
    if (f) fclose(f);
    if (ok) memcpy(id, h + 0x40, 32);
    return ok;
}

// <work>/nso_ids.h for tools/gamelib_entry.c (GAMELIB_NSO_IDS), as build_android_gamelib.py writes it.
static bool write_nso_ids(const char *game_dir, const char *path) {
    static const char *const modules[] = {"main", "sdk", "subsdk0", "subsdk1"};
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fputs("#define GAMELIB_NSO_IDS { ", f);
    bool ok = true;
    for (int m = 0; m < 4 && ok; m++) {
        uint8_t id[32];
        ok = nso_build_id(game_dir, modules[m], id);
        fputs(m ? ", {" : "{", f);
        for (int i = 0; i < 32; i++) fprintf(f, i ? ", 0x%02x" : "0x%02x", id[i]);
        fputs("}", f);
    }
    fputs(" }\n", f);
    return fclose(f) == 0 && ok;
}

// Whether the generated file `stem` (e.g. subsdk0_289) of this ExeFS is one of GAMELIB_UNOPTIMIZED's.
static bool unoptimized(const char *game_dir, const char *module, const char *stem) {
    uint8_t id[32];
    char hex[65];
    if (!nso_build_id(game_dir, module, id)) return false;
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", id[i]);
    char list[2048];
    snprintf(list, sizeof list, "%s", GAMELIB_UNOPTIMIZED);
    char *save = NULL;
    for (char *entry = strtok_r(list, " ", &save); entry; entry = strtok_r(NULL, " ", &save)) {
        char *a = strchr(entry, ':'), *b = a ? strchr(a + 1, ':') : NULL;
        if (!b) continue;
        *a = 0, *b = 0;
        if (strcmp(entry, module) || strcmp(a + 1, hex)) continue;
        char *save2 = NULL;
        for (char *s = strtok_r(b + 1, ",", &save2); s; s = strtok_r(NULL, ",", &save2))
            if (!strcmp(s, stem)) return true;
    }
    return false;
}
#endif

// ------------------------------------------------------------------ the build
static bool stopped(const GameBuildOpts *o) { return o->cancelled && o->cancelled(); }

bool gamebuild_run(const char *game_dir, const GameBuildOpts *o, char *why, size_t why_size) {
    uint64_t t0 = plat_now_ns();
    static bool registered;
    if (!registered) registered = true, atexit(end_all);
    Tools t;
    if (!find_tools(&t, o->kit)) {
        snprintf(why, why_size, "the game code builder is missing from this copy of " RT_APP_NAME);
        return false;
    }
    char work[1100], lib[1100], tmp[1100];
    snprintf(work, sizeof work, "%s" SEP ".gamebuild", game_dir);
    snprintf(lib, sizeof lib, "%s" SEP "%s", game_dir, GAMELIB_NAME);
    snprintf(tmp, sizeof tmp, "%s" SEP "%s.tmp", work, GAMELIB_NAME);
    rt_remove_game_file(game_dir, ".gamebuild");
    rt_remove_game_file(game_dir, GAMELIB_NAME);
    rt_remove_game_file(game_dir, GAMELIB_NAME ".id");
    mkdir(work, 0755);
    if (t.zig) {  // its caches in the work folder too (deleted below), not ~/.cache: hundreds of MB, used once
        char zc[1200];
        snprintf(zc, sizeof zc, "%s" SEP "zig-cache", work);
#ifdef _WIN32
        _putenv_s("ZIG_GLOBAL_CACHE_DIR", zc);
        _putenv_s("ZIG_LOCAL_CACHE_DIR", zc);
#else
        setenv("ZIG_GLOBAL_CACHE_DIR", zc, 1);
        setenv("ZIG_LOCAL_CACHE_DIR", zc, 1);
#endif
    }
    LOG("[gamebuild] generator %s%s%s, compiler %s%s, %d jobs, CPU level %s\n", t.gen, t.gen_script[0] ? " " : "",
        t.gen_script, t.cc, t.zig ? " cc" : "", o->jobs, gamelib_cpu_level());

    // 1. the generator, every module at once; their finished files are compiled while it goes on (bases: rt.h)
    enum { NGEN = 4 };
    Gen gens[NGEN] = {{.name = "main"}, {.name = "sdk"}, {.name = "subsdk0"}, {.name = "subsdk1"}};
    static const unsigned long long base[NGEN] = {MAIN_BASE, SDK_BASE, SUBSDK0_BASE, SUBSDK1_BASE};
    bool ok = true;
    for (int i = 0; i < NGEN && ok; i++) {
        Gen *g = &gens[i];
        g->exit = -1;
        snprintf(g->log, sizeof g->log, "%s" SEP "gen_%s.log", work, g->name);
        snprintf(g->out, sizeof g->out, "%s" SEP "%s", work, g->name);
        char nso[1100];
        snprintf(nso, sizeof nso, "%s" SEP "exefs" SEP "%s", game_dir, g->name);
        Args a = {0};
        add(&a, t.gen);
        if (t.gen_script[0]) add(&a, t.gen_script);
        add(&a, g->name);
        add(&a, nso);
        char b[32];
        snprintf(b, sizeof b, "0x%llx", base[i]);
        add(&a, b);
        add(&a, g->out);
        // (the guest's FP/SIMD as inline asm on AArch64 hosts, as the Makefile's GENSIMD)
#if defined(__aarch64__)
        add(&a, "--simd"), add(&a, "asm");
#else
        add(&a, "--simd"), add(&a, "c");
#endif
        if (i == 1) { add(&a, "--hle"); add(&a, t.hle); }
        g->p = spawn(a.v, g->log);
        args_free(&a);
        if (!g->p) { snprintf(why, why_size, "the game code builder didn't start"); ok = false; }
    }

    Units units = {0};
    int queued[NGEN] = {0};  // chunk files of each module put in units so far
    bool tables[NGEN] = {false};
    int next = 0, jobs = o->jobs < 1 ? 1 : o->jobs > 64 ? 64 : o->jobs;
    struct { PlatProc p; int unit; } run[64];
    int nrun = 0;
    unsigned long long done_bytes = 0;
    double shown = 0;
    {
        add_unit(&units, t.entry, work, "gamelib_entry");
#ifdef __ANDROID__  // (the ExeFS the library is for, checked when it's loaded: runtime/gamelib.c match_exefs)
        snprintf(units.u[0].include, sizeof units.u[0].include, "%s" SEP "nso_ids.h", work);
        if (ok && !write_nso_ids(game_dir, units.u[0].include)) {
            snprintf(why, why_size, "the game's code files can't be read");
            ok = false;
        }
#endif
    }
    while (ok) {
        if (stopped(o)) { snprintf(why, why_size, "stopped"); ok = false; break; }
        // generator progress, newly finished files
        bool gens_done = true;
        double gen_frac = 0;
        unsigned long long written = 0;
        for (int i = 0; i < NGEN; i++) {
            Gen *g = &gens[i];
            if (g->exit < 0) {
                read_gen_log(g);
                int r = finished(g->p);
                if (r >= 0) {
                    g->exit = r;
                    read_gen_log(g);
                    if (r != 0) {
                        char last[300];
                        log_tail(g->log, last, sizeof last);
                        LOG("[gamebuild] generator (%s) failed (exit %d): %s\n", g->name, r, last);
                        log_tail_all(g->log, g->name);
                        snprintf(why, why_size, "the game code couldn't be prepared");
                        ok = false;
                    }
                }
            }
            if (g->exit != 0) gens_done = false;
            for (; queued[i] < g->files; queued[i]++) {
                char src[1100], stem[64];
                snprintf(stem, sizeof stem, "%s_%03d", g->name, queued[i]);
                snprintf(src, sizeof src, "%s" SEP "%s.c", g->out, stem);
                add_unit(&units, src, work, stem);
#ifdef __ANDROID__
                units.u[units.n - 1].unoptimized = unoptimized(game_dir, g->name, stem);
                if (units.u[units.n - 1].unoptimized) LOG("[gamebuild] %s at -O0\n", stem);
#endif
            }
            if (g->exit == 0 && !tables[i]) {
                char src[1100], stem[64];
                snprintf(stem, sizeof stem, "%s_table", g->name);
                snprintf(src, sizeof src, "%s" SEP "%s.c", g->out, stem);
                add_unit(&units, src, work, stem);
                tables[i] = true;
            }
            gen_frac += (g->exit == 0 ? 1 : g->n ? (double)g->ci / (double)g->n : 0) / NGEN;  // (0..1 over all modules)
        }
        if (!ok) break;
        for (int k = 0; k < units.n; k++) written += units.u[k].bytes;

        // compiles
        while (nrun < jobs && next < units.n) {
            PlatProc p = start_compile(&t, &units.u[next]);
            if (!p) { snprintf(why, why_size, "the compiler didn't start"); ok = false; break; }
            run[nrun].p = p, run[nrun].unit = next++;
            nrun++;
        }
        for (int k = 0; k < nrun; k++) {
            int r = finished(run[k].p);
            if (r < 0) continue;
            Unit *u = &units.u[run[k].unit];
            if (r != 0) {
                char last[300];
                log_tail(u->log, last, sizeof last);
                LOG("[gamebuild] compiling %s failed: %s\n", u->src, last);
                snprintf(why, why_size, "the game code didn't compile");
                ok = false;
            }
            done_bytes += u->bytes;
            if (run[k].unit > 0) remove(u->src);  // (generated C, done with: not kept. Unit 0 is the shipped entry file)
            run[k--] = run[--nrun];
        }
        if (!ok) break;
        if (gens_done && next == units.n && nrun == 0) break;

        // progress: the generator's share (its functions written), the compiler's (bytes of C compiled, of an
        // estimate of all of it while the generator still writes)
        double est_total = gens_done ? (double)written : gen_frac > 0.02 ? (double)written / gen_frac : 0;
        double comp_frac = est_total > 0 ? (double)done_bytes / est_total : 0;
        if (comp_frac > 1) comp_frac = 1;
        double f = 0.2 * gen_frac + 0.75 * comp_frac;
        double secs = (double)(plat_now_ns() - t0) / 1e9;
        if (gen_frac == 0) f = 0.05 * (secs / (secs + 20));  // (the generator's first pass: no count yet)
        if (f > shown) shown = f;
        if (o->progress) o->progress(shown, gen_frac < 1 && !gens_done ? "Reading the game code..." : "Recompiling...");
        sleep_ms(50);
    }
    for (int k = 0; k < nrun; k++) stop(run[k].p);  // (a failure: the rest is of no use - the failure shows at once)
    for (int i = 0; i < NGEN; i++)
        if (gens[i].p && gens[i].exit < 0) stop(gens[i].p);

    // 2. link
    if (ok) {
        if (o->progress) o->progress(shown > 0.95 ? shown : 0.95, "Finishing...");
        char rsp[1100], log[1100];
        snprintf(rsp, sizeof rsp, "%s" SEP "link.rsp", work);
        snprintf(log, sizeof log, "%s" SEP "link.log", work);
        FILE *f = fopen(rsp, "wb");
        if (f) {
            for (int k = 0; k < units.n; k++) {  // (forward slashes: the response file's backslashes are escapes)
                fputc('"', f);
                for (const char *c = units.u[k].obj; *c; c++) fputc(*c == '\\' ? '/' : *c, f);
                fputs("\"\n", f);
            }
            fclose(f);
        }
        Args a = {0};
        char at[1200];
        snprintf(at, sizeof at, "@%s", rsp);
#ifdef _WIN32
        if (t.zig_rt[0]) {  // the linker itself, with the runtime built ahead of time (its flags and libraries: link.rsp)
            char opt[1200];
            add(&a, t.cc);
            add(&a, "lld-link");
            snprintf(opt, sizeof opt, "@%s" SEP "link.rsp", t.zig_rt);
            add(&a, opt);
            snprintf(opt, sizeof opt, "-LIBPATH:%s", t.zig_rt);
            add(&a, opt);
            snprintf(opt, sizeof opt, "-OUT:%s", tmp);
            add(&a, opt);
            add(&a, at);
            add(&a, t.implib);
        } else
#endif
        {
            compiler(&a, &t);
            add_split(&a, GAMELIB_SHARED);
            add(&a, "-o");
            add(&a, tmp);
            add(&a, at);
#ifdef _WIN32
            add(&a, t.implib);
#endif
        }
        PlatProc p = f ? spawn(a.v, log) : 0;
        args_free(&a);
        int r;
        while (p && (r = finished(p)) < 0) {
            if (stopped(o)) { stop(p); r = -2; break; }
            sleep_ms(20);
        }
        if (!p) r = 255;
        if (r == -2) {
            snprintf(why, why_size, "stopped");
            ok = false;
        } else if (r != 0) {
            char last[300];
            log_tail(log, last, sizeof last);
            LOG("[gamebuild] linking failed: %s\n", last);
            snprintf(why, why_size, "the game code didn't link");
            ok = false;
        }
    }
    if (ok) {
        remove(lib);
        char idp[1100];
        snprintf(idp, sizeof idp, "%s.id", lib);
        FILE *f = NULL;
        if (rename(tmp, lib) != 0 || !(f = fopen(idp, "wb")) || fprintf(f, "%s\n", gamelib_id()) < 0) {
            snprintf(why, why_size, "the game code couldn't be saved");
            ok = false;
        }
        if (f) fclose(f);
    }
    free(units.u);
    rt_remove_game_file(game_dir, ".gamebuild");  // the C, the objects, the logs
    LOG("[gamebuild] %s in %.0fs\n", ok ? "done" : "failed", (double)(plat_now_ns() - t0) / 1e9);
    if (ok && o->progress) o->progress(1, "Finishing...");
    return ok;
}
