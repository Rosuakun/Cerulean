// Native replacement for the layer scan of the per-object draw function f_7000623750 (Pikachu 1.0.0 addresses).
// Research: work/scratch/gamethread/listseq/report.md (the function: item maintenance, the game's sort, then 16 layer
// passes over every item, each item re-tested with two virtual calls per pass; all items on layer 0, 2% of the
// iterations emit). Here the maintenance loop runs natively with every virtual call and release made by calling the
// game's own functions in the same order with the same arguments, the sort is the game's f_624c60, and the scan is one
// pass that classifies each item (type test, vtable[0x58], layer) followed by the layer loop 0..15 with the game's
// viewport logic and, per layer, the matching items in vector order, each emitted through the game's wrapper f_5e2fa0.
//
// `setprop debug.lgpe.natscan <mode>` (LARECOMP_NATSCAN on desktop), read at launch: 0 = the game's function;
// 1 / unset = native (default); 2 = check: the game's function runs and emits, its viewport and list calls are captured at the
// two wrappers, and the native result is computed afterwards without emitting and compared (call sequence, and the item
// vector the maintenance leaves); 3 = native with a self-check of the maintenance (the vector left before the sort
// against the live items in order, the vacated slots, the number of releases). A [natscan] line every 600 presents;
// the first 50 differences are logged. Pikachu 1.0.0 only (another build: the switch does nothing, said once). Works
// where the object hook is registered (cmdbuf.c: with frame interpolation or the 60 fps mode on).
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "../gamesetup.h"
#include "nvn.h"

void guest_call(Cpu *c, uint64_t addr);
int rt_game_build(void);
bool rt_game_build_full(void);
uint64_t rt_addr(uint64_t eevee);
void rt_call_original(Cpu *c, uint64_t addr);
void rt_register_fnhook(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));
uint64_t renderer_present_count(void);

#define GA(a) GUEST_ADDRESS(a##ull)
#define FN_SCAN GA(0x70006237b0)    // the function replaced (Eevee 1.0.0 addresses; Pikachu's in runtime/fnhook.c)
#define FN_SORT GA(0x7000624cc0)    // the game's sort of the item vector (begin, end)
#define FN_VPINIT GA(0x70005e16b0)  // fills a viewport struct (zeros, depth 0..1)
#define FN_VPSET GA(0x70005e30f0)   // SetViewports + SetScissors (ctx, first, count, struct)
#define FN_VPDEF GA(0x7000644c90)   // the default viewport of an object
#define FN_EMIT GA(0x70005e3000)    // CallCommands(ctx's command buffer, 1, rec's handle)
#define GOT_GUARD GA(0x70015fb4e8)  // -> guard of the static class descriptor below
#define GOT_DESC GA(0x70015fb4f0)   // -> the class descriptor the type test looks for
#define GOT_SLOT GA(0x70015fb430)   // -> int: the frame slot
// The functions above in the running build (rt_addr), looked up once per boot: the scan calls them for every item.
static struct { _Atomic int build; uint64_t scan, sort, vpinit, vpset, vpdef, emit; } g_fn = {-1};
static void resolve_fns(void) {
    int b = rt_game_build();
    if (atomic_load_explicit(&g_fn.build, memory_order_acquire) == b) return;
    g_fn.scan = rt_addr(FN_SCAN), g_fn.sort = rt_addr(FN_SORT), g_fn.vpinit = rt_addr(FN_VPINIT);
    g_fn.vpset = rt_addr(FN_VPSET), g_fn.vpdef = rt_addr(FN_VPDEF), g_fn.emit = rt_addr(FN_EMIT);
    atomic_store_explicit(&g_fn.build, b, memory_order_release);
}

volatile int g_natscan;  // the mode asked for at launch (0: off)

static inline uint64_t ld64(uint64_t a) { return *(const volatile uint64_t *)(uintptr_t)a; }
static inline uint32_t ld32(uint64_t a) { return *(const volatile uint32_t *)(uintptr_t)a; }
static inline uint8_t ld8(uint64_t a) { return *(const volatile uint8_t *)(uintptr_t)a; }
static inline void st64(uint64_t a, uint64_t v) { *(volatile uint64_t *)(uintptr_t)a = v; }
static inline void st32(uint64_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
static inline uint32_t ldar32(uint64_t a) { return __atomic_load_n((const uint32_t *)(uintptr_t)a, __ATOMIC_ACQUIRE); }
static inline float f32(uint64_t a) { uint32_t w = ld32(a); float f; memcpy(&f, &w, 4); return f; }
static inline uint64_t slot_now(void) { return (uint64_t)(int64_t)(int32_t)ld32(ld64(GOT_SLOT)); }

// ---- events (check mode): what the game's function did vs what the native code would do
// kind 1: viewport (a0 ctx, a1 first | count << 32, w the struct); 2: list call (a0 ctx, a1 rec). Native side also
// says where it came from (vector index, item, d, layer).
typedef struct { uint8_t kind; int32_t idx; uint32_t layer; uint64_t a0, a1, item, d; uint32_t w[6]; } NsEv;
typedef struct { NsEv *e; uint32_t n, cap; } NsEvs;
static void ev_push(NsEvs *s, const NsEv *e) {
    if (s->n == s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 256;
        NsEv *p = realloc(s->e, cap * sizeof *p);
        if (!p) return;
        s->e = p, s->cap = cap;
    }
    s->e[s->n++] = *e;
}

// Per-thread scratch (the 22 calls a frame run on two game threads)
typedef struct { uint64_t item, d; uint32_t layer; uint8_t ok; } NsItem;
static __thread NsItem *t_items;
static __thread uint32_t t_items_cap;
static __thread NsEvs t_cap, t_dry;  // captured from the game's function / computed natively
static __thread int t_capturing;
static __thread uint64_t *t_pre;
static __thread uint32_t t_pre_cap, t_releases;

static bool grow(void **p, uint32_t *cap, uint32_t n, size_t sz) {
    if (n <= *cap) return true;
    uint32_t c = *cap ? *cap : 256;
    while (c < n) c *= 2;
    void *q = realloc(*p, (size_t)c * sz);
    if (!q) return false;
    *p = q, *cap = c;
    return true;
}

// ---- counters
static _Atomic uint64_t n_calls, n_native, n_fallback, n_compared, n_diff, n_diff_seq, n_diff_vec, n_vp, n_upper, n_emits,
    n_erase, n_release, n_moved, n_self, n_self_diff;
static _Atomic int n_logged;
static bool log_ok(void) { return atomic_fetch_add(&n_logged, 1) < 50; }

// The type test of f_623750: vtable[0](d) gives a class descriptor; its parent chain (first word) is searched for
// the descriptor at GOT_DESC. (The descriptors' one-time init is checked before: see natscan_run.)
static bool isa(Cpu *c, uint64_t d) {
    c->x[0] = d;
    guest_call(c, ld64(ld64(d)));
    uint64_t want = ld64(GOT_DESC);
    for (uint64_t t = c->x[0]; t; t = ld64(t))
        if (t == want) return true;
    return false;
}

// Item maintenance, as guest 0x623778-0x6239f4: per item, the type test and (sort mode set) vtable[0x48](d-0x50,
// mode); live items (non-null, [item+0x54] != 0 read acquire) are compacted forward, a dead one is released
// (vtable[0x18] of item+0x48) when a live one is moved over it, the tail is released from the end back and the new end
// stored. Returns the new end.
static void touch(Cpu *c, uint64_t obj, uint64_t slotp) {  // the per-item part of both loops
    uint64_t item = ld64(slotp), d = ld64(item + 0x60);
    if (!d) return;
    if (!isa(c, d)) return;
    uint64_t o = d - 0x50;
    if (!o) return;
    uint32_t mode = ld32(obj + 0x1d8);
    if (!mode) return;
    c->x[0] = o, c->x[1] = mode;
    guest_call(c, ld64(ld64(o) + 0x48));
}
static void release(Cpu *c, uint64_t item) {
    t_releases++;
    c->x[0] = item + 0x48;
    guest_call(c, ld64(ld64(item + 0x48) + 0x18));
}
static uint64_t maintain(Cpu *c, uint64_t obj) {
    uint64_t x20 = ld64(obj + 0x188), x25 = ld64(obj + 0x190);
    if (x25 != x20) {
        for (;;) {  // loop 1: up to the first dead item
            if (!ld64(x20)) break;
            touch(c, obj, x20);
            uint64_t it = ld64(x20);
            if (!it || !ldar32(it + 0x54)) break;
            x20 += 8;
            if (x20 == x25) break;
        }
        if (x25 != x20) {
            for (uint64_t x26 = x20 + 8; x26 != x25; x26 += 8) {  // loop 2: the rest, compacted
                if (!ld64(x26)) continue;
                touch(c, obj, x26);
                uint64_t it = ld64(x26);
                if (!it || !ldar32(it + 0x54)) continue;
                uint64_t dead = ld64(x20);
                if (dead) { release(c, dead); st64(x20, 0); }
                uint64_t mv = ld64(x26);
                st64(x26, 0);
                st64(x20, mv);
                x20 += 8;
            }
        }
    }
    uint64_t x21 = ld64(obj + 0x190);
    if (x20 != x21) {  // erase [x20, end): released from the end back
        for (uint64_t x22 = x21; x22 != x20;) {
            x22 -= 8;
            uint64_t it = ld64(x22);
            if (it) { release(c, it); st64(x22, 0); }
        }
        st64(obj + 0x190, x20);
    }
    return x20;
}

// The classifying pass: per item, what the game's scan tests before the layer compare. The layer and the two flags
// are read later. (Read once per call where the game reads them once per layer pass: nothing the scan calls writes
// them - the list calls' command-memory callback, f_5e1c90 -> f_34be0, writes only the command-memory manager.)
static bool classify(Cpu *c, uint64_t b, uint32_t n) {
    if (!grow((void **)&t_items, &t_items_cap, n + 1, sizeof *t_items)) return false;
    for (uint32_t i = 0; i < n; i++) {
        NsItem *ni = &t_items[i];
        ni->ok = 0;
        uint64_t item = ld64(b + 8 * (uint64_t)i);
        ni->item = item, ni->d = 0;
        if (!item) continue;
        uint64_t d = ld64(item + 0x60);
        ni->d = d;
        if (!d || !isa(c, d)) continue;
        uint64_t o = d - 0x50;
        if (!o) continue;
        c->x[0] = o;
        guest_call(c, ld64(ld64(o) + 0x58));
        if (!(c->x[0] & 1)) continue;
        ni->layer = ld32(d + 0x58), ni->ok = 1;
    }
    return true;
}

// The scan. emit: call the game's functions (native mode); otherwise record what would be called into t_dry (check
// mode, after the game's function ran).
static void vp_call(Cpu *c, bool emit, uint64_t ctx, const uint32_t w4[4], uint32_t layer) {
    NsEv ev = {1, -1, layer, ctx, 0 | (1ull << 32), 0, 0, {w4[0], w4[1], w4[2], w4[3], 0, 0x3f800000u}};
    if (!emit) { ev_push(&t_dry, &ev); return; }
    atomic_fetch_add(&n_vp, 1);
    uint64_t sp = c->sp;
    c->sp = (sp - 0x40) & ~15ull;
    uint64_t s = c->sp;
    for (int i = 0; i < 0x30; i += 8) st64(s + i, 0);
    c->x[0] = s;
    guest_call(c, g_fn.vpinit);
    for (int i = 0; i < 4; i++) st32(s + 4 * i, w4[i]);
    c->x[24] = layer;
    c->x[0] = ctx, c->x[1] = 0, c->x[2] = 1, c->x[3] = s;
    guest_call(c, g_fn.vpset);
    c->sp = sp;
}
static bool scan(Cpu *c, uint64_t obj, bool emit) {
    uint64_t b = ld64(obj + 0x188), e = ld64(obj + 0x190);
    uint32_t n = e > b ? (uint32_t)((e - b) / 8) : 0;
    if (!classify(c, b, n)) return false;
    bool prev = false;
    for (uint32_t layer = 0; layer < 16; layer++) {
        uint64_t ent = ld64(obj + 0x68) + 16 * (uint64_t)layer;
        float w = f32(ent + 0x278), h = f32(ent + 0x27c);
        if (w > 0 && h > 0) {
            uint64_t base = ld64(ld64(obj + 0x60) + 0x58), slot = slot_now();
            uint32_t w4[4] = {ld32(ent + 0x270), ld32(ent + 0x274), ld32(ent + 0x278), ld32(ent + 0x27c)};
            vp_call(c, emit, base + slot * 0x168, w4, layer);
            prev = true;
        } else if (prev) {
            uint64_t p60 = ld64(obj + 0x60);
            c->x[0] = obj;
            guest_call(c, g_fn.vpdef);
            uint64_t p = c->x[0], base = ld64(p60 + 0x58), slot = slot_now();
            uint32_t w4[4] = {ld32(p), ld32(p + 4), ld32(p + 8), ld32(p + 12)};
            vp_call(c, emit, base + slot * 0x168, w4, layer);
            prev = false;
        }
        uint64_t b2 = ld64(obj + 0x188), e2 = ld64(obj + 0x190);
        if (b2 != b || e2 != e) {  // (the game re-reads the vector every layer: so do we; not seen to happen)
            atomic_fetch_add(&n_moved, 1);
            b = b2, e = e2, n = e > b ? (uint32_t)((e - b) / 8) : 0;
            if (!classify(c, b, n)) return false;
        }
        for (uint32_t i = 0; i < n; i++) {
            const NsItem *ni = &t_items[i];
            if (!ni->ok || ni->layer != layer) continue;
            uint64_t m = ld64(ni->d + 0x10);
            if (!ld8(m + 0x108) || !ld8(m + 0x109)) continue;
            uint64_t ctx = ld64(ld64(obj + 0x60) + 0x58), slot = slot_now(), rec = ld64(m + 0x58);
            NsEv ev = {2, (int32_t)i, layer, ctx + slot * 0x168, rec + slot * 0x168, ni->item, ni->d, {0}};
            if (!emit) { ev_push(&t_dry, &ev); continue; }
            atomic_fetch_add(&n_emits, 1);
            if (layer) atomic_fetch_add(&n_upper, 1);
            c->x[24] = layer, c->x[26] = b + 8 * (uint64_t)i;  // (as the game's registers: listseq.c reads them)
            c->x[0] = ev.a0, c->x[1] = ev.a1;
            guest_call(c, g_fn.emit);
        }
    }
    return true;
}

// ---- check mode: the game's own calls, captured at the two wrappers' entries
static int cap_hook(Cpu *c, uint64_t addr) {
    if (!t_capturing) return 0;
    NsEv ev = {0};
    if (addr == g_fn.emit) ev.kind = 2, ev.a0 = c->x[0], ev.a1 = c->x[1], ev.layer = (uint32_t)c->x[24];
    else {
        ev.kind = 1, ev.a0 = c->x[0], ev.a1 = (uint32_t)c->x[1] | ((uint64_t)(uint32_t)c->x[2] << 32);
        for (int i = 0; i < 6; i++) ev.w[i] = ld32(c->x[3] + 4 * (uint64_t)i);
        atomic_fetch_add(&n_vp, 1);
    }
    if (ev.kind == 2) {
        atomic_fetch_add(&n_emits, 1);
        if (ev.layer) atomic_fetch_add(&n_upper, 1);
    }
    ev_push(&t_cap, &ev);
    return 0;  // (the function runs as usual)
}

static void log_ev(const char *who, const NsEv *e) {
    LOG(" | %s kind %u ctx %llx a1 %llx", who, e->kind, (unsigned long long)e->a0, (unsigned long long)e->a1);
    if (e->kind == 1) LOG(" vp %x %x %x %x %x %x", e->w[0], e->w[1], e->w[2], e->w[3], e->w[4], e->w[5]);
    if (e->kind == 2 && e->item) {  // (native side: where it came from, and the item's state now)
        uint64_t m = e->d ? ld64(e->d + 0x10) : 0;
        LOG(" idx %d item %llx d %llx layer %u; now: live %u flags %u %u layer %u", e->idx, (unsigned long long)e->item,
            (unsigned long long)e->d, e->layer, ldar32(e->item + 0x54), m ? ld8(m + 0x108) : 0, m ? ld8(m + 0x109) : 0,
            e->d ? ld32(e->d + 0x58) : 0);
    }
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

// The live items of the vector, in order (what the maintenance keeps): into t_pre. Returns their count, or -1.
static int64_t live_items(uint64_t obj, uint32_t *nonnull_dropped) {
    uint64_t b = ld64(obj + 0x188), e = ld64(obj + 0x190);
    uint32_t n = e > b ? (uint32_t)((e - b) / 8) : 0, kept = 0, dropped = 0;
    if (!grow((void **)&t_pre, &t_pre_cap, n + 1, 8)) return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t it = ld64(b + 8 * (uint64_t)i);
        if (it && ldar32(it + 0x54)) t_pre[kept++] = it;
        else if (it) dropped++;
    }
    if (nonnull_dropped) *nonnull_dropped = dropped;
    return kept;
}

static void check(Cpu *c, uint64_t addr) {
    uint64_t obj = c->x[0], b0 = ld64(obj + 0x188), e0 = ld64(obj + 0x190);
    uint32_t n0 = e0 > b0 ? (uint32_t)((e0 - b0) / 8) : 0;
    bool sorted = ld32(obj + 0x1d8) != 0;
    int64_t kept = live_items(obj, NULL);
    t_cap.n = 0, t_capturing = 1;
    rt_call_original(c, addr);
    t_capturing = 0;
    uint64_t save[32];
    memcpy(save, c->x, sizeof save);
    t_dry.n = 0;
    bool ok = scan(c, obj, false);
    memcpy(c->x, save, sizeof save);
    atomic_fetch_add(&n_compared, 1);
    bool diff = false;
    if (!ok) { diff = true; if (log_ok()) LOG("[natscan] obj %llx: no memory for the dry scan\n", (unsigned long long)obj); }
    else {
        uint32_t m = t_cap.n < t_dry.n ? t_cap.n : t_dry.n, at = m;
        for (uint32_t i = 0; i < m; i++) {
            const NsEv *a = &t_cap.e[i], *b = &t_dry.e[i];
            if (a->kind != b->kind || a->a0 != b->a0 || a->a1 != b->a1 || memcmp(a->w, b->w, sizeof a->w)) { at = i; break; }
        }
        if (at < m || t_cap.n != t_dry.n) {
            diff = true;
            atomic_fetch_add(&n_diff_seq, 1);
            if (log_ok()) {
                LOG("[natscan] difference (calls) f%llu obj %llx: game %u calls, native %u; first at %u",
                    (unsigned long long)renderer_present_count(), (unsigned long long)obj, t_cap.n, t_dry.n, at);
                if (at < t_cap.n) log_ev("game", &t_cap.e[at]);
                if (at < t_dry.n) log_ev("native", &t_dry.e[at]);
                LOG("\n");
            }
        }
    }
    uint64_t b1 = ld64(obj + 0x188), e1 = ld64(obj + 0x190);
    uint32_t n1 = e1 > b1 ? (uint32_t)((e1 - b1) / 8) : 0;
    if (n1 != n0) atomic_fetch_add(&n_erase, 1);
    if (kept >= 0) {  // the vector the game's maintenance + sort left vs the live items before (as sets when sorted)
        bool same = b1 == b0 && n1 == (uint64_t)kept;
        if (same && n1) {
            uint64_t *post = malloc((size_t)n1 * 8);
            if (post) {
                for (uint32_t i = 0; i < n1; i++) post[i] = ld64(b1 + 8 * (uint64_t)i);
                if (sorted) qsort(post, n1, 8, cmp_u64), qsort(t_pre, (size_t)kept, 8, cmp_u64);
                same = !memcmp(post, t_pre, (size_t)n1 * 8);
                free(post);
            }
        }
        for (uint32_t i = n1; same && i < n0; i++) same = !ld64(b0 + 8 * (uint64_t)i);  // (vacated slots zeroed)
        if (!same) {
            diff = true;
            atomic_fetch_add(&n_diff_vec, 1);
            if (log_ok())
                LOG("[natscan] difference (item vector) f%llu obj %llx: before %u items, %lld live; after %u (begin %s)%s\n",
                    (unsigned long long)renderer_present_count(), (unsigned long long)obj, n0, (long long)kept, n1,
                    b1 == b0 ? "same" : "moved", sorted ? ", sorted: compared as sets" : "");
        }
    }
    if (diff) atomic_fetch_add(&n_diff, 1);
}

// Native, with the mode-3 self-check of the maintenance around it
static void native(Cpu *c) {
    uint64_t obj = c->x[0], save[11];
    memcpy(save, &c->x[19], sizeof save);  // x19..x29: the game's function leaves them as it found them
    uint64_t b0 = ld64(obj + 0x188), e0 = ld64(obj + 0x190);
    uint32_t dropped = 0;
    int64_t kept = g_natscan == 3 ? live_items(obj, &dropped) : -1;
    t_releases = 0;
    uint64_t end = maintain(c, obj);
    if (t_releases) atomic_fetch_add(&n_release, t_releases);
    if (end != e0) atomic_fetch_add(&n_erase, 1);
    if (kept >= 0) {  // the vector before the sort: the live items in order, vacated slots zero, one release per dropped
        uint32_t n1 = end > b0 ? (uint32_t)((end - b0) / 8) : 0, n0 = e0 > b0 ? (uint32_t)((e0 - b0) / 8) : 0;
        bool same = ld64(obj + 0x188) == b0 && ld64(obj + 0x190) == end && n1 == (uint64_t)kept && t_releases == dropped;
        for (uint32_t i = 0; same && i < n1; i++) same = ld64(b0 + 8 * (uint64_t)i) == t_pre[i];
        for (uint32_t i = n1; same && i < n0; i++) same = !ld64(b0 + 8 * (uint64_t)i);
        atomic_fetch_add(&n_self, 1);
        if (!same) {
            atomic_fetch_add(&n_self_diff, 1);
            if (log_ok())
                LOG("[natscan] self-check (maintenance) f%llu obj %llx: before %u items, %lld live, %u dropped; after %u, "
                    "releases %u\n", (unsigned long long)renderer_present_count(), (unsigned long long)obj, n0, (long long)kept,
                    dropped, n1, t_releases);
        }
    }
    if (ld32(obj + 0x1d8)) { c->x[0] = ld64(obj + 0x188), c->x[1] = end; guest_call(c, g_fn.sort); }
    bool ok = scan(c, obj, true);
    memcpy(&c->x[19], save, sizeof save);
    if (ok) atomic_fetch_add(&n_native, 1);
    else if (log_ok()) LOG("[natscan] obj %llx: no memory for the scan (some list calls not made)\n", (unsigned long long)obj);
}

static void register_once(void) {
    if (g_natscan == 2) {  // check mode: the game's calls to the two wrappers are captured
        rt_register_fnhook(FN_EMIT, cap_hook);
        rt_register_fnhook(FN_VPSET, cap_hook);
    }
    LOG("[natscan] mode %d (%s)\n", g_natscan, g_natscan == 1 ? "native" : g_natscan == 2 ? "check" : "native, maintenance self-checked");
}

// From the object hook (cmdbuf.c obj_hook), only while g_natscan: 1 = handled (the game's function ran or was
// replaced), 0 = run the game's function as usual.
int natscan_run(Cpu *c, uint64_t addr) {
    if (!rt_game_build_full()) {  // (per call: the build is set again at every boot)
        static atomic_int said;
        if (!atomic_exchange(&said, 1)) LOG("[natscan] mode %d asked for, but the running build is not Eevee or Pikachu 1.0.0: off\n", g_natscan);
        return 0;
    }
    resolve_fns();
    if (addr != g_fn.scan) return 0;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, register_once);
    atomic_fetch_add(&n_calls, 1);
    if (g_natscan == 2) { check(c, addr); return 1; }
    // native: the type descriptors' one-time init happens inside the game's function: until it has, the game's own
    if (!(ld8(ld64(GOT_GUARD)) & 1)) { atomic_fetch_add(&n_fallback, 1); return 0; }
    native(c);
    return 1;
}

// Once per present (listseq.c listseq_frame).
void natscan_frame(void) {
    static uint32_t since;
    if (!g_natscan || ++since < 600) return;
    since = 0;
    LOG("[natscan] mode %d: calls %llu, native %llu, fallback to the game's %llu, compared %llu, different %llu (calls %llu, "
        "item vector %llu); list calls %llu (layers 1-15: %llu), viewport calls %llu, calls that erased %llu, releases %llu, "
        "vector moved in a scan %llu, self-checked %llu (different %llu)\n",
        g_natscan, (unsigned long long)n_calls, (unsigned long long)n_native, (unsigned long long)n_fallback,
        (unsigned long long)n_compared, (unsigned long long)n_diff, (unsigned long long)n_diff_seq, (unsigned long long)n_diff_vec,
        (unsigned long long)n_emits, (unsigned long long)n_upper, (unsigned long long)n_vp, (unsigned long long)n_erase,
        (unsigned long long)n_release, (unsigned long long)n_moved, (unsigned long long)n_self, (unsigned long long)n_self_diff);
}

__attribute__((constructor)) static void natscan_init(void) {
    char v[92] = "";
#ifdef __ANDROID__
    __system_property_get("debug.lgpe.natscan", v);
#else
    const char *e = getenv("LARECOMP_NATSCAN");
    if (e) snprintf(v, sizeof v, "%s", e);
#endif
    int m = v[0] ? atoi(v) : 1;  // unset: native (the default since 2026-11-25); 0 = the game's function
    g_natscan = m >= 1 && m <= 3 ? m : 0;
}
