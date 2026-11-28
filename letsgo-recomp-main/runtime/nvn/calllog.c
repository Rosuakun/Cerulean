// Research (docs/native-vulkan-plan.md, Stage 0): who in the game calls NVN.
// `setprop debug.lgpe.nvncallers <token>` (a new value each time; LARECOMP_NVN_CALLERS on desktop: from boot) records,
// for the next NVNCALL_FRAMES presents, every NVN call by (function, return address, the two return addresses above it
// on the guest stack), and writes the counts to nvn_callers_<token>.txt in the working directory. Off: one test of a
// global per NVN call.
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "nvn.h"

#define NVNCALL_FRAMES 8
#define NVNCALL_SLOTS (1u << 16)

volatile int g_nvn_calllog;

typedef struct { const char *name; uint64_t lr, up1, up2, n; } CallSlot;
static CallSlot slots[NVNCALL_SLOTS];
static uint32_t used, dropped;
static uint64_t total;
static int frames_left;
static char token[92];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// The saved return address of the frame record at fp, when fp looks like one on this thread's stack (0 otherwise).
static uint64_t frame_lr(uint64_t sp, uint64_t *fp) {
    uint64_t f = *fp;
    if (f < sp || f - sp > (8u << 20) || (f & 7)) return *fp = 0;
    uint64_t lr = ((uint64_t *)(uintptr_t)f)[1];
    *fp = ((uint64_t *)(uintptr_t)f)[0];
    return lr >= GUEST_LO && lr < HLE_BASE ? lr : 0;
}

void nvn_calllog(const char *name, Cpu *c) {
    uint64_t fp = c->x[29], lr = c->x[30];
    uint64_t up1 = frame_lr(c->sp, &fp), up2 = fp ? frame_lr(c->sp, &fp) : 0;
    uint64_t h = ((uint64_t)(uintptr_t)name * 0x9E3779B97F4A7C15ull) ^ (lr * 0xC2B2AE3D27D4EB4Full) ^ (up1 * 0x165667B19E3779F9ull) ^ up2;
    h ^= h >> 29;
    pthread_mutex_lock(&lock);
    if (frames_left > 0) {
        total++;
        for (uint32_t i = (uint32_t)h & (NVNCALL_SLOTS - 1), k = 0; ; i = (i + 1) & (NVNCALL_SLOTS - 1), k++) {
            CallSlot *s = &slots[i];
            if (!s->name) {
                if (used >= NVNCALL_SLOTS * 3 / 4 || k > 64) { dropped++; break; }
                *s = (CallSlot){name, lr, up1, up2, 1};
                used++;
                break;
            }
            if (s->name == name && s->lr == lr && s->up1 == up1 && s->up2 == up2) { s->n++; break; }
        }
    }
    pthread_mutex_unlock(&lock);
}

static void put_addr(FILE *f, uint64_t a) {
    uint64_t off = 0;
    const char *mod = "-", *sym = a ? loader_symbol_at(a, &off) : NULL;
    uint64_t rel = a;
    for (int i = 0; i < g_nmodules; i++)
        if (a >= g_modules[i].base && a < g_modules[i].base + g_modules[i].size) { mod = g_modules[i].name; rel = a - g_modules[i].base; }
    fprintf(f, "\t%s\t0x%llx\t%s", mod, (unsigned long long)rel, sym ? sym : "-");
}

static void finish(void) {  // (lock held)
    char path[128];
    snprintf(path, sizeof path, "nvn_callers_%s.txt", token);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "# frames %d calls %llu distinct %u dropped %u\n# count\tnvn\t(module\toffset\tnearest symbol) x3: caller, +1, +2\n",
                NVNCALL_FRAMES, (unsigned long long)total, used, dropped);
        for (uint32_t i = 0; i < NVNCALL_SLOTS; i++) {
            CallSlot *s = &slots[i];
            if (!s->name) continue;
            fprintf(f, "%llu\t%s", (unsigned long long)s->n, s->name);
            put_addr(f, s->lr); put_addr(f, s->up1); put_addr(f, s->up2);
            fputc('\n', f);
        }
        fclose(f);
    }
    LOG("[nvncallers] %s: %llu calls in %d frames, %u distinct, %u dropped%s\n", path, (unsigned long long)total,
        NVNCALL_FRAMES, used, dropped, f ? "" : " (not written)");
    g_nvn_calllog = 0;
}

// Once per present (objects.c nvnQueuePresentTexture).
void nvn_calllog_frame(void) {
    static uint32_t tick;
    static char seen[92];
    char v[92] = "";
    if (g_nvn_calllog) {
        pthread_mutex_lock(&lock);
        if (frames_left > 0 && --frames_left == 0) finish();
        pthread_mutex_unlock(&lock);
        return;
    }
    if (tick++ % 30) return;
#ifdef __ANDROID__
    __system_property_get("debug.lgpe.nvncallers", v);
#else
    const char *e = ENV("LARECOMP_NVN_CALLERS");
    if (e) snprintf(v, sizeof v, "%s", e);
#endif
    if (!v[0] || !strcmp(v, seen)) return;
    for (char *p = v; *p; p++) if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_')) *p = '_';
    pthread_mutex_lock(&lock);
    snprintf(seen, sizeof seen, "%s", v);
    snprintf(token, sizeof token, "%s", v);
    memset(slots, 0, sizeof slots);
    used = dropped = 0;
    total = 0;
    frames_left = NVNCALL_FRAMES;
    g_nvn_calllog = 1;
    pthread_mutex_unlock(&lock);
}
