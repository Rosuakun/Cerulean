// Research (docs/native-vulkan-plan.md, Stage 0): how long do command lists live?
// `setprop debug.lgpe.listlife 1` (LARECOMP_LISTLIFE=1 on desktop): every list the game submits is walked on the game
// thread (nvnQueueSubmitCommands), through its JUMPs and into the lists it calls, and each list visited is sorted by how
// many frames its own records have stayed byte for byte the same at that handle. A line goes to the log every
// LISTLIFE_REPORT presents; switching off writes listlife.txt (the long-lived lists and what they hold).
// A list's hash covers its own records only (JUMPs and our CMD_OBJECT left out, called handles as they are): a called
// list is sorted by itself. BeginRecording at a handle is noted too: "changed, no begin" is content that changed at a
// handle with no recording begun there since the last visit (what a cache dropped on begin alone would miss).
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "nvn.h"

#define LISTLIFE_REPORT 600
#define LL_SLOTS (1u << 16)
#define LL_SEEN (1u << 16)
#define LL_KEEP 300  // frames an unvisited handle stays in the table when it fills
#define NB 6         // content age: new, 1, 2-9, 10-99, 100-999, 1000+ frames

volatile int g_listlife;

typedef struct {
    uint64_t handle, hash;
    uint64_t begin_seq, seen_seq;  // event numbers: the last BeginRecording here, the last visit
    uint32_t since, last, visits;  // frame the present content was first seen, frame of the last visit
    uint32_t nrec, bytes, ndraw, ncall, changes;
} Ent;
typedef struct { uint64_t hash; uint32_t frame; } Seen;  // (direct mapped: a hash and the frame it first appeared)

static Ent *ents;
static Seen *seen_full, *seen_shape;
static uint32_t nents, frame, evicted;
static uint64_t seq;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint64_t lists[NB], recs[NB], bytes[NB], draws[NB];
    uint64_t submits, visits, repeats, begins, invalid, changed_nobegin, changed_begin;
    uint64_t rerec_l, rerec_r;  // content the same although a recording began at the handle since the last visit
    uint64_t new_same_l, new_same_r, new_shape_l, new_shape_r;  // new content whose bytes / op+size sequence an earlier frame had
} ct;

static Ent *ent_find(uint64_t handle, bool add) {
    for (uint32_t i = (uint32_t)((handle >> 3) * 0x9E3779B1u) & (LL_SLOTS - 1); ; i = (i + 1) & (LL_SLOTS - 1)) {
        if (ents[i].handle == handle) return &ents[i];
        if (!ents[i].handle) {
            if (!add) return NULL;
            ents[i].handle = handle;
            nents++;
            return &ents[i];
        }
    }
}

// The table is filling: keep what was visited (or begun) in the last LL_KEEP frames.
static void ent_trim(void) {
    Ent *old = ents;
    ents = calloc(LL_SLOTS, sizeof *ents);
    if (!ents) { ents = old; return; }
    uint32_t had = nents;
    nents = 0;
    for (uint32_t i = 0; i < LL_SLOTS; i++)
        if (old[i].handle && old[i].last + LL_KEEP >= frame) *ent_find(old[i].handle, true) = old[i];
    evicted += had - nents;
    free(old);
}

static bool seen_before(Seen *t, uint64_t h) {  // true: an earlier frame had it
    Seen *s = &t[(uint32_t)(h >> 20) & (LL_SEEN - 1)];
    if (s->hash == h) return s->frame < frame;
    s->hash = h, s->frame = frame;
    return false;
}

static bool is_draw(uint32_t op) { return (op >= CMD_DRAW_ARRAYS && op <= CMD_DISPATCH_INDIRECT) || op == CMD_DRAW_TEXTURE; }

typedef struct { uint64_t hash, shape; uint32_t nrec, bytes, ndraw, ncall; bool ok; } Walk;

// One list's own records; the lists it calls go to visit() when `children`. hist: per op counts (the dump).
static void visit(uint64_t handle, int depth);
static Walk walk(uint64_t handle, int depth, bool children, uint32_t *hist) {
    Walk w = {0xcbf29ce484222325ull, 0x9E3779B97F4A7C15ull, 0, 0, 0, 0, false};
    uint64_t p = handle;
    for (int guard = 0; guard < 4000000; guard++) {
        if (p < GUEST_LO || p + sizeof(CmdRec) > GUEST_HI || (p & 7)) return w;
        const CmdRec *r = (const CmdRec *)(uintptr_t)p;
        uint32_t op = r->op, size = r->size;
        if (op >= CMD_COUNT || size < sizeof(CmdRec) || size > (1u << 20) || (size & 7) || p + size > GUEST_HI) return w;
        if (op == CMD_JUMP) { p = r->x[0]; continue; }
        if (op != CMD_OBJECT) {
            const uint64_t *q = (const uint64_t *)r;
            for (uint32_t i = 0; i < size / 8; i++) w.hash = (w.hash ^ q[i]) * 0x100000001b3ull, w.hash ^= w.hash >> 31;
            w.shape = (w.shape ^ (((uint64_t)op << 32) | size)) * 0x100000001b3ull, w.shape ^= w.shape >> 29;
            w.nrec++, w.bytes += size;
            if (is_draw(op)) w.ndraw++;
            if (hist) hist[op]++;
        }
        if (op == CMD_END) { w.ok = true; return w; }
        if (op == CMD_CALL) {
            const uint64_t *hs = (const uint64_t *)r->extra;
            uint64_t n = r->x[0];
            if (sizeof(CmdRec) + n * 8 > size) return w;
            w.ncall += (uint32_t)n;
            for (uint64_t i = 0; children && i < n && depth < 8; i++) visit(hs[i], depth + 1);
        }
        p += size;
    }
    return w;
}

static int bucket(uint32_t age) { return age == 0 ? 0 : age == 1 ? 1 : age < 10 ? 2 : age < 100 ? 3 : age < 1000 ? 4 : 5; }

static void visit(uint64_t handle, int depth) {  // (lock held)
    Walk w = walk(handle, depth, true, NULL);
    ct.visits++;
    if (!w.ok) { ct.invalid++; return; }
    if (nents >= LL_SLOTS * 3 / 4) ent_trim();
    Ent *e = ent_find(handle, true);
    bool known = e->visits != 0;
    if (known && e->last == frame) ct.repeats++;
    if (!known || e->hash != w.hash) {
        if (known) {
            e->changes++;
            if (e->begin_seq > e->seen_seq) ct.changed_begin++; else ct.changed_nobegin++;
        }
        e->hash = w.hash, e->since = frame;
        bool same = seen_before(seen_full, w.hash), shape = seen_before(seen_shape, w.shape);
        if (same) ct.new_same_l++, ct.new_same_r += w.nrec;
        if (shape) ct.new_shape_l++, ct.new_shape_r += w.nrec;
    }
    else if (e->begin_seq > e->seen_seq) ct.rerec_l++, ct.rerec_r += w.nrec;
    e->last = frame, e->seen_seq = ++seq, e->visits++;
    e->nrec = w.nrec, e->bytes = w.bytes, e->ndraw = w.ndraw, e->ncall = w.ncall;
    int b = bucket(frame - e->since);
    ct.lists[b]++, ct.recs[b] += w.nrec, ct.bytes[b] += w.bytes, ct.draws[b] += w.ndraw;
}

// cmdbuf.c nvnCommandBufferBeginRecording: a recording starts at this handle.
void listlife_begin(uint64_t handle) {
    pthread_mutex_lock(&lock);
    if (g_listlife) {
        ct.begins++;
        Ent *e = ent_find(handle, false);  // (only handles that were ever submitted or called matter)
        if (e) e->begin_seq = ++seq;
    }
    pthread_mutex_unlock(&lock);
}

// objects.c nvnQueueSubmitCommands.
void listlife_submit(uint64_t handle) {
    pthread_mutex_lock(&lock);
    if (g_listlife) { ct.submits++; visit(handle, 0); }
    pthread_mutex_unlock(&lock);
}

static void report(int frames) {  // (lock held)
    double f = frames ? frames : 1;
    static const char *nm[NB] = {"new", "1", "2-9", "10-99", "100-999", "1000+"};
    char line[1024];
    int n = 0;
    for (int b = 0; b < NB; b++)
        n += snprintf(line + n, sizeof line - (size_t)n, " %s: %.1f lists %.0f recs %.0f KiB %.1f draws;", nm[b], ct.lists[b] / f,
                      ct.recs[b] / f, ct.bytes[b] / f / 1024, ct.draws[b] / f);
    LOG("[listlife] %d frames (frame %u); per frame: submits %.1f visits %.1f (same handle again %.1f) begins %.1f invalid %.2f | "
        "by frames unchanged:%s | new content: same bytes as an earlier frame %.1f lists %.0f recs, same ops+sizes %.1f lists "
        "%.0f recs | recorded again with the same bytes %.1f lists %.0f recs | changed after a begin %.1f, CHANGED/NO BEGIN %llu | table %u evicted %u\n",
        frames, frame, ct.submits / f, ct.visits / f, ct.repeats / f, ct.begins / f, ct.invalid / f, line, ct.new_same_l / f,
        ct.new_same_r / f, ct.new_shape_l / f, ct.new_shape_r / f, ct.rerec_l / f, ct.rerec_r / f, ct.changed_begin / f, (unsigned long long)ct.changed_nobegin,
        nents, evicted);
    memset(&ct, 0, sizeof ct);
}

static const char *const k_op[CMD_COUNT] = {
    "END", "JUMP", "CALL", "PROGRAM", "BLEND", "CHANNEL_MASK", "COLOR", "DEPTH_STENCIL", "MULTISAMPLE", "POLYGON",
    "VERTEX_ATTRIB", "VERTEX_STREAM", "VERTEX_BUFFERS", "UNIFORM_BUFFERS", "STORAGE_BUFFERS", "TEXTURES", "IMAGES",
    "TEXTURE_POOL", "SAMPLER_POOL", "RENDER_TARGETS", "VIEWPORTS", "SCISSORS", "DEPTH_RANGES", "BLEND_COLOR", "STENCIL",
    "PRIMITIVE_RESTART", "ALPHA_REF", "DEPTH_BOUNDS", "POLYGON_OFFSET", "LINE_WIDTH", "POINT_SIZE", "SAMPLE_MASK",
    "RENDER_ENABLE", "CLEAR_COLOR", "CLEAR_DEPTH_STENCIL", "CLEAR_TEXTURE", "CLEAR_BUFFER", "DRAW_ARRAYS", "DRAW_ELEMENTS",
    "DRAW_ARRAYS_INDIRECT", "DRAW_ELEMENTS_INDIRECT", "DISPATCH", "DISPATCH_INDIRECT", "COPY_B2B", "COPY_B2T", "COPY_T2B",
    "COPY_T2T", "DOWNSAMPLE", "UPDATE_UNIFORM_BUFFER", "FENCE_SYNC", "WAIT_SYNC", "BARRIER", "SIGNAL_EVENT", "WAIT_EVENT",
    "REPORT_COUNTER", "DISCARD_COLOR", "DISCARD_DEPTH_STENCIL", "COPY_STRIDES", "DRAW_TEXTURE", "RESOLVE_DEPTH", "OBJECT",
};

// Every list visited in the last few frames: its age and what it holds (the lists are walked again here).
static void dump(void) {  // (lock held)
    FILE *f = fopen("listlife.txt", "w");
    uint32_t n = 0;
    if (f) {
        fprintf(f, "# frame %u\n# handle\tframes unchanged\tvisits\tcontent changes\trecords\tbytes\tdraws\tcalls\tops\n", frame);
        for (uint32_t i = 0; i < LL_SLOTS; i++) {
            Ent *e = &ents[i];
            if (!e->handle || !e->visits || e->last + 3 < frame) continue;
            uint32_t hist[CMD_COUNT] = {0};
            Walk w = walk(e->handle, 0, false, hist);
            fprintf(f, "%llx\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t", (unsigned long long)e->handle, e->last - e->since, e->visits, e->changes,
                    e->nrec, e->bytes, e->ndraw, e->ncall);
            if (!w.ok || w.hash != e->hash) fprintf(f, "(changed since)");
            else for (int op = 0; op < CMD_COUNT; op++) if (hist[op]) fprintf(f, "%s=%u ", k_op[op], hist[op]);
            fputc('\n', f);
            n++;
        }
        fclose(f);
    }
    LOG("[listlife] listlife.txt: %u lists%s\n", n, f ? "" : " (not written)");
}

// Once per present (objects.c nvnQueuePresentTexture).
void listlife_frame(void) {
    static uint32_t tick, frames;
    if (g_listlife) {
        pthread_mutex_lock(&lock);
        frame++;
        if (++frames >= LISTLIFE_REPORT) { report((int)frames); frames = 0; }
        pthread_mutex_unlock(&lock);
    }
    if (tick++ % 30) return;
    char v[92] = "";
#ifdef __ANDROID__
    __system_property_get("debug.lgpe.listlife", v);
#else
    const char *e = ENV("LARECOMP_LISTLIFE");
    if (e) snprintf(v, sizeof v, "%s", e);
#endif
    int want = v[0] && atoi(v) != 0;
    if (want == g_listlife) return;
    pthread_mutex_lock(&lock);
    if (want) {
        if (!ents) ents = calloc(LL_SLOTS, sizeof *ents);
        if (!seen_full) seen_full = calloc(LL_SEEN, sizeof *seen_full);
        if (!seen_shape) seen_shape = calloc(LL_SEEN, sizeof *seen_shape);
        if (!ents || !seen_full || !seen_shape) { pthread_mutex_unlock(&lock); return; }
        memset(ents, 0, LL_SLOTS * sizeof *ents);
        memset(seen_full, 0, LL_SEEN * sizeof *seen_full);
        memset(seen_shape, 0, LL_SEEN * sizeof *seen_shape);
        memset(&ct, 0, sizeof ct);
        nents = evicted = 0, frame = 1, frames = 0, seq = 0;
    } else { report((int)frames); dump(); }
    g_listlife = want;
    pthread_mutex_unlock(&lock);
    LOG("[listlife] %s\n", want ? "on" : "off");
}
