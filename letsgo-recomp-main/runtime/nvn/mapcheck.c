// Research (docs/native-vulkan-plan.md, Stage 0): does the game always map a buffer before writing it?
// `setprop debug.lgpe.mapcheck 1` (LARECOMP_MAPCHECK=1 on desktop): every nvnBufferMap and flushed range stamps the heap
// pages it covers with a running number; the kept vertex data's content check (vulkan/exec.c keep_copy) then sorts each
// check by (bytes changed or not) x (a page of the range stamped since the last check or not) and a line goes to the
// log every MAPCHECK_REPORT presents. "changed, no stamp" is the case that would break a scheme trusting the maps.
// The stamps are per 4 KiB page, so "stamped" is an over-estimate and "no stamp" is exact.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "nvn.h"

#define MAPCHECK_REPORT 600

volatile int g_mapcheck;
static _Atomic uint32_t *stamps;  // one per heap page: the number of the last map / flush covering it
static _Atomic uint32_t counter = 1;
static _Atomic uint64_t n_map, n_flush, n_poolmap, n_outside;
// [changed][stamped: 0 no, 1 only since the check before last, 2 since the last check]
static _Atomic uint64_t n_chk[2][3], b_chk[2][3], n_volatile[2];

void mapcheck_stamp(uint64_t addr, uint64_t size, int kind) {
    atomic_fetch_add(kind == 0 ? &n_map : kind == 1 ? &n_flush : &n_poolmap, 1);
    if (kind == 2) return;  // (a whole pool mapped: counted, not stamped - it would stamp everything in it)
    if (!size || addr < HEAP_BASE || addr + size > GUEST_HI) { atomic_fetch_add(&n_outside, 1); return; }
    uint32_t s = atomic_fetch_add(&counter, 1) + 1;
    for (uint64_t pg = (addr - HEAP_BASE) >> 12; pg <= (addr + size - 1 - HEAP_BASE) >> 12; pg++) atomic_store(&stamps[pg], s);
}

uint32_t mapcheck_now(void) { return atomic_load(&counter); }

// Each range checked, by address: how its checks came out, whether a map ever covered it while the check was on, and
// the vertex program of the draw that last used it (exec.c sets g_mapcheck_ctx). Written to mapcheck.txt at switch-off.
#define MC_RANGES (1u << 14)
typedef struct { uint64_t addr, len, ctx; uint32_t same[2], chg[2], vol[2], ever; } McRange;  // [0] no stamp since the last check, [1] stamped
static McRange *ranges;
static uint32_t nranges, ranges_dropped;
static pthread_mutex_t ranges_lock = PTHREAD_MUTEX_INITIALIZER;
uint64_t g_mapcheck_ctx;
static void range_note(uint64_t addr, uint64_t len, int kind, int stamped, uint32_t latest) {  // kind: 0 same, 1 changed, 2 volatile
    pthread_mutex_lock(&ranges_lock);
    if (ranges)
        for (uint32_t i = (uint32_t)((addr >> 4) * 0x9E3779B1u) & (MC_RANGES - 1), k = 0; ; i = (i + 1) & (MC_RANGES - 1), k++) {
            McRange *r = &ranges[i];
            if (!r->addr) {
                if (nranges >= MC_RANGES * 3 / 4 || k > 256) { ranges_dropped++; break; }
                r->addr = addr, nranges++;
            }
            if (r->addr != addr) continue;
            if (len > r->len) r->len = len;
            r->ctx = g_mapcheck_ctx;
            if (latest) r->ever = latest;
            (kind == 0 ? r->same : kind == 1 ? r->chg : r->vol)[stamped]++;
            break;
        }
    pthread_mutex_unlock(&ranges_lock);
}
static void ranges_dump(void) {
    pthread_mutex_lock(&ranges_lock);
    FILE *f = ranges ? fopen("mapcheck.txt", "w") : NULL;
    if (f) {
        fprintf(f, "# ranges %u dropped %u; maps so far %u\n# addr\tlen\tsame/no stamp\tsame/stamped\tchanged/no stamp\tchanged/stamped\t"
                   "volatile/no stamp\tvolatile/stamped\tlast map covering it (0 never)\tvertex program\n", nranges, ranges_dropped, mapcheck_now());
        for (uint32_t i = 0; i < MC_RANGES; i++) {
            McRange *r = &ranges[i];
            if (r->addr)
                fprintf(f, "%llx\t%llu\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%llx\n", (unsigned long long)r->addr, (unsigned long long)r->len,
                        r->same[0], r->same[1], r->chg[0], r->chg[1], r->vol[0], r->vol[1], r->ever, (unsigned long long)r->ctx);
        }
        fclose(f);
    }
    pthread_mutex_unlock(&ranges_lock);
    LOG("[mapcheck] mapcheck.txt: %u ranges%s\n", nranges, f ? "" : " (not written)");
}

// One content check of [addr, addr+len): since = the counter at the last check of it, since2 = at the one before.
void mapcheck_note(uint64_t addr, uint64_t len, bool changed, uint32_t since, uint32_t since2) {
    uint32_t latest = 0;
    for (uint64_t pg = (addr - HEAP_BASE) >> 12; pg <= (addr + len - 1 - HEAP_BASE) >> 12; pg++) {
        uint32_t s = atomic_load(&stamps[pg]);
        if (s > latest) latest = s;
    }
    int k = latest > since ? 2 : latest > since2 ? 1 : 0;
    range_note(addr, len, changed ? 1 : 0, k == 2, latest);
    atomic_fetch_add(&n_chk[changed][k], 1);
    atomic_fetch_add(&b_chk[changed][k], len);
}

// A range the content check skipped as rewritten every frame (exec.c: the dirty / skip rule).
void mapcheck_note_volatile(uint64_t addr, uint64_t len, uint32_t since) {
    uint32_t latest = 0;
    for (uint64_t pg = (addr - HEAP_BASE) >> 12; pg <= (addr + len - 1 - HEAP_BASE) >> 12; pg++) {
        uint32_t s = atomic_load(&stamps[pg]);
        if (s > latest) latest = s;
    }
    atomic_fetch_add(&n_volatile[latest > since], 1);
    range_note(addr, len, 2, latest > since, latest);
}

static void report(int frames) {
    uint64_t c[2][3], b[2][3];
    for (int i = 0; i < 2; i++) for (int k = 0; k < 3; k++) c[i][k] = atomic_exchange(&n_chk[i][k], 0), b[i][k] = atomic_exchange(&b_chk[i][k], 0);
    double f = frames ? frames : 1;
    LOG("[mapcheck] %d frames; per frame: maps %.0f flushes %.0f pool maps %.0f outside heap %.0f | checks "
        "same/no stamp %.1f (%.0f KiB) same/stamped %.1f (%.0f KiB) changed/stamped %.1f (%.0f KiB) changed/late stamp %.2f "
        "| CHANGED/NO STAMP %llu (%llu bytes) | skipped volatile: stamped %.1f not %.1f\n",
        frames, atomic_exchange(&n_map, 0) / f, atomic_exchange(&n_flush, 0) / f, atomic_exchange(&n_poolmap, 0) / f,
        atomic_exchange(&n_outside, 0) / f,
        c[0][0] / f, b[0][0] / f / 1024, (c[0][1] + c[0][2]) / f, (b[0][1] + b[0][2]) / f / 1024, c[1][2] / f, b[1][2] / f / 1024,
        c[1][1] / f, (unsigned long long)c[1][0], (unsigned long long)b[1][0],
        atomic_exchange(&n_volatile[1], 0) / f, atomic_exchange(&n_volatile[0], 0) / f);
}

// Once per present (objects.c nvnQueuePresentTexture).
void mapcheck_frame(void) {
    static uint32_t tick, frames;
    if (g_mapcheck && ++frames >= MAPCHECK_REPORT) { report((int)frames); frames = 0; }
    if (tick++ % 30) return;
    char v[92] = "";
#ifdef __ANDROID__
    __system_property_get("debug.lgpe.mapcheck", v);
#else
    const char *e = ENV("LARECOMP_MAPCHECK");
    if (e) snprintf(v, sizeof v, "%s", e);
#endif
    int want = v[0] && atoi(v) != 0;
    if (want == g_mapcheck) return;
    if (want) {
        if (!stamps) stamps = calloc((GUEST_HI - HEAP_BASE) >> 12, sizeof *stamps);
        if (!stamps) return;
        pthread_mutex_lock(&ranges_lock);
        if (!ranges) ranges = calloc(MC_RANGES, sizeof *ranges);
        if (ranges) memset(ranges, 0, MC_RANGES * sizeof *ranges);
        nranges = ranges_dropped = 0;
        pthread_mutex_unlock(&ranges_lock);
        frames = 0;
    } else { report((int)frames); ranges_dump(); }
    g_mapcheck = want;
    LOG("[mapcheck] %s\n", want ? "on" : "off");
}
