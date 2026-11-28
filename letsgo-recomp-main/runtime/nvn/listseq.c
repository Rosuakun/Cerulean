// Research (docs/native-vulkan-plan.md, Stage 0): does what an object-draw function emits repeat from frame to frame?
// `setprop debug.lgpe.listseq 1` (LARECOMP_LISTSEQ=1 on desktop): while the object hook (cmdbuf.c obj_hook: f_7000623750
// and f_7000641130 on Pikachu 1.0.0) runs the game's function, every NVN call it makes is noted (name, layer = guest x24,
// item = guest x26, an iterator into the object's item vector [x0+0x188]: index and item pointer; CallCommands' handles,
// viewport / scissor / depth-range values; other calls by name only). Command-memory management (AddCommandMemory /
// AddControlMemory: the game's out-of-memory callback while the list calls are recorded) is counted, not compared.
// At the function's return the sequence is compared with the same object's previous sequence for the same frame slot
// (exact: handles included) and with its immediately previous call (handles left out: item pointer and layer stand for
// them; the sort reorders the vector, so the index is no identity). Also per call: items, whether the item vector
// (pointers, in order) is as in the previous call, the 16 entries' viewports, items and list calls by layer, NVN calls
// other than list calls by name, and the targets of the per-item virtual calls (vtable[0] of d = [item+0x60],
// vtable[0x58] and [0x48] of d-0x50, the release vtable[0x18] of item+0x48).
// A [listseq] line every LISTSEQ_REPORT presents; listseq.txt at switch-off. Observation only: reads guest memory and
// the CPU state, writes nothing the game or the renderer sees. Off: one test of a global per NVN call (nvn.h).
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "nvn.h"

#define LISTSEQ_REPORT 600
#define LS_MAXSEQ 1024    // NVN calls noted per call of the function
#define LS_OBJS (1u << 12)
#define LS_TARGETS 256
#define LS_DUMPS 48       // differing pairs written to listseq.txt
#define SCAN_FN GUEST_ADDRESS(0x70006237b0ull)  // (Eevee 1.0.0; Pikachu 0x7000623750: compared through rt_addr)
#define FRAME_SLOT GUEST_ADDRESS(0x70015fb430ull)  // -> int: the frame slot the per-slot lists are indexed by (both builds)
uint64_t rt_addr(uint64_t eevee);  // runtime/fnhook.c
static bool is_scan_fn(uint64_t fn) { return fn && fn == rt_addr(SCAN_FN); }

volatile int g_listseq;
typedef struct { const char *name; int16_t layer, item; uint32_t n; uint64_t id, v[4]; } LsEnt;  // id: the item ([x26]); v: handles / values
typedef struct { LsEnt *e; uint32_t n, cap; } LsSeq;
enum { K_SAME, K_LEN, K_ORDER, K_VIEWPORT, K_HANDLES, K_OTHER, K_NONE, K_KINDS };
static const char *k_names[K_KINDS] = {"identical", "length (items added/removed)", "order", "viewport values", "handles only",
                                       "other", "no earlier call"};
typedef struct {
    uint64_t fn, obj, calls, nvn, items_min, items_max, active_mask, active_changes, first_frame, last_frame;
    uint64_t vec_hash, vec_same, vec_cmp;  // the item vector (pointers, in order) at return vs the previous call's
    uint32_t frames_seen, last_frame_counted;
    uint64_t slot_kind[K_KINDS], prev_kind[K_KINDS];
    LsSeq slot_seq[4], prev_seq;
    float vp[16][4];  // last entry sizes ([obj+0x68] + i*16 + 0x270: int x, int y, float w, float h)
} LsObj;
static LsObj *objs;
static uint32_t nobjs, dropped_objs;
static struct { uint64_t t0, t58, t48, t18, n; } targets[LS_TARGETS];  // + vtable[0x48] of d-0x50, vtable[0x18] of item+0x48
static struct { const char *name; uint64_t n; } others[32];  // f_623750: NVN calls other than list calls, by name
static uint32_t nothers;
static uint32_t ntargets;
static uint64_t layer_items[17], layer_calls[17];  // f_623750: items by [drawable+0x58] (16: other), list calls by layer
static uint64_t frame, win_calls, win_nvn, win_slot_same, win_slot_cmp, win_prev_same, win_prev_cmp, win_listcalls, win_scan;
static uint32_t ndumps;
static FILE *dumpf;  // pairs are written while running (closed at switch-off)
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static __thread int t_depth;
static __thread uint64_t t_fn, t_obj, t_slot;
static __thread LsSeq t_seq;
static __thread int t_full;
static __thread uint32_t t_mem;  // command-memory management calls in this call
static uint64_t win_other_calls, win_mem, win_vec_same, win_vec_cmp;

static bool in_guest(uint64_t a) { return a >= GUEST_LO && a + 8 <= GUEST_HI; }
static uint64_t rd64(uint64_t a) { return in_guest(a) ? *(const uint64_t *)(uintptr_t)a : 0; }
static uint32_t rd32(uint64_t a) { return in_guest(a) ? *(const uint32_t *)(uintptr_t)a : 0; }

static void seq_push(LsSeq *s, const LsEnt *e) {
    if (s->n == s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 64;
        LsEnt *n = realloc(s->e, cap * sizeof *n);
        if (!n) return;
        s->e = n, s->cap = cap;
    }
    s->e[s->n++] = *e;
}
static void seq_copy(LsSeq *d, const LsSeq *s) {
    d->n = 0;
    for (uint32_t i = 0; i < s->n; i++) seq_push(d, &s->e[i]);
}
static bool is_vp(const LsEnt *e) { return strstr(e->name, "Viewport") || strstr(e->name, "Scissor") || strstr(e->name, "DepthRange"); }
static bool is_call(const LsEnt *e) { return !strcmp(e->name, "nvnCommandBufferCallCommands"); }
// handles: compare the handle values too (same slot); without: the item (pointer) and layer stand for them (previous call)
static bool ent_eq(const LsEnt *a, const LsEnt *b, bool handles) {
    if (a->name != b->name && strcmp(a->name, b->name)) return false;
    if (a->layer != b->layer || a->id != b->id || a->n != b->n) return false;
    if (is_call(a)) return !handles || !memcmp(a->v, b->v, sizeof a->v);
    return !memcmp(a->v, b->v, sizeof a->v);
}
static int classify(const LsSeq *p, const LsSeq *q, bool handles) {
    if (p->n != q->n) return K_LEN;
    bool same = true, keys = true, vp_only = true, handles_only = true;
    for (uint32_t i = 0; i < p->n; i++) {
        const LsEnt *a = &p->e[i], *b = &q->e[i];
        if (ent_eq(a, b, handles)) continue;
        same = false;
        bool keyeq = (a->name == b->name || !strcmp(a->name, b->name)) && a->layer == b->layer && a->id == b->id && a->n == b->n;
        if (!keyeq) keys = false, vp_only = false, handles_only = false;
        else if (is_vp(a)) handles_only = false;
        else if (is_call(a)) vp_only = false;
        else vp_only = false, handles_only = false;
    }
    if (same) return K_SAME;
    if (!keys) {  // same calls in another order? (multiset of (name, layer, item))
        uint32_t used_n = p->n;
        bool *used = calloc(used_n ? used_n : 1, 1), perm = used != NULL;
        for (uint32_t i = 0; perm && i < q->n; i++) {
            bool found = false;
            for (uint32_t j = 0; j < p->n && !found; j++)
                if (!used[j] && p->e[j].layer == q->e[i].layer && p->e[j].id == q->e[i].id && !strcmp(p->e[j].name, q->e[i].name))
                    used[j] = found = true;
            if (!found) perm = false;
        }
        free(used);
        return perm ? K_ORDER : K_OTHER;
    }
    return vp_only ? K_VIEWPORT : handles_only ? K_HANDLES : K_OTHER;
}
static void dump_ent(FILE *f, const char *tag, const LsEnt *e) {
    fprintf(f, "    %s %s L%d I%d item %llx n%u %llx %llx %llx %llx\n", tag, e->name + (strncmp(e->name, "nvnCommandBuffer", 16) ? 0 : 16),
            e->layer, e->item, (unsigned long long)e->id, e->n, (unsigned long long)e->v[0], (unsigned long long)e->v[1],
            (unsigned long long)e->v[2], (unsigned long long)e->v[3]);
}
// What differs: same length, the positions that differ; otherwise the calls (by name, layer, item) on one side only.
static void dump_diff(FILE *f, const char *what, const LsSeq *p, const LsSeq *q, bool handles) {
    fprintf(f, "  %s: %u -> %u calls\n", what, p->n, q->n);
    int shown = 0;
    if (p->n == q->n) {
        uint32_t nd = 0;
        for (uint32_t i = 0; i < p->n; i++)
            if (!ent_eq(&p->e[i], &q->e[i], handles)) {
                nd++;
                if (shown < 8) { fprintf(f, "   at %u:\n", i); dump_ent(f, "was", &p->e[i]); dump_ent(f, "now", &q->e[i]); shown++; }
            }
        fprintf(f, "   %u positions differ\n", nd);
        return;
    }
    for (int side = 0; side < 2; side++) {
        const LsSeq *a = side ? q : p, *b = side ? p : q;
        uint32_t only = 0;
        for (uint32_t i = 0; i < a->n; i++) {
            bool found = false;
            for (uint32_t j = 0; j < b->n && !found; j++)
                found = a->e[i].id == b->e[j].id && a->e[i].layer == b->e[j].layer && !strcmp(a->e[i].name, b->e[j].name);
            if (!found) {
                only++;
                if (shown < 12) dump_ent(f, side ? "added" : "gone", &a->e[i]), shown++;
            }
        }
        fprintf(f, "   %u %s\n", only, side ? "added" : "gone");
    }
}

// The hooked function starts: x0 = the object.
void listseq_begin(uint64_t fn, Cpu *c) {
    if (t_depth++) return;  // (outer call only)
    t_fn = fn, t_obj = c->x[0], t_seq.n = 0, t_full = 0, t_mem = 0;
    t_slot = is_scan_fn(fn) ? rd32(rd64(FRAME_SLOT)) : 0;
}

// Every NVN entry while g_listseq (nvn.h): noted when this thread is inside a hooked call.
void listseq_note(const char *name, Cpu *c) {
    if (!t_depth) return;
    if (strstr(name, "CommandMemory") || strstr(name, "ControlMemory")) { t_mem++; return; }
    if (t_seq.n >= LS_MAXSEQ) { t_full = 1; return; }
    LsEnt e = {name, (int16_t)c->x[24], -1, 0, 0, {0}};
    uint64_t begin = rd64(t_obj + 0x188), it = c->x[26];
    if (is_scan_fn(t_fn) && it >= begin && it < begin + 8 * 4096 && !((it - begin) & 7)) e.item = (int16_t)((it - begin) / 8), e.id = rd64(it);
    if (!strcmp(name, "nvnCommandBufferCallCommands")) {
        e.n = (uint32_t)c->x[1];
        for (uint32_t i = 0; i < e.n && i < 4; i++) e.v[i] = rd64(c->x[2] + 8 * i);
    } else if (is_vp(&e)) {
        e.n = (uint32_t)c->x[2];  // (first = x1, count = x2, values at x3: 16 bytes each, 8 for depth ranges)
        uint64_t p = c->x[3];
        e.v[0] = c->x[1], e.v[1] = rd64(p), e.v[2] = rd64(p + 8), e.v[3] = e.n > 1 ? rd64(p + 16) : 0;
    }  // (anything else: the name only)
    seq_push(&t_seq, &e);
}

// The hooked function returned.
void listseq_end(Cpu *c) {
    (void)c;
    if (--t_depth) return;
    uint64_t obj = t_obj, fn = t_fn;
    uint64_t b = rd64(obj + 0x188), e = rd64(obj + 0x190);
    uint64_t items = is_scan_fn(fn) && e >= b && e - b < 8 * 65536 ? (e - b) / 8 : 0;  // (the vector is f_623750's)
    pthread_mutex_lock(&lock);
    if (!objs) goto out;
    LsObj *o = NULL;
    for (uint32_t i = (uint32_t)(((obj >> 4) ^ fn) * 0x9E3779B1u) & (LS_OBJS - 1), k = 0; k < 256; i = (i + 1) & (LS_OBJS - 1), k++) {
        LsObj *x = &objs[i];
        if (!x->obj) {
            if (nobjs >= LS_OBJS * 3 / 4) break;
            x->obj = obj, x->fn = fn, x->items_min = ~0ull, x->first_frame = frame, nobjs++;
            o = x;
            break;
        }
        if (x->obj == obj && x->fn == fn) { o = x; break; }
    }
    if (!o) { dropped_objs++; goto out; }
    o->calls++, o->nvn += t_seq.n, o->last_frame = frame;
    if (o->last_frame_counted != (uint32_t)frame + 1) o->frames_seen++, o->last_frame_counted = (uint32_t)frame + 1;
    if (items < o->items_min) o->items_min = items;
    if (items > o->items_max) o->items_max = items;
    bool vec_now_same = false;
    if (!is_scan_fn(fn)) win_other_calls++;
    if (is_scan_fn(fn)) {
        win_calls++, win_nvn += t_seq.n, win_mem += t_mem;
        for (uint32_t i = 0; i < t_seq.n; i++)
            if (is_call(&t_seq.e[i])) win_listcalls++, layer_calls[(uint16_t)t_seq.e[i].layer < 16 ? t_seq.e[i].layer : 16]++;
            else {
                uint32_t k = 0;
                while (k < nothers && strcmp(others[k].name, t_seq.e[i].name)) k++;
                if (k == nothers && nothers < 32) others[nothers++].name = t_seq.e[i].name;
                if (k < nothers) others[k].n++;
            }
        win_scan += 16 * items;  // the 16 entries and the per-item virtual call targets
        uint64_t base = rd64(obj + 0x68), mask = 0;
        for (int i = 0; i < 16 && base; i++) {
            uint64_t ent = base + 16 * (uint64_t)i + 0x270;
            float vp[4];
            uint32_t w[4] = {rd32(ent), rd32(ent + 4), rd32(ent + 8), rd32(ent + 12)};
            memcpy(vp, w, sizeof vp);
            if (vp[2] > 0 && vp[3] > 0) mask |= 1ull << i;
            memcpy(o->vp[i], vp, sizeof vp);
        }
        if (o->calls > 1 && mask != o->active_mask) o->active_changes++;
        uint64_t h = 1469598103934665603ull;
        for (uint64_t i = 0; i < items; i++) h = (h ^ rd64(b + 8 * i)) * 1099511628211ull;
        vec_now_same = o->calls > 1 && h == o->vec_hash;
        if (o->calls > 1) o->vec_cmp++, o->vec_same += h == o->vec_hash, win_vec_cmp++, win_vec_same += h == o->vec_hash;
        o->vec_hash = h;
        o->active_mask = mask;
        for (uint64_t i = 0; i < items && i < 4096; i++) {
            uint64_t it = rd64(b + 8 * i), d = it ? rd64(it + 0x60) : 0;
            if (!d) continue;
            uint32_t lay = rd32(d + 0x58);
            layer_items[lay < 16 ? lay : 16]++;
            uint64_t t0 = rd64(rd64(d)), t58 = rd64(rd64(d - 0x50) + 0x58), t48 = rd64(rd64(d - 0x50) + 0x48),
                     t18 = rd64(rd64(it + 0x48) + 0x18);
            uint32_t k = 0;
            while (k < ntargets && !(targets[k].t0 == t0 && targets[k].t58 == t58 && targets[k].t48 == t48 && targets[k].t18 == t18)) k++;
            if (k == ntargets && ntargets < LS_TARGETS)
                targets[ntargets].t0 = t0, targets[ntargets].t58 = t58, targets[ntargets].t48 = t48, targets[ntargets].t18 = t18, ntargets++;
            if (k < ntargets) targets[k].n++;
        }
    }
    {   // the same object's previous sequence for this slot (exact), and its previous call (handles left out)
        LsSeq *ss = &o->slot_seq[t_slot & 3];
        int ks = !ss->e ? K_NONE : t_full ? K_OTHER : classify(ss, &t_seq, true);  // (ss->e NULL: no earlier call in this slot)
        int kp = o->calls <= 1 ? K_NONE : t_full ? K_OTHER : classify(&o->prev_seq, &t_seq, false);
        o->slot_kind[ks]++, o->prev_kind[kp]++;
        if (is_scan_fn(fn) && ks != K_NONE) win_slot_cmp++, win_slot_same += ks == K_SAME;
        if (is_scan_fn(fn) && kp != K_NONE) win_prev_cmp++, win_prev_same += kp == K_SAME;
        if (dumpf && is_scan_fn(fn) && ndumps < LS_DUMPS && ((ks != K_SAME && ks != K_NONE) || (kp != K_SAME && kp != K_NONE))) {
            ndumps++;
            fprintf(dumpf, "## frame %llu fn %llx obj %llx slot %llu items %llu: vs same slot: %s, vs previous call: %s; item vector (pointers, in order) %s\n",
                    (unsigned long long)frame, (unsigned long long)fn, (unsigned long long)obj, (unsigned long long)t_slot,
                    (unsigned long long)items, k_names[ks], k_names[kp], o->vec_cmp ? (vec_now_same ? "as before" : "changed") : "-");
            if (ks != K_NONE && ks != K_SAME) dump_diff(dumpf, "vs same slot", ss, &t_seq, true);
            if (kp != K_NONE && kp != K_SAME) dump_diff(dumpf, "vs previous call", &o->prev_seq, &t_seq, false);
        }
        seq_copy(ss, &t_seq);
        if (!ss->e) ss->e = malloc(sizeof(LsEnt)), ss->cap = 1;  // (an empty sequence still marks "seen")
        seq_copy(&o->prev_seq, &t_seq);
    }
out:
    pthread_mutex_unlock(&lock);
}

static void report(uint32_t frames) {
    double n = frames ? frames : 1;
    LOG("[listseq] %u frames; f_623750 per frame: calls %.1f, NVN calls %.1f, list calls %.1f (of %.0f scan iterations), "
        "command-memory calls %.2f; identical: vs same slot %.1f%% of %.1f, vs previous call (no handles) %.1f%% of %.1f; "
        "item vectors as in the previous call %.1f%% of %.1f; other hooked calls %.1f; objects %u\n",
        frames, win_calls / n, win_nvn / n, win_listcalls / n, win_scan / n, win_mem / n,
        win_slot_cmp ? win_slot_same * 100.0 / win_slot_cmp : 0, win_slot_cmp / n,
        win_prev_cmp ? win_prev_same * 100.0 / win_prev_cmp : 0, win_prev_cmp / n,
        win_vec_cmp ? win_vec_same * 100.0 / win_vec_cmp : 0, win_vec_cmp / n, win_other_calls / n, nobjs);
    win_other_calls = win_mem = win_vec_same = win_vec_cmp = 0;
    win_calls = win_nvn = win_slot_same = win_slot_cmp = win_prev_same = win_prev_cmp = win_listcalls = win_scan = 0;
}

static void dump(void) {
    FILE *f = fopen("listseq.txt", "w");
    if (f) {
        fprintf(f, "# frames %llu objects %u (dropped %u)\n# per object: fn obj calls frames_seen nvn_calls items_min items_max "
                   "active_mask active_changes | vs same slot: identical length order viewport handles other none | vs previous call: same "
                   "| item vector as in the previous call: same compared | entries (x y w h, as floats) of the active ones\n", (unsigned long long)frame, nobjs, dropped_objs);
        for (uint32_t i = 0; i < LS_OBJS; i++) {
            LsObj *o = &objs[i];
            if (!o->obj) continue;
            fprintf(f, "%llx %llx %llu %u %llu %llu %llu %llx %llu |", (unsigned long long)o->fn, (unsigned long long)o->obj,
                    (unsigned long long)o->calls, o->frames_seen, (unsigned long long)o->nvn, (unsigned long long)o->items_min,
                    (unsigned long long)o->items_max, (unsigned long long)o->active_mask, (unsigned long long)o->active_changes);
            for (int k = 0; k < K_KINDS; k++) fprintf(f, " %llu", (unsigned long long)o->slot_kind[k]);
            fprintf(f, " |");
            for (int k = 0; k < K_KINDS; k++) fprintf(f, " %llu", (unsigned long long)o->prev_kind[k]);
            fprintf(f, " |");
            fprintf(f, " %llu %llu |", (unsigned long long)o->vec_same, (unsigned long long)o->vec_cmp);
            for (int k = 0; k < 16; k++)
                if (o->active_mask >> k & 1) fprintf(f, " %d:%g,%g,%gx%g", k, o->vp[k][0], o->vp[k][1], o->vp[k][2], o->vp[k][3]);
            fputc('\n', f);
        }
        fprintf(f, "# per-item virtual call targets (guest addresses): vtable[0] of d = [item+0x60], vtable[0x58] of d-0x50, "
                   "vtable[0x48] of d-0x50, vtable[0x18] of item+0x48, items seen\n");
        for (uint32_t k = 0; k < ntargets; k++)
            fprintf(f, "target %llx %llx %llx %llx %llu\n", (unsigned long long)targets[k].t0, (unsigned long long)targets[k].t58,
                    (unsigned long long)targets[k].t48, (unsigned long long)targets[k].t18, (unsigned long long)targets[k].n);
        fprintf(f, "# f_623750: NVN calls other than list calls (command-memory calls not included), by name\n");
        for (uint32_t k = 0; k < nothers; k++) fprintf(f, "other %s %llu\n", others[k].name, (unsigned long long)others[k].n);
        fprintf(f, "# f_623750 per layer 0..15, other: items whose drawable's [+0x58] is that layer | list calls made on that layer\n");
        for (int k = 0; k < 17; k++) fprintf(f, "layer %d %llu %llu\n", k, (unsigned long long)layer_items[k], (unsigned long long)layer_calls[k]);
        fclose(f);
    }
    LOG("[listseq] listseq.txt: %u objects, %u differing pairs in listseq_pairs.txt%s\n", nobjs, ndumps, f ? "" : " (not written)");
}

// Once per present (objects.c nvnQueuePresentTexture).
void listseq_frame(void) {
    static uint32_t tick, since;
    natscan_frame();  // (natscan.c's [natscan] line rides on this per-present call)
    if (g_listseq) {
        pthread_mutex_lock(&lock);
        frame++;
        if (++since >= LISTSEQ_REPORT) { report(since); since = 0; }
        pthread_mutex_unlock(&lock);
    }
    if (tick++ % 30) return;
    char v[92] = "";
#ifdef __ANDROID__
    __system_property_get("debug.lgpe.listseq", v);
#else
    const char *e = ENV("LARECOMP_LISTSEQ");
    if (e) snprintf(v, sizeof v, "%s", e);
#endif
    int want = v[0] && atoi(v) != 0;
    if (want == g_listseq) return;
    pthread_mutex_lock(&lock);
    if (want) {
        if (!objs) objs = calloc(LS_OBJS, sizeof *objs);
        if (!objs) { pthread_mutex_unlock(&lock); return; }
        for (uint32_t i = 0; i < LS_OBJS; i++) {
            for (int s = 0; s < 4; s++) free(objs[i].slot_seq[s].e);
            free(objs[i].prev_seq.e);
        }
        memset(objs, 0, LS_OBJS * sizeof *objs);
        nobjs = dropped_objs = ntargets = ndumps = nothers = 0;
        memset(targets, 0, sizeof targets);
        memset(layer_items, 0, sizeof layer_items), memset(layer_calls, 0, sizeof layer_calls);
        frame = since = 0;
        win_calls = win_nvn = win_slot_same = win_slot_cmp = win_prev_same = win_prev_cmp = win_listcalls = win_scan = 0;
        win_other_calls = win_mem = win_vec_same = win_vec_cmp = 0;
        dumpf = fopen("listseq_pairs.txt", "w");
    } else {
        report(since);
        dump();
        if (dumpf) fclose(dumpf), dumpf = NULL;
    }
    g_listseq = want;
    pthread_mutex_unlock(&lock);
    LOG("[listseq] %s\n", want ? "on" : "off");
}
