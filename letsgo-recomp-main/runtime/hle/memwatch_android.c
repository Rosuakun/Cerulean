// Research aids for Android (the Windows ones are memscan.c / memwatch.c): find a value in the game's memory and who
// writes it.
//  memscan_floats(vals, n, tol): logs every place in the guest's mapped, writable memory holding those n floats in a
//      row (each within tol) - "[scan]" lines. exec.c calls it with the camera (debug.lgpe.camscan, LARECOMP_CAM_LOG).
//  debug.lgpe.watch=<hex guest address>[:<bytes>] (a new value arms it; "0" stops): the page holding it is made
//      read-only; a store to the watched bytes logs the storing game function ("[watch]", from the host pc), a store
//      elsewhere in the page is let through. Either way the page is writable until the next game function entry
//      (rt_fnhook calls memwatch_rearm), so each function's first store shows; the rest of its stores do not.
#ifdef __ANDROID__
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include "../hle.h"
#include "../rt.h"

uint64_t renderer_present_count(void);
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

static uint64_t scan_hits[64];
static int scan_n;
static int scan_stride = 1;
static uint32_t scan_len = 12;  // (bytes the last scan matched: what its hits' watches cover)  // (floats between the values: 4 = a row-major 3x4 matrix's translation column)
void memscan_floats_stride(const float *vals, int n, float tol, int stride);
void memscan_floats(const float *vals, int n, float tol) { memscan_floats_stride(vals, n, tol, 1); }
void memscan_floats_stride(const float *vals, int n, float tol, int stride) {
    scan_n = 0, scan_stride = stride, scan_len = 4u * ((n - 1) * stride + 1);
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    int hits = 0;
    while (f && fgets(line, sizeof line, f) && hits < 64) {
        unsigned long long lo, hi;
        char perm[8];
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perm) != 3 || perm[0] != 'r' || perm[1] != 'w') continue;
        if (hi <= GUEST_LO || lo >= GUEST_HI) continue;
        if (lo < GUEST_LO) lo = GUEST_LO;
        { const char *fr = getenv("LARECOMP_SCAN_FROM"); uint64_t f = fr ? strtoull(fr, NULL, 16) : 0; if (hi <= f) continue; if (lo < f) lo = f; }  // (past the constant copies)
        if (hi > GUEST_HI) hi = GUEST_HI;
        for (uint64_t p = lo; p + 4ull * ((n - 1) * stride + 1) <= hi && hits < 64; p += 4) {
            const float *q = (const float *)(uintptr_t)p;
            int k = 0;
            while (k < n && q[k * stride] - vals[k] <= tol && vals[k] - q[k * stride] <= tol) k++;
            if (k < n) continue;
            scan_hits[hits++] = p;
            scan_n = hits;
            LOG("[scan] %d floats (stride %d) at %llx (present %llu): %.4f %.4f %.4f ...\n", n, stride, (unsigned long long)p,
                (unsigned long long)renderer_present_count(), q[0], n > 1 ? q[stride] : 0, n > 2 ? q[2 * stride] : 0);
        }
    }
    if (f) fclose(f);
    LOG("[scan] %d hits\n", hits);
}

#define WMAX 8
static uint64_t w_addr[WMAX], w_len[WMAX];
static int w_n;
static volatile int w_armed;
volatile int g_watch_rearm;  // (runtime/fnhook.c: at the next game function entry)
volatile int g_watch_active;  // (runtime/fnhook.c records the functions entered on each thread while set)
__thread uint64_t t_watch_hist[16];
__thread unsigned t_watch_hi;
__thread Cpu *t_watch_cpu;  // (the guest registers at the last function entry: a memcpy's x0 / x1 / x2)
static struct sigaction w_old;
static _Atomic int w_logged;

static int w_find_page(uint64_t page) {
    for (int i = 0; i < w_n; i++) if ((w_addr[i] & ~0xfffull) == page) return i;
    return -1;
}
static void w_protect(int prot) {
    for (int i = 0; i < w_n; i++) mprotect((void *)(uintptr_t)(w_addr[i] & ~0xfffull), 0x1000, prot);
}

static void w_handler(int sig, siginfo_t *si, void *ctx) {
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
    if (!w_armed || w_find_page(fa & ~0xfffull) < 0) {  // (not ours: the crash handler)
        if (w_old.sa_flags & SA_SIGINFO) w_old.sa_sigaction(sig, si, ctx);
        else if (w_old.sa_handler != SIG_IGN && w_old.sa_handler != SIG_DFL) w_old.sa_handler(sig);
        else { signal(sig, SIG_DFL); raise(sig); }
        return;
    }
    mprotect((void *)(uintptr_t)(fa & ~0xfffull), 0x1000, PROT_READ | PROT_WRITE);
    g_watch_rearm = 1;
    for (int i = 0; i < w_n; i++)
        if (fa >= w_addr[i] && fa < w_addr[i] + w_len[i] && atomic_fetch_add(&w_logged, 1) < 600) {
            ucontext_t *uc = ctx;
            uint64_t pc = uc->uc_mcontext.pc, off = 0;
            const char *fn = rt_host_fn_name(pc, &off);
            char h[160];
            int hn = 0;
            for (int k = 1; k <= 6; k++) hn += snprintf(h + hn, sizeof h - hn, " %llx", (unsigned long long)(t_watch_hist[(t_watch_hi - k) & 15] & 0xffffffffull));
            Cpu *gc = t_watch_cpu;
            LOG("[watch] present %llu: %llx+%llx written by %s+%llx; entered last:%s; x0 %llx x1 %llx x2 %llx\n", (unsigned long long)renderer_present_count(),
                (unsigned long long)w_addr[i], (unsigned long long)(fa - w_addr[i]), fn ? fn : "?", (unsigned long long)off, h,
                (unsigned long long)(gc ? gc->x[0] : 0), (unsigned long long)(gc ? gc->x[1] : 0), (unsigned long long)(gc ? gc->x[2] : 0));
        }
}

// The last scan's hits outside [skip, skip + skip_len) watched (12 bytes each, the first WMAX)
void memwatch_scan_hits(uint64_t skip, uint64_t skip_len) {
    if (w_armed) { w_armed = 0; w_protect(PROT_READ | PROT_WRITE); }
    w_n = 0;
    for (int i = 0; i < scan_n && w_n < WMAX; i++)
        if (scan_hits[i] < skip || scan_hits[i] >= skip + skip_len) w_addr[w_n] = scan_hits[i], w_len[w_n++] = scan_len;
    extern void memwatch_install(void);
    memwatch_install();
    w_logged = 0, w_armed = 1, g_watch_active = 1; { extern void rt_fnhook_sync(void); rt_fnhook_sync(); }
    w_protect(PROT_READ);
    for (int i = 0; i < w_n; i++) LOG("[watch] %llx, %llu bytes (scan)\n", (unsigned long long)w_addr[i], (unsigned long long)w_len[i]);
}

void memwatch_rearm(void) {
    g_watch_rearm = 0;
    if (w_armed) w_protect(PROT_READ);
}

// Once per present (fps60_present): debug.lgpe.watch=<addr>[:<bytes>][,...] changes ("timers": the frame-step self-test)
void memwatch_present(void) {
    static char last[PROP_VALUE_MAX];
    char v[PROP_VALUE_MAX] = "";
    if (renderer_present_count() % 15) return;
    __system_property_get("debug.lgpe.watch", v);
    bool same = !strcmp(v, last);
    if (same && !strchr(v, '*')) return;  // (a "*" spec is looked at again: its pointer may change)
    strcpy(last, v);
    uint64_t na[WMAX], nl[WMAX];
    int nn = 0;
    for (char *p = v; *p && nn < WMAX;) {
        char *e;
        bool deref = *p == '*';  // ("*<addr>+<hex offset>": the pointer stored at addr, plus offset - followed)
        if (deref) p++;
        uint64_t a = strtoull(p, &e, 16);
        if (deref && a) {
            a = *(volatile uint64_t *)(uintptr_t)a;
            if (*e == '+') a += strtoull(e + 1, &e, 16);
        }
        if (!strncmp(p, "timers", 6)) { extern uint64_t fps60_timers(void); a = fps60_timers() + 0x20; e = p + 6; }
        if (e == p && strncmp(p, "timers", 6)) break;
        uint64_t len = 4;
        if (*e == ':') len = strtoull(e + 1, &e, 0);
        if (a >= GUEST_LO && a < GUEST_HI) na[nn] = a, nl[nn++] = len;
        p = *e == ',' ? e + 1 : e;
        if (!*e || (*e != ',' && *e != 0)) break;
    }
    if (same && nn == w_n && !memcmp(na, w_addr, nn * sizeof na[0])) return;
    if (w_armed) { w_armed = 0; w_protect(PROT_READ | PROT_WRITE); }
    g_watch_active = 0; { extern void rt_fnhook_sync(void); rt_fnhook_sync(); }
    w_n = nn;
    memcpy(w_addr, na, nn * sizeof na[0]), memcpy(w_len, nl, nn * sizeof nl[0]);
    if (!w_n) return;
    w_logged = 0;
    extern void memwatch_install(void);
    memwatch_install();
    w_armed = 1, g_watch_active = 1; { extern void rt_fnhook_sync(void); rt_fnhook_sync(); }
    w_protect(PROT_READ);
    for (int i = 0; i < w_n; i++) LOG("[watch] %llx, %llu bytes\n", (unsigned long long)w_addr[i], (unsigned long long)w_len[i]);
}

void memwatch_install(void) {
    static bool installed;
    if (!installed) {
        installed = true;
        rt_host_fn_name(0, NULL);  // (its table built now, not in the handler)
        struct sigaction sa = {0};
        sa.sa_sigaction = w_handler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &w_old);
    }
}
#endif
