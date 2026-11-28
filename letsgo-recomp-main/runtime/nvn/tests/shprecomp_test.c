// Host test of the shader precompile (runtime/nvn/vulkan/shscan.c, shprecomp.c) with the real translator:
//
//   shprecomp_test                                  self-checks only (crafted and garbled inputs)
//   shprecomp_test <romfs.bin> <exefs/main> [<shwarm.bin>] [--glsl <dir>] [--all]
//   shprecomp_test --pass <game dir> [<shwarm.bin>]  the same for <game dir>/romfs.bin and exefs/main, then the pass
//                                                   itself (shprecomp_start: threads, cancel, resume, the stamp in
//                                                   ./cache - run it in a scratch folder) with the SPIR-V compile
//                                                   stubbed: every text it compiles is checked against the scan
//
// With game files: every vertex / fragment stage the scan finds is translated with the keys the precompile builds
// (shscan_keys), as shprecomp.c does. Given a warm list (cache/shwarm.bin, recorded on a device by playing), each of
// its programs is translated the way the renderer did at the draw (exec.c translate_program: the recorded keys, the
// fragment's vs_out_mask from its vertex shader) and its two GLSL texts looked up in what the precompile made. Equal
// text is a SPIR-V cache hit at run time (shaders.c keys its cache on the text and the stage alone). --glsl writes
// every precompiled text to <dir>/<n>_<origin>.vert|.frag (for glslc). --all: the stages shscan_ahead leaves out
// too (to measure what they would cost). Nothing else is written.
//
// Build, from letsgo-recomp-main (headers needed: Vulkan's - include/vulkan and include/vk_video, e.g. copied out of
// the NDK's sysroot -, SDL3's, VulkanMemoryAllocator's):
//   clang -O2 -DVK_NO_PROTOTYPES -Iruntime -Iruntime/nvn -Ithird_party/volk -I<Vulkan> -I<SDL3>/include -I<VMA>/include
//         runtime/nvn/tests/shprecomp_test.c runtime/nvn/vulkan/shscan.c runtime/nvn/vulkan/shprecomp.c
//         runtime/nvn/maxwell/translate.c -lpthread -o shprecomp_test
// Windows with the MSVC runtime (clang's default there): add -Iruntime/nvn/tests/win_shims -include
// runtime/nvn/tests/win_shims/stat64.h -D_CRT_SECURE_NO_WARNINGS and drop -lpthread (the shims: pthread.h,
// unistd.h, a 64-bit stat). -fsanitize=address works on both.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "maxwell/shader.h"
#include "rt.h"
#include "settings.h"
#include "vulkan/shaders.h"
#include "vulkan/shprecomp.h"
#include "vulkan/shscan.h"

extern _Thread_local bool maxwell_glc_bypass;  // maxwell/translate.c: no glsl.pak read or written
extern size_t maxwell_code_len(const uint8_t *blob, size_t max_size, int stage);

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static uint64_t text_key(const char *src, int stage) {  // (what decides a SPIR-V cache entry: the text and the stage)
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)stage;
    for (const char *p = src; *p; p++) h = (h ^ (uint8_t)*p) * 0x100000001B3ull;
    return h ? h : 1;
}

// ---- a set of u64
typedef struct { uint64_t *k; size_t cap, n; } Set;
static bool set_has(const Set *s, uint64_t k) {
    if (!s->cap) return false;
    for (size_t i = (k ^ (k >> 31)) & (s->cap - 1); s->k[i]; i = (i + 1) & (s->cap - 1)) if (s->k[i] == k) return true;
    return false;
}
static void set_add(Set *s, uint64_t k) {
    if (set_has(s, k)) return;
    if ((s->n + 1) * 2 > s->cap) {
        Set t = {calloc(s->cap ? s->cap * 2 : 4096, 8), s->cap ? s->cap * 2 : 4096, 0};
        for (size_t i = 0; i < s->cap; i++) if (s->k[i]) set_add(&t, s->k[i]);
        free(s->k);
        *s = t;
    }
    size_t i = (k ^ (k >> 31)) & (s->cap - 1);
    while (s->k[i]) i = (i + 1) & (s->cap - 1);
    s->k[i] = k, s->n++;
}

// ---- stubs of what shprecomp.c calls outside the files under test: the SPIR-V compile records each text
Settings g_settings;  // (zeroes: antialias off, so no jittered keys)
static Set compiled;
static pthread_mutex_t compiled_lk = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned long stub_calls, stub_unstored;
static _Atomic bool stub_fail_store;  // (set: every text after it reported as not stored, as on a full disk)
uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords) {
    (void)name;
    pthread_mutex_lock(&compiled_lk);
    set_add(&compiled, text_key(src, stage));
    pthread_mutex_unlock(&compiled_lk);
    stub_calls++;
    if (stub_fail_store) stub_unstored++;
    uint32_t *w = malloc(4);
    *w = 0x07230203, *nwords = 1;
    return w;
}
void vk_spirv_cache_counts(VkSpirvCounts *c) {
    *c = (VkSpirvCounts){0, stub_calls, stub_calls - stub_unstored, stub_unstored, (unsigned long long)stub_calls * 4};
}
int vk_spirv_opt_mode(void) { return 0; }
uint64_t SDL_GetTicksNS(void) { return (uint64_t)clock() * (1000000000ull / CLOCKS_PER_SEC); }
int SDL_GetNumLogicalCPUCores(void) { return 8; }

static void wait_ms(int ms) {
    clock_t end = clock() + (clock_t)ms * CLOCKS_PER_SEC / 1000;
    while (clock() < end) {}
}
// The pass: cancelled while compiling, resumed, finished; its texts are the scan's; the stamp says when to run again
static void pass_test(const char *dir, const Set *made) {
    remove("cache/shprecomp.txt");
    CHECK(shprecomp_needed(dir));
    CHECK(!shprecomp_start("no-such-folder"));
    CHECK(shprecomp_start(dir));
    CHECK(!shprecomp_start(dir));  // (one at a time)
    float last = 0;
    bool backwards = false;
    while (shprecomp_running() && !(shprecomp_state() == SHP_COMPILING && shprecomp_progress() > 0.5f)) {
        float p = shprecomp_progress();
        backwards |= p < last, last = p;
        wait_ms(5);
    }
    CHECK(!backwards);
    shprecomp_cancel();
    clock_t t = clock();
    while (shprecomp_running()) wait_ms(5);
    char st[192];
    shprecomp_status(st, sizeof st);
    printf("pass: cancel took %.2f s: %s\n", (double)(clock() - t) / CLOCKS_PER_SEC, st);
    CHECK(shprecomp_state() == SHP_CANCELLED);
    CHECK(shprecomp_needed(dir));  // (no stamp after a cancel)
    size_t after_cancel = compiled.n;
    CHECK(after_cancel > 0 && after_cancel < made->n);
    CHECK(shprecomp_start(dir));
    while (shprecomp_running()) wait_ms(20);
    shprecomp_status(st, sizeof st);
    printf("pass: %s\n", st);
    CHECK(shprecomp_state() == SHP_DONE);
    CHECK(shprecomp_progress() == 1.0f);
    CHECK(!shprecomp_needed(dir));
    // every text the scan's keys make, and nothing else
    size_t missing = 0, extra = 0;
    for (size_t i = 0; i < made->cap; i++) if (made->k[i] && !set_has(&compiled, made->k[i])) missing++;
    for (size_t i = 0; i < compiled.cap; i++) if (compiled.k[i] && !set_has(made, compiled.k[i])) extra++;
    printf("pass: %zu texts compiled (%zu before the cancel), %zu of the scan's missing, %zu not the scan's\n", compiled.n,
           after_cancel, missing, extra);
    CHECK(!missing && !extra);
    // another stamp (other files, translator or settings): needed again
    FILE *f = fopen("cache/shprecomp.txt", "w");
    if (f) fputs("shprecomp 0000000000000001\n", f), fclose(f);
    CHECK(shprecomp_needed(dir));
    remove("cache/shprecomp.txt");
    // compiled but not stored (a full disk): failed, no stamp
    stub_fail_store = true;
    CHECK(shprecomp_start(dir));
    while (shprecomp_running()) wait_ms(20);
    shprecomp_status(st, sizeof st);
    printf("pass, stores failing: %s\n", st);
    CHECK(shprecomp_state() == SHP_FAILED);
    CHECK(shprecomp_needed(dir));
    stub_fail_store = false;
}

// ---- self-checks: crafted containers, garbled input
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void self_checks(void) {
    // a container with two blocks, a vertex and a fragment stage, each a few instructions and the end padding
    enum { SZ = 0x1000 };
    uint8_t *d = calloc(1, SZ * 2);
    static const uint8_t sig[12] = {'B', 'N', 'S', 'H', 0, 0, 0, 0, 5, 1, 2, 0};
    memcpy(d + 0x100, sig, 12);
    put32(d + 0x100 + 0x1C, 0x800);
    memcpy(d + 0x100 + 0x60, "grsc", 4);
    for (int b = 0; b < 2; b++) {
        uint8_t *blk = d + 0x100 + 0x200 + b * 0x200;
        put32(blk, 0x12345678);
        put32(blk + 0x30, (b ? 5u : 1u) << 10);  // SPH type: vertex, fragment
        for (int w = 0; w < 12; w++) put32(blk + 0x80 + w * 8, 0x50b0000u + (uint32_t)w), put32(blk + 0x84 + w * 8, 0xe3000000u);
    }
    ShStageSet s = {0};
    shscan_buffer(&s, d, SZ * 2);
    CHECK(s.containers == 1);
    CHECK(s.n == 2);
    if (s.n == 2) CHECK(s.v[0].stage == STAGE_VERTEX && s.v[1].stage == STAGE_FRAGMENT);
    shscan_buffer(&s, d, SZ * 2);  // the same again: nothing new
    CHECK(s.n == 2);
    shscan_free(&s);
    // its size past the end of what was read: not a container
    put32(d + 0x100 + 0x1C, SZ * 4);
    shscan_buffer(&s, d, SZ * 2);
    CHECK(s.containers == 0 && s.n == 0);
    shscan_free(&s);
    // cut anywhere: no read past the end (run under ASan to see it)
    put32(d + 0x100 + 0x1C, 0x800);
    for (size_t n = 0; n < 0x900; n += 7) { uint8_t *c = malloc(n ? n : 1); memcpy(c, d, n); shscan_buffer(&s, c, n); free(c); }
    shscan_free(&s);
    // garbage: no crash, nothing found
    srand(1);
    for (int i = 0; i < SZ * 2; i++) d[i] = (uint8_t)rand();
    shscan_buffer(&s, d, SZ * 2);
    CHECK(s.n == 0);
    shscan_free(&s);
    free(d);
    // keys
    ShaderInfo vi = {0};
    ShaderKey k[SHSCAN_MAX_KEYS];
    vi.attr_mask = 0x7F;  // attributes 0-6
    CHECK(shscan_keys(STAGE_VERTEX, &vi, false, k) == 1 && k[0].attr_kind[7] == 0 && k[0].flip_y && k[0].depth_minus_one);
    vi.attr_mask = 1u << 7 | 1u << 11 | 1;
    int n = shscan_keys(STAGE_VERTEX, &vi, true, k);
    CHECK(n == 8);
    int uint7 = 0;
    for (int i = 0; i < n; i++) {
        uint7 += k[i].attr_kind[7] == 2;
        CHECK(k[i].attr_kind[0] == 0);
    }
    CHECK(uint7 == 4);
    CHECK(shscan_keys(STAGE_FRAGMENT, NULL, true, k) == 1 && k[0].vs_out_mask == 0xFFFFFFFFu && !k[0].jitter);
}

// ---- the warm list (shwarm.c's file format, version 1)
typedef struct { uint64_t ch; uint32_t len, max; const uint8_t *b; } WStage;
static const WStage *wfind(const WStage *v, uint32_t n, uint64_t ch) {
    for (uint32_t i = 0; i < n; i++) if (v[i].ch == ch) return &v[i];
    return NULL;
}
static const char *const origin_name[SHSRC_COUNT] = {"archives (.gfpak)", "effects (.ptcl)", "other files", "main"};
static Set made_by[SHSRC_COUNT];  // texts by where their stage was found

static void against_warm_list(const char *path, const Set *made) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); failures++; return; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)n);
    if (fread(d, 1, (size_t)n, f) != (size_t)n) n = 0;
    fclose(f);
    uint32_t hd[6];
    if (n < 32 || (memcpy(hd, d, 24), hd[0] != 0x31574853u || hd[1] != 1)) { fprintf(stderr, "%s: not a warm list\n", path); failures++; free(d); return; }
    size_t at = 24;
    WStage *st = calloc(hd[3] ? hd[3] : 1, sizeof *st);
    for (uint32_t i = 0; i < hd[3]; i++) {
        memcpy(&st[i].ch, d + at, 8), memcpy(&st[i].len, d + at + 8, 4), memcpy(&st[i].max, d + at + 12, 4);
        st[i].b = d + at + 16, at += 16 + st[i].len;
    }
    int progs = 0, v_hit = 0, f_hit = 0, both = 0, f_progs = 0, hit_by[SHSRC_COUNT] = {0};
    Set vs_all = {0}, vs_hit = {0}, fs_all = {0}, fs_hit = {0};
    for (uint32_t i = 0; i < hd[4]; i++) {
        uint64_t ck, sig, vch, fch;
        uint32_t last, ks;
        memcpy(&ck, d + at, 8), memcpy(&sig, d + at + 8, 8), memcpy(&vch, d + at + 16, 8), memcpy(&fch, d + at + 24, 8);
        memcpy(&last, d + at + 32, 4), memcpy(&ks, d + at + 36, 4);
        at += 40;
        ShaderKey vk = {0}, fk = {0};
        memcpy(&vk, d + at, ks < sizeof vk ? ks : sizeof vk), memcpy(&fk, d + at + ks, ks < sizeof fk ? ks : sizeof fk);
        at += 2 * (size_t)ks;
        const WStage *sv = wfind(st, hd[3], vch), *sf = fch ? wfind(st, hd[3], fch) : NULL;
        if (!sv) continue;
        ShaderInfo *vi = maxwell_translate(sv->b, sv->max < sv->len ? sv->max : sv->len, STAGE_VERTEX, &vk);
        if (!vi->msl) { maxwell_free(vi); continue; }
        progs++;
        bool vh = set_has(made, text_key(vi->msl, STAGE_VERTEX)), fh = true;
        for (int o = 0; o < SHSRC_COUNT; o++) hit_by[o] += set_has(&made_by[o], text_key(vi->msl, STAGE_VERTEX));
        set_add(&vs_all, vch);
        if (vh) set_add(&vs_hit, vch);
        if (sf) {
            fk.vs_out_mask = vi->out_mask, fk.vel_vs = vi->vel;
            ShaderInfo *fi = maxwell_translate(sf->b, sf->max < sf->len ? sf->max : sf->len, STAGE_FRAGMENT, &fk);
            fh = fi->msl && set_has(made, text_key(fi->msl, STAGE_FRAGMENT));
            for (int o = 0; o < SHSRC_COUNT && fi->msl; o++) hit_by[o] += set_has(&made_by[o], text_key(fi->msl, STAGE_FRAGMENT));
            f_progs++, f_hit += fh;
            set_add(&fs_all, fch);
            if (fh) set_add(&fs_hit, fch);
            maxwell_free(fi);
        }
        v_hit += vh, both += vh && fh;
        maxwell_free(vi);
    }
    printf("warm list %s: %d programs (signature of the file's own run)\n", path, progs);
    printf("  vertex text precompiled:   %d of %d programs, %zu of %zu distinct stages\n", v_hit, progs, vs_hit.n, vs_all.n);
    printf("  fragment text precompiled: %d of %d programs, %zu of %zu distinct stages\n", f_hit, f_progs, fs_hit.n, fs_all.n);
    printf("  both stages precompiled:   %d of %d programs (%.1f%%)\n", both, progs, progs ? 100.0 * both / progs : 0);
    printf("  stage hits (per program) by where the stage was found:");
    for (int o = 0; o < SHSRC_COUNT; o++) printf(" %s %d", origin_name[o], hit_by[o]);
    printf("\n");
    free(vs_all.k), free(vs_hit.k), free(fs_all.k), free(fs_hit.k), free(st), free(d);
}

int main(int argc, char **argv) {
    maxwell_glc_bypass = true;
    // the renderer's heap, as the pass sets it: in the GLSL of shaders that read memory (this host's address; the
    // device's differs, rt.h, so do two texts - the comparisons here are host against host)
    maxwell_gmem_base = HEAP_BASE, maxwell_gmem_size = HEAP_MAX;
    self_checks();
    if (argc < 3) {
        printf("self-checks: %s\n", failures ? "FAILED" : "passed");
        return failures != 0;
    }
    const char *glsl_dir = NULL, *warm = NULL, *pass_dir = NULL;
    char romfs[1024], nso[1024];
    snprintf(romfs, sizeof romfs, "%s", argv[1]), snprintf(nso, sizeof nso, "%s", argv[2]);
    if (!strcmp(argv[1], "--pass")) {
        pass_dir = argv[2];
        snprintf(romfs, sizeof romfs, "%s/romfs.bin", pass_dir), snprintf(nso, sizeof nso, "%s/exefs/main", pass_dir);
    }
    bool all = false;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--glsl") && i + 1 < argc) glsl_dir = argv[++i];
        else if (!strcmp(argv[i], "--all")) all = true;
        else warm = argv[i];
    }
    clock_t t0 = clock();
    ShStageSet s = {0};
    char why[256] = "";
    bool ok = shscan_romfs(&s, romfs, NULL, NULL, NULL, why, sizeof why);
    CHECK(ok);
    if (!ok) fprintf(stderr, "%s\n", why);
    int from_romfs = s.n;
    CHECK(shscan_nso(&s, nso));
    double scan_s = (double)(clock() - t0) / CLOCKS_PER_SEC;
    int nv = 0, nf = 0;
    size_t held = 0;  // (the stages' bytes the pass holds while it compiles)
    for (int i = 0; i < s.n; i++) nv += s.v[i].stage == STAGE_VERTEX, nf += s.v[i].stage == STAGE_FRAGMENT, held += s.v[i].len;
    printf("scan: %llu files, %.2f GB read, %llu archives (%llu distinct entries unpacked, %llu skipped), %llu containers, "
           "%llu blocks, %llu bad; %d distinct stages (%d vertex, %d fragment; %d from the RomFS, %d from main; %.1f MB) in %.1f s\n",
           (unsigned long long)s.files, s.bytes_read / 1e9, (unsigned long long)s.packs, (unsigned long long)s.pack_entries,
           (unsigned long long)s.entries_skipped, (unsigned long long)s.containers, (unsigned long long)s.blocks,
           (unsigned long long)s.bad, s.n, nv, nf, from_romfs, s.n - from_romfs, held / 1e6, scan_s);
    t0 = clock();
    Set made = {0};
    int texts = 0, failed = 0, keys_total = 0, by_keys[SHSCAN_MAX_KEYS + 1] = {0}, left_out = 0;
    size_t glsl_bytes = 0, bytes_by[SHSRC_COUNT] = {0};
    int stages_by[SHSRC_COUNT][2] = {{0}};
    for (int i = 0; i < s.n; i++) {
        const ShStage *g = &s.v[i];
        if (!all && !shscan_ahead(g)) { left_out++; continue; }
        ShaderKey base = shscan_base_key(g->stage), k[SHSCAN_MAX_KEYS];
        ShaderInfo *bi = maxwell_translate(g->bytes, g->len, g->stage, &base);
        if (!bi->msl) { failed++; maxwell_free(bi); continue; }
        int nk = shscan_keys(g->stage, bi, false, k);
        stages_by[g->origin][g->stage == STAGE_FRAGMENT]++;
        keys_total += nk, by_keys[nk]++;
        for (int j = 0; j < nk; j++) {
            ShaderInfo *ti = j == 0 ? bi : maxwell_translate(g->bytes, g->len, g->stage, &k[j]);
            if (ti->msl) {
                uint64_t key = text_key(ti->msl, g->stage);
                if (!set_has(&made, key) && glsl_dir) {
                    char p[512];
                    snprintf(p, sizeof p, "%s/%05zu_%d.%s", glsl_dir, made.n, g->origin, g->stage == STAGE_VERTEX ? "vert" : "frag");
                    FILE *f = fopen(p, "wb");
                    if (f) fputs(ti->msl, f), fclose(f);
                }
                if (!set_has(&made, key)) glsl_bytes += strlen(ti->msl), bytes_by[g->origin] += strlen(ti->msl);
                set_add(&made, key), set_add(&made_by[g->origin], key), texts++;
            } else failed++;
            if (ti != bi) maxwell_free(ti);
        }
        maxwell_free(bi);
    }
    printf("precompile texts%s: %zu distinct (%d keys, %d made, %d translations failed, %d stages left out), %.1f MB of "
           "GLSL; keys per stage:", all ? " (--all)" : "", made.n, keys_total, texts, failed, left_out, glsl_bytes / 1e6);
    for (int i = 1; i <= SHSCAN_MAX_KEYS; i++) if (by_keys[i]) printf(" %d:%d", i, by_keys[i]);
    printf(" (%.1f s)\n", (double)(clock() - t0) / CLOCKS_PER_SEC);
    for (int o = 0; o < SHSRC_COUNT; o++)
        printf("  %-18s %5d vertex, %5d fragment stages; %5zu texts, %6.1f MB of GLSL\n", origin_name[o], stages_by[o][0],
               stages_by[o][1], made_by[o].n, bytes_by[o] / 1e6);
    if (warm) against_warm_list(warm, &made);
    if (pass_dir && !all) pass_test(pass_dir, &made);
    shscan_free(&s);
    free(made.k);
    printf("%s\n", failures ? "FAILED" : "passed");
    return failures != 0;
}
