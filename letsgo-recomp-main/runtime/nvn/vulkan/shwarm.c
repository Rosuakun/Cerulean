// Shader warm list (Stage 1 of docs/native-vulkan-plan.md): what the renderer built during play - each program by
// content (its two stages' content hashes and the vertex / fragment keys, with the stages' bytes), each pipeline by its
// whole key and its program's content - kept in cache/shwarm.bin, and built again ahead of use on later boots
// (vulkan/exec.c, "shader warm list"). This file is the list itself: records, the file, signatures, counters.
//
// Why bytes and not a hook at SetShaders: over the task-5 route (RP6, 2026-11-25) only 24% of the programs the renderer
// built came 10 frames or more after the game's nvnProgramSetShaders of their shaders (median 4 frames,
// work/scratch/shaderpack/warm/report.md), too late to build them from there; so they are built at boot from stored bytes.
//
// debug.lgpe.shwarm (read at launch; LARECOMP_SHWARM on the desktop): unset = the default below, 1 record and prebuild,
// 0 off (nothing read or written: the renderer as before), 2 check (prebuild, and when the game asks for a program
// build it on demand as well and compare GLSL, SPIR-V and layout: "[shwarm]" lines).
//
// The file: written whole to a .tmp and renamed, on a worker (exec.c: after a quiet spell, with the pipeline cache);
// a bad checksum or another format starts it empty. Entries of another signature (settings, translator, driver) are
// kept and skipped. Caps: SHW_MAX_PROGS programs and SHW_MAX_PIPES pipelines, the least recently seen dropped first
// at each save (sessions: the file counts the boots that loaded it).
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <SDL3/SDL_timer.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include "../nvn.h"
#include "shaders.h"

#ifndef SHWARM_DEFAULT
#define SHWARM_DEFAULT 1
#endif
#define SHW_PATH "cache/shwarm.bin"
#define SHW_MAGIC 0x31574853u  // "SHW1"
#define SHW_VERSION 1u
// 248 programs and 386 pipelines (by content) over the task-5 route (Route 1, Saffron with its Pokemon Center, the
// forest, a wild battle; RP6, 2026-11-25): 2,048 / 4,096 cover ~8 such areas, and bound what a boot rebuilds (from the
// disk caches the route's took ~170 ms of worker CPU: ~0.7 ms a program with its pipelines, so ~1.5 s at the caps) and
// the memory the programs built ahead take. The stages' bytes average ~2.5 KB (shared between programs in the list;
// each program built ahead holds its own copy).
#define SHW_MAX_PROGS 2048
#define SHW_MAX_PIPES 4096
// The stages' bytes kept: programs past this (least recently seen first) are dropped with their stages. The route's
// 287 stages take ~0.9 MB, so 12 MB is ~13 times that; the records themselves add < 1.5 MB at the entry caps, so the
// file stays under ~14 MB. A file over SHW_MAX_FILE is not read (started empty, as a bad one).
#define SHW_MAX_STAGE_BYTES (12u << 20)
#define SHW_MAX_FILE (32l << 20)
#define SHW_KEY_MAX 64

int shwarm_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        char v[92] = "";
#ifdef __ANDROID__
        __system_property_get("debug.lgpe.shwarm", v);
#endif
        if (getenv("LARECOMP_SHWARM")) snprintf(v, sizeof v, "%s", getenv("LARECOMP_SHWARM"));
        mode = v[0] ? atoi(v) : SHWARM_DEFAULT;
        if (mode < 0 || mode > 2) mode = 0;
        LOG("[shwarm] mode %d (%s)\n", mode, mode == 0 ? "off" : mode == 1 ? "record and prebuild" : "check");
    }
    return mode;
}

typedef struct { uint64_t ch; uint32_t len, max; uint8_t *b; } Stage;  // max: the translation's limit (Prog.cmax)
typedef struct { uint64_t ck, sig, vch, fch; uint32_t last, ks; uint8_t vkey[SHW_KEY_MAX], fkey[SHW_KEY_MAX]; } PRec;
typedef struct { uint64_t pk, ck, sig; uint32_t last, ks; uint8_t *key; } KRec;
typedef struct { uint64_t *k; int32_t *v; uint32_t cap, n; } Idx;  // u64 -> index (open addressing, 0 = empty)

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static Stage *stg; static int nstg, cstg; static Idx istg;
static PRec *prg; static int nprg, cprg; static Idx iprg;
static KRec *pip; static int npip, cpip; static Idx ipip;
static uint32_t session = 1;
static bool loaded;
static unsigned dirty, last_dirty, quiet;
static _Atomic unsigned long cnt[SHW_COUNT];

void shwarm_count(int what, unsigned long n) { atomic_fetch_add(&cnt[what], n); }

static int32_t idx_get(const Idx *x, uint64_t k) {
    if (!x->cap) return -1;
    if (!k) k = 1;
    for (uint32_t i = (uint32_t)(k ^ (k >> 31)) & (x->cap - 1);; i = (i + 1) & (x->cap - 1)) {
        if (!x->k[i]) return -1;
        if (x->k[i] == k) return x->v[i];
    }
}
static void idx_put(Idx *x, uint64_t k, int32_t v) {
    if (!k) k = 1;
    if ((x->n + 1) * 2 > x->cap) {
        Idx y = {.cap = x->cap ? x->cap * 2 : 1024};
        y.k = calloc(y.cap, 8), y.v = calloc(y.cap, 4);
        for (uint32_t i = 0; i < x->cap; i++) if (x->k[i]) idx_put(&y, x->k[i], x->v[i]);
        free(x->k), free(x->v);
        *x = y;
    }
    uint32_t i = (uint32_t)(k ^ (k >> 31)) & (x->cap - 1);
    while (x->k[i] && x->k[i] != k) i = (i + 1) & (x->cap - 1);
    if (!x->k[i]) x->n++;
    x->k[i] = k, x->v[i] = v;
}
static void idx_free(Idx *x) { free(x->k), free(x->v); memset(x, 0, sizeof *x); }
// Programs and pipelines are indexed by content AND signature: the same content under another signature (another GPU
// driver, another translator) is an entry of its own, so each keeps its record and switching back finds it warm
static uint64_t kx(uint64_t k, uint64_t sig) { return k ^ (sig * 0x9e3779b97f4a7c15ull); }

// (under lk) entries; the stage bytes are copied
static void add_stage(uint64_t ch, const void *b, uint32_t len, uint32_t max) {
    if (!ch || idx_get(&istg, ch) >= 0) return;
    if (nstg == cstg) cstg = cstg ? cstg * 2 : 512, stg = realloc(stg, sizeof *stg * cstg);
    stg[nstg] = (Stage){ch, len, max, malloc(len)};
    memcpy(stg[nstg].b, b, len);
    idx_put(&istg, ch, nstg++);
}
static int add_prog(const PRec *r) {
    int32_t i = idx_get(&iprg, kx(r->ck, r->sig));
    if (i >= 0) return -1;
    if (nprg == cprg) cprg = cprg ? cprg * 2 : 512, prg = realloc(prg, sizeof *prg * cprg);
    prg[nprg] = *r;
    idx_put(&iprg, kx(r->ck, r->sig), nprg);
    return nprg++;
}
static int add_pipe(const KRec *r, const void *key) {
    if (idx_get(&ipip, kx(r->pk, r->sig)) >= 0) return -1;
    if (npip == cpip) cpip = cpip ? cpip * 2 : 1024, pip = realloc(pip, sizeof *pip * cpip);
    pip[npip] = *r;
    pip[npip].key = malloc(r->ks);
    memcpy(pip[npip].key, key, r->ks);
    idx_put(&ipip, kx(r->pk, r->sig), npip);
    return npip++;
}

bool shwarm_has_prog(uint64_t ck, uint64_t sig) {
    pthread_mutex_lock(&lk);
    int32_t i = idx_get(&iprg, kx(ck, sig));
    if (i >= 0 && prg[i].last != session) prg[i].last = session, dirty++;
    pthread_mutex_unlock(&lk);
    return i >= 0;
}
bool shwarm_has_stage(uint64_t ch) {
    pthread_mutex_lock(&lk);
    bool r = idx_get(&istg, ch) >= 0;
    pthread_mutex_unlock(&lk);
    return r;
}
void shwarm_rec_prog(uint64_t ck, uint64_t sig, uint64_t vch, uint64_t fch, const void *vkey, const void *fkey, uint32_t ks,
                     const void *vb, uint32_t vlen, uint32_t vmax, const void *fb, uint32_t flen, uint32_t fmax) {
    if (ks > SHW_KEY_MAX) return;
    PRec r = {.ck = ck, .sig = sig, .vch = vch, .fch = fch, .ks = ks};
    memcpy(r.vkey, vkey, ks), memcpy(r.fkey, fkey, ks);
    pthread_mutex_lock(&lk);
    r.last = session;
    if (vb) add_stage(vch, vb, vlen, vmax);
    if (fb) add_stage(fch, fb, flen, fmax);
    if (add_prog(&r) >= 0) dirty++, atomic_fetch_add(&cnt[SHW_RECORDED_PROGS], 1);
    pthread_mutex_unlock(&lk);
}
void shwarm_rec_pipe(uint64_t pk, uint64_t ck, uint64_t sig, const void *key, uint32_t ks) {
    KRec r = {.pk = pk, .ck = ck, .sig = sig, .ks = ks};
    pthread_mutex_lock(&lk);
    int32_t i = idx_get(&ipip, kx(pk, sig));
    if (i >= 0) {
        if (pip[i].last != session) pip[i].last = session, dirty++;
    } else {
        r.last = session;
        add_pipe(&r, key);
        dirty++, atomic_fetch_add(&cnt[SHW_RECORDED_PIPES], 1);
    }
    pthread_mutex_unlock(&lk);
}

// The warm pass's programs: this signature's, in the order they were first used. The array and the stage bytes in it
// are malloc'd copies the caller owns (exec.c shw_pass: the bytes go to the programs it builds, the array is freed).
int shwarm_take_progs(uint64_t sig, ShwProg **out) {
    pthread_mutex_lock(&lk);
    ShwProg *a = calloc(nprg ? nprg : 1, sizeof *a);
    int n = 0, other = 0;
    for (int i = 0; i < nprg && n < SHW_MAX_PROGS; i++) {
        const PRec *r = &prg[i];
        if (r->sig != sig) { other++; continue; }
        int32_t sv = idx_get(&istg, r->vch), sf = r->fch ? idx_get(&istg, r->fch) : -1;
        if (sv < 0 || (r->fch && sf < 0)) { other++; continue; }
        ShwProg *p = &a[n++];
        p->ck = r->ck, p->vch = r->vch, p->fch = r->fch, p->ks = r->ks;
        memcpy(p->vkey, r->vkey, r->ks), memcpy(p->fkey, r->fkey, r->ks);
        p->vlen = stg[sv].len, p->vmax = stg[sv].max, p->vblob = malloc(p->vlen), memcpy(p->vblob, stg[sv].b, p->vlen);
        if (sf >= 0)
            p->flen = stg[sf].len, p->fmax = stg[sf].max, p->fblob = malloc(p->flen), memcpy(p->fblob, stg[sf].b, p->flen);
    }
    pthread_mutex_unlock(&lk);
    atomic_fetch_add(&cnt[SHW_SIGSKIP_PROGS], (unsigned long)other);
    *out = a;
    return n;
}
// The pipelines recorded for a program (by its content), this signature's: an array of key copies, *ks their size
int shwarm_take_pipes(uint64_t ck, uint64_t sig, uint32_t ks, uint8_t **keys) {
    pthread_mutex_lock(&lk);
    int n = 0, cap = 8, other = 0;
    uint8_t *a = malloc((size_t)cap * ks);
    for (int i = 0; i < npip; i++) {
        if (pip[i].ck != ck) continue;
        if (pip[i].sig != sig || pip[i].ks != ks) { other++; continue; }
        if (n == cap) cap *= 2, a = realloc(a, (size_t)cap * ks);
        memcpy(a + (size_t)n * ks, pip[i].key, ks);
        n++;
    }
    pthread_mutex_unlock(&lk);
    atomic_fetch_add(&cnt[SHW_SIGSKIP_PIPES], (unsigned long)other);
    *keys = a;
    return n;
}

// ---- the file
static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}
typedef struct { uint8_t *b; size_t n, cap; } Buf;
static void put(Buf *o, const void *p, size_t n) {
    if (o->n + n > o->cap) { o->cap = (o->n + n) * 2 + 4096; o->b = realloc(o->b, o->cap); }
    memcpy(o->b + o->n, p, n);
    o->n += n;
}
#define PUT(o, v) put(o, &(v), sizeof(v))
typedef struct { const uint8_t *b; size_t n, at; bool bad; } Rd;
static const void *get(Rd *r, size_t n) {
    if (r->bad || r->at + n > r->n) { r->bad = true; return NULL; }
    const void *p = r->b + r->at;
    r->at += n;
    return p;
}
static void get_into(Rd *r, void *v, size_t n) {
    const void *q = get(r, n);
    if (q) memcpy(v, q, n);
}
#define GET(r, v) get_into(r, &(v), sizeof(v))

// (worker) the file read in, then the entries recorded before (the first draws of this boot) after its own
void shwarm_load(void) {
    if (shwarm_mode() == 0) return;
    FILE *f = fopen(SHW_PATH, "rb");
    uint8_t *d = NULL;
    long n = 0;
    if (f) {
        fseek(f, 0, SEEK_END);
        n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > SHW_MAX_FILE) n = 0;  // (not ours, or garbled: started empty)
        d = n > 0 ? malloc((size_t)n) : NULL;
        if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) n = 0;
        fclose(f);
    }
    // read into fresh tables
    Stage *s0 = NULL; PRec *p0 = NULL; KRec *k0 = NULL;
    int ns = 0, np = 0, nk = 0;
    uint32_t sess = 0;
    const char *why = n ? NULL : "none";
    if (n >= 32) {
        uint64_t sum;
        memcpy(&sum, d + n - 8, 8);
        Rd r = {d, (size_t)n - 8, 0, false};
        uint32_t magic = 0, ver = 0;
        GET(&r, magic), GET(&r, ver), GET(&r, sess);
        uint32_t cs = 0, cp = 0, ck = 0;
        GET(&r, cs), GET(&r, cp), GET(&r, ck);
        if (magic != SHW_MAGIC || ver != SHW_VERSION) why = "another format";
        else if (fnv(0xcbf29ce484222325ull, d, (size_t)n - 8) != sum) why = "a bad checksum";
        else {
            s0 = calloc(cs ? cs : 1, sizeof *s0), p0 = calloc(cp ? cp : 1, sizeof *p0), k0 = calloc(ck ? ck : 1, sizeof *k0);
            for (uint32_t i = 0; i < cs && !r.bad; i++) {
                Stage s = {0};
                GET(&r, s.ch), GET(&r, s.len), GET(&r, s.max);
                const void *b = get(&r, s.len);
                if (!b) break;
                s.b = malloc(s.len), memcpy(s.b, b, s.len);
                s0[ns++] = s;
            }
            for (uint32_t i = 0; i < cp && !r.bad; i++) {
                PRec p = {0};
                GET(&r, p.ck), GET(&r, p.sig), GET(&r, p.vch), GET(&r, p.fch), GET(&r, p.last), GET(&r, p.ks);
                if (p.ks > SHW_KEY_MAX) { r.bad = true; break; }
                const void *a = get(&r, p.ks), *b = get(&r, p.ks);
                if (!a || !b) break;
                memcpy(p.vkey, a, p.ks), memcpy(p.fkey, b, p.ks);
                p0[np++] = p;
            }
            for (uint32_t i = 0; i < ck && !r.bad; i++) {
                KRec k = {0};
                GET(&r, k.pk), GET(&r, k.ck), GET(&r, k.sig), GET(&r, k.last), GET(&r, k.ks);
                const void *b = k.ks < 4096 ? get(&r, k.ks) : NULL;
                if (!b) { r.bad = true; break; }
                k.key = malloc(k.ks), memcpy(k.key, b, k.ks);
                k0[nk++] = k;
            }
            if (r.bad) why = "a short file";
        }
    }
    free(d);
    pthread_mutex_lock(&lk);
    // what was recorded before the file was read goes after it
    Stage *es = stg; PRec *ep = prg; KRec *ek = pip;
    int ens = nstg, enp = nprg, enk = npip;
    stg = NULL, prg = NULL, pip = NULL, nstg = nprg = npip = cstg = cprg = cpip = 0;
    idx_free(&istg), idx_free(&iprg), idx_free(&ipip);
    if (!why) {
        for (int i = 0; i < ns; i++) { add_stage(s0[i].ch, s0[i].b, s0[i].len, s0[i].max); free(s0[i].b); }
        for (int i = 0; i < np; i++) add_prog(&p0[i]);
        for (int i = 0; i < nk; i++) { add_pipe(&k0[i], k0[i].key); free(k0[i].key); }
    } else {
        for (int i = 0; i < ns; i++) free(s0[i].b);
        for (int i = 0; i < nk; i++) free(k0[i].key);
        sess = 0;
    }
    session = sess + 1;
    for (int i = 0; i < ens; i++) { add_stage(es[i].ch, es[i].b, es[i].len, es[i].max); free(es[i].b); }
    for (int i = 0; i < enp; i++) { ep[i].last = session; if (add_prog(&ep[i]) < 0) { int32_t j = idx_get(&iprg, kx(ep[i].ck, ep[i].sig)); prg[j].last = session; } }
    for (int i = 0; i < enk; i++) {
        ek[i].last = session;
        if (add_pipe(&ek[i], ek[i].key) < 0) pip[idx_get(&ipip, kx(ek[i].pk, ek[i].sig))].last = session;
        free(ek[i].key);
    }
    free(es), free(ep), free(ek);
    loaded = true;
    dirty++;  // (the session count)
    int fs = nstg, fp = nprg, fk = npip;
    pthread_mutex_unlock(&lk);
    free(s0), free(p0), free(k0);
    LOG("[shwarm] %s: %s; session %u, %d programs, %d pipelines, %d stages (%ld bytes)\n", SHW_PATH,
        why ? why : "read", session, fp, fk, fs, n);
}

static int cmp_last_desc(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;  // (the first member of the sort items: last)
    return x < y ? 1 : x > y ? -1 : 0;
}
typedef struct { uint32_t last; int i; } SortIt;

// (worker) written whole, atomically; the caps applied to what is written
void shwarm_save(void) {
    if (shwarm_mode() == 0) return;
    uint64_t t0 = SDL_GetTicksNS();
    Buf o = {0};
    pthread_mutex_lock(&lk);
    if (!loaded) { pthread_mutex_unlock(&lk); return; }
    unsigned saved_dirty = dirty;
    // programs kept: the SHW_MAX_PROGS most recently seen while their stages' bytes fit SHW_MAX_STAGE_BYTES (first-use
    // order kept in the file); pipelines of kept programs, the SHW_MAX_PIPES most recently seen; stages that a kept
    // program names
    uint8_t *keep_p = calloc(nprg ? nprg : 1, 1), *keep_k = calloc(npip ? npip : 1, 1), *keep_s = calloc(nstg ? nstg : 1, 1);
    SortIt *it = malloc(sizeof *it * (size_t)(nprg > npip ? (nprg ? nprg : 1) : npip));
    for (int i = 0; i < nprg; i++) it[i] = (SortIt){prg[i].last, i};
    qsort(it, (size_t)nprg, sizeof *it, cmp_last_desc);
    size_t stage_bytes = 0;
    for (int i = 0, kept = 0; i < nprg && kept < SHW_MAX_PROGS; i++) {
        const PRec *p = &prg[it[i].i];
        int32_t a = idx_get(&istg, p->vch), b = p->fch ? idx_get(&istg, p->fch) : -1;
        size_t add = (a >= 0 && !keep_s[a] ? stg[a].len : 0) + (b >= 0 && !keep_s[b] && b != a ? stg[b].len : 0);
        if (stage_bytes + add > SHW_MAX_STAGE_BYTES) continue;  // (a smaller one may still fit)
        stage_bytes += add, kept++;
        keep_p[it[i].i] = 1;
        if (a >= 0) keep_s[a] = 1;
        if (b >= 0) keep_s[b] = 1;
    }
    int nk = 0;
    Idx kc = {0};  // the kept programs' content keys (a pipeline's signature is not its program's)
    for (int i = 0; i < nprg; i++) if (keep_p[i]) idx_put(&kc, prg[i].ck, i);
    for (int i = 0; i < npip; i++) if (idx_get(&kc, pip[i].ck) >= 0) it[nk++] = (SortIt){pip[i].last, i};
    idx_free(&kc);
    qsort(it, (size_t)nk, sizeof *it, cmp_last_desc);
    for (int i = 0; i < nk && i < SHW_MAX_PIPES; i++) keep_k[it[i].i] = 1;
    free(it);
    uint32_t cs = 0, cp = 0, ck = 0;
    for (int i = 0; i < nstg; i++) cs += keep_s[i];
    for (int i = 0; i < nprg; i++) cp += keep_p[i];
    for (int i = 0; i < npip; i++) ck += keep_k[i];
    uint32_t magic = SHW_MAGIC, ver = SHW_VERSION;
    PUT(&o, magic), PUT(&o, ver), PUT(&o, session), PUT(&o, cs), PUT(&o, cp), PUT(&o, ck);
    for (int i = 0; i < nstg; i++)
        if (keep_s[i]) { PUT(&o, stg[i].ch), PUT(&o, stg[i].len), PUT(&o, stg[i].max); put(&o, stg[i].b, stg[i].len); }
    for (int i = 0; i < nprg; i++) {
        if (!keep_p[i]) continue;
        const PRec *p = &prg[i];
        PUT(&o, p->ck), PUT(&o, p->sig), PUT(&o, p->vch), PUT(&o, p->fch), PUT(&o, p->last), PUT(&o, p->ks);
        put(&o, p->vkey, p->ks), put(&o, p->fkey, p->ks);
    }
    for (int i = 0; i < npip; i++) {
        if (!keep_k[i]) continue;
        const KRec *k = &pip[i];
        PUT(&o, k->pk), PUT(&o, k->ck), PUT(&o, k->sig), PUT(&o, k->last), PUT(&o, k->ks);
        put(&o, k->key, k->ks);
    }
    pthread_mutex_unlock(&lk);
    free(keep_p), free(keep_k), free(keep_s);
    uint64_t sum = fnv(0xcbf29ce484222325ull, o.b, o.n);
    PUT(&o, sum);
    mkdir("cache", 0755);
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%s.tmp", SHW_PATH);
    FILE *f = fopen(tmp, "wb");
    bool ok = f && fwrite(o.b, 1, o.n, f) == o.n;
    if (f) ok = fclose(f) == 0 && ok;
    if (ok) ok = rename(tmp, SHW_PATH) == 0;
    if (!ok) remove(tmp);
    free(o.b);
    pthread_mutex_lock(&lk);
    if (ok && dirty == saved_dirty) dirty = 0, last_dirty = 0;
    pthread_mutex_unlock(&lk);
    LOG("[shwarm] saved %s: %u programs, %u pipelines, %u stages, %zu bytes (%.1f ms)%s\n", SHW_PATH, cp, ck, cs,
        o.n, (SDL_GetTicksNS() - t0) / 1e6, ok ? "" : " - FAILED");
}

// (render thread, every few seconds) changed and then quiet for three calls: time to save
bool shwarm_save_due(void) {
    if (shwarm_mode() == 0) return false;
    pthread_mutex_lock(&lk);
    bool due = false;
    if (loaded && dirty && dirty == last_dirty) { if (++quiet >= 3) due = true, quiet = 0, last_dirty = 0; }
    else quiet = 0, last_dirty = dirty;
    pthread_mutex_unlock(&lk);
    return due;
}

void shwarm_log(void) {
    unsigned long c[SHW_COUNT];
    for (int i = 0; i < SHW_COUNT; i++) c[i] = atomic_load(&cnt[i]);
    LOG("[shwarm] mode %d session %u: recorded %lu programs / %lu pipelines; rebuilt %lu / %lu (failed %lu); skipped by "
        "signature %lu / %lu; hits %lu / %lu, misses %lu / %lu; promoted %lu; check: %lu compared, %lu differ\n",
        shwarm_mode(), session, c[SHW_RECORDED_PROGS], c[SHW_RECORDED_PIPES], c[SHW_REBUILT_PROGS], c[SHW_REBUILT_PIPES],
        c[SHW_FAILED], c[SHW_SIGSKIP_PROGS], c[SHW_SIGSKIP_PIPES], c[SHW_HIT_PROGS], c[SHW_HIT_PIPES],
        c[SHW_MISS_PROGS], c[SHW_MISS_PIPES], c[SHW_PROMOTED], c[SHW_COMPARED], c[SHW_DIFFS]);
}
