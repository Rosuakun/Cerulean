// Research (docs/native-vulkan-plan.md, Stage 0): are the bytes the game writes into mapped buffers the same as last time?
// `setprop debug.lgpe.mapdiff 1` (LARECOMP_MAPDIFF=1 on desktop): at every nvnBufferMap the buffer's content (what its
// previous fill left there: the game maps a buffer again only to fill it again) is compared with a copy taken at the
// map before, so each fill is sorted into identical or changed and credited to the caller of the map that started it
// (the guest return address of nvnBufferMap). A line goes to the log every MAPDIFF_REPORT presents; at switch-off the
// table by caller goes to mapdiff.txt. Off: one test of a global per buffer map.
// A buffer mapped several times in one frame is compared a second way too ("by ordinal"): the content left by its n-th
// fill of the frame against the content its n-th fill left in the last frame it was mapped (first MD_ORDS fills only).
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "nvn.h"

#define MAPDIFF_REPORT 600
#define MD_BUFS (1u << 15)    // buffers followed (open addressing, by mapped address)
#define MD_CALLERS (1u << 10) // callers (by return address)
#define MD_MAXCMP (1u << 20)  // buffers larger than this are counted, not compared
#define MD_GAPS 6             // presents since the buffer's previous map: 0, 1, 2, 3, 4, 5+
#define MD_ORDS 8             // fills per frame followed by ordinal

volatile int g_mapdiff;
typedef struct {
    uint64_t addr, size, lr; uint8_t *copy; uint32_t frame;
    uint32_t oframe, on;                            // frame of the current maps, maps of the buffer in it
    uint64_t olr[MD_ORDS], osize[MD_ORDS]; uint8_t *ocopy[MD_ORDS];  // by ordinal: caller, size and copy of the fill
} MdBuf;
typedef struct {
    uint64_t lr, maps, first, fills, same, changed, big, bytes, bytes_same, bytes_changed, words_changed, size_min, size_max;
    uint64_t gap[MD_GAPS];
    uint64_t o_same, o_changed, o_none, o_bytes, o_bytes_same, o_words_changed;  // by ordinal; o_none: no earlier frame / ordinal >= MD_ORDS
} MdCaller;
static MdBuf *bufs;
static MdCaller *callers;
static uint32_t nbufs, ncallers, dropped_bufs, dropped_callers;
static uint32_t frame;
static uint64_t win_maps, win_same, win_changed, win_bytes, win_bytes_same;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static MdCaller *caller(uint64_t lr) {
    for (uint32_t i = (uint32_t)((lr >> 2) * 0x9E3779B1u) & (MD_CALLERS - 1), k = 0; k < MD_CALLERS; i = (i + 1) & (MD_CALLERS - 1), k++) {
        MdCaller *m = &callers[i];
        if (!m->lr) {
            if (ncallers >= MD_CALLERS * 3 / 4) break;
            m->lr = lr, m->size_min = ~0ull, ncallers++;
        }
        if (m->lr == lr) return m;
    }
    dropped_callers++;
    return NULL;
}

void mapdiff_map(uint64_t addr, uint64_t size, uint64_t lr) {
    if (!addr || addr < GUEST_LO || addr + size > GUEST_HI) return;
    pthread_mutex_lock(&lock);
    if (!bufs) goto out;
    MdCaller *now = caller(lr);
    if (now) {
        now->maps++;
        if (size < now->size_min) now->size_min = size;
        if (size > now->size_max) now->size_max = size;
    }
    win_maps++;
    MdBuf *b = NULL;
    for (uint32_t i = (uint32_t)((addr >> 4) * 0x9E3779B1u) & (MD_BUFS - 1), k = 0; k < 512; i = (i + 1) & (MD_BUFS - 1), k++) {
        MdBuf *e = &bufs[i];
        if (!e->addr) {
            if (nbufs >= MD_BUFS * 3 / 4) break;
            e->addr = addr, nbufs++;
            b = e;
            break;
        }
        if (e->addr == addr) { b = e; break; }
    }
    if (!b) { dropped_bufs++; goto out; }
    const uint8_t *mem = (const uint8_t *)(uintptr_t)addr;
    if (!b->lr) {  // first map seen: keep the content as the baseline
        if (now) now->first++;
    } else {
        MdCaller *prev = caller(b->lr);  // the fill that just ended was started by the previous map's caller
        if (now) {
            uint32_t g = frame - b->frame;
            now->gap[g < MD_GAPS ? g : MD_GAPS - 1]++;
        }
        if (prev) {
            prev->fills++;
            if (b->size != size || !b->copy || size > MD_MAXCMP) prev->big++;
            else {
                uint64_t diff = 0;
                const uint64_t *x = (const uint64_t *)mem, *y = (const uint64_t *)b->copy;
                for (uint64_t w = 0; w < size / 8; w++) diff += x[w] != y[w];
                for (uint64_t t = size & ~7ull; t < size; t++) diff += mem[t] != b->copy[t];
                prev->bytes += size;
                win_bytes += size;
                if (!diff) prev->same++, prev->bytes_same += size, win_same++, win_bytes_same += size;
                else prev->changed++, prev->bytes_changed += size, prev->words_changed += diff, win_changed++;
            }
        }
    }
    // by ordinal: the fill that just ended is the buffer's (on - 1)-th of frame oframe
    if (b->on) {
        uint32_t k = b->on - 1;
        MdCaller *prev = k < MD_ORDS ? caller(b->olr[k]) : b->lr ? caller(b->lr) : NULL;
        if (k >= MD_ORDS || size > MD_MAXCMP) { if (prev) prev->o_none++; }
        else {
            if (b->ocopy[k] && b->osize[k] == size) {
                uint64_t diff = 0;
                const uint64_t *x = (const uint64_t *)mem, *y = (const uint64_t *)b->ocopy[k];
                for (uint64_t w = 0; w < size / 8; w++) diff += x[w] != y[w];
                for (uint64_t t = size & ~7ull; t < size; t++) diff += mem[t] != b->ocopy[k][t];
                if (prev) {
                    prev->o_bytes += size;
                    if (!diff) prev->o_same++, prev->o_bytes_same += size;
                    else prev->o_changed++, prev->o_words_changed += diff;
                }
            } else if (prev) prev->o_none++;
            if (b->osize[k] != size || !b->ocopy[k]) { free(b->ocopy[k]); b->ocopy[k] = malloc(size ? size : 1); b->osize[k] = size; }
            if (b->ocopy[k]) memcpy(b->ocopy[k], mem, size);
        }
    }
    if (b->oframe != frame || !b->on) b->oframe = frame, b->on = 0;
    if (b->on < MD_ORDS) b->olr[b->on] = lr;
    b->on++;
    if (size <= MD_MAXCMP) {
        if (b->size != size) { free(b->copy); b->copy = malloc(size ? size : 1); }
        if (b->copy) memcpy(b->copy, mem, size);
    }
    b->size = size, b->lr = lr, b->frame = frame;
out:
    pthread_mutex_unlock(&lock);
}

static void dump(void) {
    FILE *f = callers ? fopen("mapdiff.txt", "w") : NULL;
    if (f) {
        fprintf(f, "# frames %u buffers %u (dropped %u) callers %u (dropped %u)\n"
                   "# caller lr (guest)\tmodule\toffset\tmaps\tfirst maps\tfills compared or not\tidentical\tchanged\tnot compared\t"
                   "bytes compared\tbytes identical\tbytes in changed fills\t8-byte words changed\tsize min\tsize max\t"
                   "presents since the buffer's last map: 0 1 2 3 4 5+\tby ordinal: identical\tchanged\tnot compared\t"
                   "bytes compared\tbytes identical\t8-byte words changed\n", frame, nbufs, dropped_bufs, ncallers, dropped_callers);
        for (uint32_t i = 0; i < MD_CALLERS; i++) {
            MdCaller *m = &callers[i];
            if (!m->lr) continue;
            const char *mod = "-";
            uint64_t rel = m->lr;
            for (int j = 0; j < g_nmodules; j++)
                if (m->lr >= g_modules[j].base && m->lr < g_modules[j].base + g_modules[j].size) mod = g_modules[j].name, rel = m->lr - g_modules[j].base;
            fprintf(f, "%llx\t%s\t0x%llx\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu", (unsigned long long)m->lr, mod,
                    (unsigned long long)rel, (unsigned long long)m->maps, (unsigned long long)m->first, (unsigned long long)m->fills,
                    (unsigned long long)m->same, (unsigned long long)m->changed, (unsigned long long)m->big, (unsigned long long)m->bytes,
                    (unsigned long long)m->bytes_same, (unsigned long long)m->bytes_changed, (unsigned long long)m->words_changed,
                    (unsigned long long)(m->size_min == ~0ull ? 0 : m->size_min), (unsigned long long)m->size_max);
            for (int g = 0; g < MD_GAPS; g++) fprintf(f, "%s%llu", g ? " " : "\t", (unsigned long long)m->gap[g]);
            fprintf(f, "\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\n", (unsigned long long)m->o_same, (unsigned long long)m->o_changed,
                    (unsigned long long)m->o_none, (unsigned long long)m->o_bytes, (unsigned long long)m->o_bytes_same,
                    (unsigned long long)m->o_words_changed);
        }
        fclose(f);
    }
    LOG("[mapdiff] mapdiff.txt: %u callers, %u buffers, %u frames%s\n", ncallers, nbufs, frame, f ? "" : " (not written)");
}

static void report(uint32_t frames) {
    double n = frames ? frames : 1;
    LOG("[mapdiff] %u frames; per frame: maps %.0f, fills compared %.0f (identical %.0f, changed %.0f), KiB compared %.0f, "
        "KiB identical %.0f; buffers %u, callers %u\n", frames, win_maps / n, (win_same + win_changed) / n, win_same / n,
        win_changed / n, win_bytes / n / 1024, win_bytes_same / n / 1024, nbufs, ncallers);
    win_maps = win_same = win_changed = win_bytes = win_bytes_same = 0;
}

// Once per present (objects.c nvnQueuePresentTexture).
void mapdiff_frame(void) {
    static uint32_t tick, since;
    if (g_mapdiff) {
        pthread_mutex_lock(&lock);
        frame++;
        if (++since >= MAPDIFF_REPORT) { report(since); since = 0; }
        pthread_mutex_unlock(&lock);
    }
    if (tick++ % 30) return;
    char v[92] = "";
#ifdef __ANDROID__
    __system_property_get("debug.lgpe.mapdiff", v);
#else
    const char *e = ENV("LARECOMP_MAPDIFF");
    if (e) snprintf(v, sizeof v, "%s", e);
#endif
    int want = v[0] && atoi(v) != 0;
    if (want == g_mapdiff) return;
    pthread_mutex_lock(&lock);
    if (want) {
        if (!bufs) bufs = calloc(MD_BUFS, sizeof *bufs);
        if (!callers) callers = calloc(MD_CALLERS, sizeof *callers);
        if (!bufs || !callers) { pthread_mutex_unlock(&lock); return; }
        for (uint32_t i = 0; i < MD_BUFS; i++) {
            free(bufs[i].copy);
            for (int k = 0; k < MD_ORDS; k++) free(bufs[i].ocopy[k]);
        }
        memset(bufs, 0, MD_BUFS * sizeof *bufs);
        memset(callers, 0, MD_CALLERS * sizeof *callers);
        nbufs = ncallers = dropped_bufs = dropped_callers = 0;
        frame = since = 0;
        win_maps = win_same = win_changed = win_bytes = win_bytes_same = 0;
    } else {
        report(since);
        dump();
    }
    g_mapdiff = want;
    pthread_mutex_unlock(&lock);
    LOG("[mapdiff] %s\n", want ? "on" : "off");
}
