// The trainer battle's opening transition at 60 frames a second, and in red for Cerulean's wild battles (runtime/fadefx.h).
//
// The game's screen fades are one layout, bin/app/fade/fade_front.arc; type 6 is the trainer battle's (pane N_trainer_00,
// animations fade_front_trainer_out / keep / in, 80 + 10 + 10 frames of a thirtieth). Its timeline is stepped by time,
// so at 60 presents a second it already moves half a frame a present (RP6, 2026-11-20). What stays at 30:
//  - P_trainer_ptn_00, the Poké Ball rings: a texture-pattern animation, one of 39 images (trainer_ptn_00..38, BC4,
//    320x180) a frame from frame 21 on. The pane writes only the screen's alpha - it is a mask - and P_trainer_ptn_01
//    (trainer_bg_00, BC1 512x512: the yellow-green streaks) is drawn through it, so the rings have that picture's colours.
// Here: while the transition's frame is between two whole frames, the ring image in use is uploaded as the image half
// way to the next one (the game binds the same image for both presents). From one image to the next the rings mostly
// slide sideways (9-13 texels of 320), so a plain mix shows every ring twice; the in-between image is the two
// neighbours each moved half of that slide towards the other, then mixed (made once, at boot, on a thread of its
// own: ring_thread). While a wild battle's transition plays,
// trainer_bg_00 is uploaded with its hues turned to red. The state is set on the game thread, as the layout's animation
// is stepped, and travels with the frame's command lists (renderthread.c) to the uploads (textures.c).
// Eevee 1.0.0 and Pikachu 1.0.0 (the hook's address in runtime/fnhook.c's table; the fade object's fields and
// fade_front.arc are the same in both); Eevee 1.0.2 keeps the game's own.
// Switches: debug.lgpe.ringblend 0 (no blending), debug.lgpe.wildhue <0-359> (the hue green is turned to, 0 = red),
// debug.lgpe.fadespeed <percent> (the transition's speed at 60, a trainer's and a wild battle's alike; 200, the default
// = one ring image a present, and no in-between images are shown; 100 = the game's length, with the in-betweens),
// debug.lgpe.fadelog 1 before launch (each step of the transition in the log).
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "../hle.h"
#include "../fadefx.h"
#include "../ui2x.h"
#include "../nvn/tegra.h"

void rt_register_fnhook(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));  // runtime/fnhook.c
void rt_call_original(Cpu *c, uint64_t addr);
bool rt_game_build_full(void);
uint64_t renderer_game_frame(void);
bool fps60_half_update(void);

#define R32(p, o) (*(volatile uint32_t *)((uintptr_t)(p) + (o)))
#define R64(p, o) (*(volatile uint64_t *)((uintptr_t)(p) + (o)))

#define NRING 39
static uint64_t g_key_bg, g_key_ring[NRING];
static uint8_t *g_ring[NRING];     // the ring images' BC4 block rows (until ring_thread is done with them)
static uint8_t *g_mid[NRING - 1];  // the image half way from each to the next, BC4 block rows
static volatile bool g_mid_ready;
static uint32_t g_ring_w, g_ring_h, g_bg_w, g_bg_h;
static uint64_t g_ring_size, g_bg_size;
static bool g_have, g_hooked, g_log;

enum { FX_RED = 1, FX_HALF = 2 };  // (+ the hue << 8)
static volatile uint32_t g_state;  // game thread
static int g_speed = 200;          // the transition's speed at 60, in percent (debug.lgpe.fadespeed), read as each fade-out starts
static uint32_t g_exec;            // render thread: the state of the list being run

static int prop_int(const char *prop, int dflt) {
#ifdef __ANDROID__
    char name[64], v[92] = "";
    snprintf(name, sizeof name, "debug.lgpe.%s", prop);
    __system_property_get(name, v);
    if (v[0]) return atoi(v);
#else
    (void)prop;
#endif
    return dflt;
}

// ================================================================== the archive's textures (boot)
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

// A texture of the BNTX file b by name: level 0 untiled (malloc), BC1 or BC4 (8 bytes a block)
static uint8_t *bntx_rows(const uint8_t *b, size_t n, const char *name, uint32_t *w, uint32_t *h, uint64_t *size) {
    size_t nl = strlen(name);
    for (size_t o = 0; o + 0x80 <= n; o++) {
        if (memcmp(b + o, "BRTI", 4)) continue;
        uint32_t fmt = rd32(b + o + 0x1c), tw = rd32(b + o + 0x24), th = rd32(b + o + 0x28), layout = rd32(b + o + 0x34);
        uint64_t data_size = rd32(b + o + 0x50), name_off = rd64(b + o + 0x60), ptrs = rd64(b + o + 0x70);
        if (name_off + 2 + nl > n || b[name_off] != nl || b[name_off + 1] || memcmp(b + name_off + 2, name, nl)) continue;
        if ((fmt >> 8 != 0x1a && fmt >> 8 != 0x1d) || !tw || !th || tw > 4096 || th > 4096 || ptrs + 8 > n) return NULL;
        uint64_t data = rd64(b + ptrs);
        uint32_t wb = (tw + 3) / 4, hb = (th + 3) / 4, bhl = layout & 7;
        while (bhl > 0 && (8u << (bhl - 1)) >= hb) bhl--;  // (as tegra.c's level 0 and tools/ui_texkeys.py)
        // (what the untiling reads: whole blocks of 512 << bhl bytes, rows of 64-byte columns)
        uint64_t gobs_w = ((uint64_t)wb * 8 + 63) / 64, gobs_h = (hb + 7) / 8, blocks_h = (gobs_h + (1u << bhl) - 1) >> bhl;
        if (data > n || gobs_w * blocks_h * (512ull << bhl) > n - data || gobs_w * blocks_h * (512ull << bhl) > data_size + 0x1000) return NULL;
        uint8_t *rows = malloc((size_t)wb * hb * 8);
        if (!rows) return NULL;
        tegra_deswizzle(b + data, rows, wb, hb, 1, 8, bhl, 0);
        *w = tw, *h = th, *size = (uint64_t)wb * hb * 8;
        return rows;
    }
    return NULL;
}

static void bc4_decode(const uint8_t *p, uint8_t out[16]) {
    uint32_t a0 = p[0], a1 = p[1], pal[8] = {a0, a1};
    if (a0 > a1) for (uint32_t i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    else {
        for (uint32_t i = 1; i < 5; i++) pal[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        pal[6] = 0, pal[7] = 255;
    }
    uint64_t bits = 0;
    memcpy(&bits, p + 2, 6);
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)pal[bits >> (3 * i) & 7];
}

static void bc4_encode(const uint8_t v[16], uint8_t *p) {
    uint32_t mx = 0, mn = 255;
    for (int i = 0; i < 16; i++) { if (v[i] > mx) mx = v[i]; if (v[i] < mn) mn = v[i]; }
    uint64_t bits = 0;
    if (mx > mn) {  // (eight values from mx down to mn: index 0 = mx, 1 = mn, 2..7 the six between)
        for (int i = 0; i < 16; i++) {
            uint32_t j = ((mx - v[i]) * 14 + (mx - mn)) / (2 * (mx - mn));  // 0..7, rounded
            bits |= (uint64_t)(j == 0 ? 0 : j == 7 ? 1 : j + 1) << (3 * i);
        }
    }
    p[0] = (uint8_t)mx, p[1] = (uint8_t)mn;
    memcpy(p + 2, &bits, 6);
}

// The in-between ring images. For each pair of neighbours: the slide (tx, ty) that lays the first over the second with
// the least difference (whole texels, -20..20 across and -3..3 down; none when it gains under a fifth - the last pair,
// where the rings cover the screen), then every texel the mean of the first read half a slide back and the second read
// half a slide on (half texels: the mean of the two texels either side). Where one of them is off the image's edge the
// other alone; where both are, the plain mix.
static int half_tap(const uint8_t *img, int w, int h, int x2, int y2) {  // (x2, y2: the position in half texels) -1: outside
    if (x2 < 0 || y2 < 0 || x2 > 2 * (w - 1) || y2 > 2 * (h - 1)) return -1;
    int x0 = x2 >> 1, x1 = (x2 + 1) >> 1, y0 = y2 >> 1, y1 = (y2 + 1) >> 1;
    return (img[y0 * w + x0] + img[y0 * w + x1] + img[y1 * w + x0] + img[y1 * w + x1] + 2) >> 2;
}
static void *ring_thread(void *unused) {
    (void)unused;
    int wb = (int)(g_ring_w + 3) / 4, hb = (int)(g_ring_h + 3) / 4, w = wb * 4, h = hb * 4;
    uint8_t *px[2] = {malloc((size_t)w * h), malloc((size_t)w * h)}, *mid = malloc((size_t)w * h);
    bool ok = px[0] && px[1] && mid;
    int moved = 0;
    for (int k = 0; k < NRING && ok; k++) {
        uint8_t *cur = px[k & 1], *prev = px[(k & 1) ^ 1];
        for (int by = 0; by < hb; by++)
            for (int bx = 0; bx < wb; bx++) {
                uint8_t v[16];
                bc4_decode(g_ring[k] + ((size_t)by * wb + bx) * 8, v);
                for (int i = 0; i < 16; i++) cur[(by * 4 + i / 4) * w + bx * 4 + i % 4] = v[i];
            }
        if (!k) continue;
        // prev -> cur: cur(x) ~ prev(x - t)
        double best = 1e18, plain = 0;
        int tx = 0, ty = 0;
        for (int sy = -3; sy <= 3; sy++)
            for (int sx = -20; sx <= 20; sx++) {
                int x0 = sx > 0 ? sx : 0, x1 = sx < 0 ? w + sx : w, y0 = sy > 0 ? sy : 0, y1 = sy < 0 ? h + sy : h;
                uint64_t sum = 0;
                for (int y = y0; y < y1; y++) {
                    const uint8_t *pc = cur + y * w, *pp = prev + (y - sy) * w - sx;
                    uint32_t row = 0;
                    for (int x = x0; x < x1; x++) row += (uint32_t)abs((int)pc[x] - (int)pp[x]);
                    sum += row;
                }
                double m = (double)sum / ((double)(x1 - x0) * (y1 - y0));
                if (!sx && !sy) plain = m;
                if (m < best) best = m, tx = sx, ty = sy;
            }
        if (best > plain * 0.8) tx = ty = 0;
        if (tx || ty) moved++;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int a = half_tap(prev, w, h, 2 * x - tx, 2 * y - ty), b = half_tap(cur, w, h, 2 * x + tx, 2 * y + ty);
                mid[y * w + x] = (uint8_t)(a < 0 && b < 0 ? (prev[y * w + x] + cur[y * w + x] + 1) >> 1 : a < 0 ? b : b < 0 ? a : (a + b + 1) >> 1);
            }
        uint8_t *rows = malloc((size_t)wb * hb * 8);
        if (!rows) { ok = false; break; }
        for (int by = 0; by < hb; by++)
            for (int bx = 0; bx < wb; bx++) {
                uint8_t v[16];
                for (int i = 0; i < 16; i++) v[i] = mid[(by * 4 + i / 4) * w + bx * 4 + i % 4];
                bc4_encode(v, rows + ((size_t)by * wb + bx) * 8);
            }
        g_mid[k - 1] = rows;
    }
    free(px[0]), free(px[1]), free(mid);
    if (ok) {
        __atomic_store_n(&g_mid_ready, true, __ATOMIC_RELEASE);
        for (int k = 0; k < NRING; k++) { free(g_ring[k]); g_ring[k] = NULL; }
        LOG("[fadefx] the rings' %d in-between images made (%d of them with the rings moved)\n", NRING - 1, moved);
    } else LOG("[fadefx] the rings' in-between images not made: the rings stay at 30\n");
    return NULL;
}

void fadefx_boot(const uint8_t *arc, size_t size) {
    if (g_have) return;  // (the RomFS opened again - a reboot of the game: the textures are known, the thread ran)
    const uint8_t *b = NULL;
    for (size_t o = 0; o + 0x20 <= size && !b; o += 4)  // (a SARC's files are aligned; the BNTX file is the only one)
        if (!memcmp(arc + o, "BNTX", 4)) b = arc + o;
    if (!b) { LOG("[fadefx] the fade archive has no BNTX: the transition stays the game's\n"); return; }
    size_t n = size - (size_t)(b - arc);
    uint8_t *bg = bntx_rows(b, n, "trainer_bg_00^o", &g_bg_w, &g_bg_h, &g_bg_size);
    bool ok = bg != NULL;
    if (bg) g_key_bg = ui2x_key(bg, g_bg_size);
    free(bg);
    for (int k = 0; k < NRING && ok; k++) {
        char name[32];
        uint32_t w = 0, h = 0;
        uint64_t sz = 0;
        snprintf(name, sizeof name, "trainer_ptn_%02d^s", k);
        g_ring[k] = bntx_rows(b, n, name, &w, &h, &sz);
        if (!g_ring[k] || (k && (w != g_ring_w || h != g_ring_h))) { ok = false; break; }
        g_ring_w = w, g_ring_h = h, g_ring_size = sz;
        g_key_ring[k] = ui2x_key(g_ring[k], sz);
    }
    if (!ok) {
        for (int k = 0; k < NRING; k++) { free(g_ring[k]); g_ring[k] = NULL; }
        LOG("[fadefx] the trainer transition's textures not found in the fade archive: it stays the game's\n");
        return;
    }
    g_have = true;
    LOG("[fadefx] the trainer transition: %d ring images %ux%u, streaks %ux%u\n", NRING, g_ring_w, g_ring_h, g_bg_w, g_bg_h);
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, ring_thread, NULL)) LOG("[fadefx] no thread for the in-between ring images: the rings stay at 30\n");
    pthread_attr_destroy(&at);
}

// ================================================================== game thread
// The layout's animation update (f_7000663710, Pikachu 1.0.0 f_70006636b0: x0 = the layout wrapper, s0 = the step in frames). The
// fade's is [fade+0x268], fade = [[[GOT 0x70015facf8]]+0x50], its type at +0x270 and state at +0x278 (2: fading out);
// the layout's animation records of 0x40 at [L+0x258], trainer_out's is number 9, its frame the float at [[record+8]+0x20].
#define LAYOUT_ANIM GUEST_ADDRESS(0x7000663710ull)
#define GOT_FADE GUEST_ADDRESS(0x70015facf8ull)
static int layout_hook(Cpu *c, uint64_t addr) {
    uint64_t mgr = R64(R64(GOT_FADE, 0), 0), fade = mgr ? R64(mgr, 0x50) : 0, L = fade ? R64(fade, 0x268) : 0;
    if (!L || c->x[0] != L) return 0;
    if (R32(fade, 0x270) != 6) {
        if (g_state & FX_HALF) g_state &= ~(uint32_t)FX_HALF;
        return 0;
    }
    uint64_t rec = R64(L, 0x258) + 9 * 0x40, t = R64(rec, 8), lr = c->x[30];
    float step, before = t ? *(volatile float *)(uintptr_t)(t + 0x20) : -1;
    memcpy(&step, &c->v[0], 4);
    // (only where the timeline moves by half frames, at 60: at 30 a doubled step would skip every other ring image)
    if (g_speed != 100 && R32(fade, 0x278) == 2 && step > 0 && step < 0.75f) {
        step *= (float)g_speed / 100;
        memcpy(&c->v[0], &step, 4);
    }
    rt_call_original(c, addr);
    c->x[30] = lr;
    float f = t ? *(volatile float *)(uintptr_t)(t + 0x20) : 0;
    static bool blend = true;
    if (f < 1) blend = prop_int("ringblend", 1) != 0 && !getenv("LARECOMP_FADEFX_NOBLEND");
    // (the present drawn now shows the frame as it was before this step - RP6, 2026-11-20: with the frame after it the
    // blended images came one present early, each a blend of the next two)
    float frac = before - floorf(before);
    bool half = blend && before >= 0 && R32(fade, 0x278) == 2 && frac > 0.2f && frac < 0.8f;
    if (half != ((g_state & FX_HALF) != 0)) g_state ^= FX_HALF;
    if (g_log)
        LOG("[fadefx] f%llu step %.3f frame %.2f -> %.2f%s%s%s (state %u)\n", (unsigned long long)renderer_game_frame(), step, before, f,
            fps60_half_update() ? " (half update)" : "", half ? " blended" : "", g_state & FX_RED ? " red" : "", R32(fade, 0x278));
    return 1;
}

void fadefx_configure(void) {
    g_log = getenv("LARECOMP_FADEFX_LOG") || prop_int("fadelog", 0);
    if (!rt_game_build_full() || getenv("LARECOMP_FADEFX_OFF")) return;
    rt_register_fnhook(LAYOUT_ANIM, layout_hook);
    g_hooked = true;
}

bool fadefx_available(void) { return g_hooked && g_have; }

void fadefx_set_red(bool on) {
    uint32_t s = g_state & FX_HALF;
    g_speed = prop_int("fadespeed", getenv("LARECOMP_FADEFX_SPEED") ? atoi(getenv("LARECOMP_FADEFX_SPEED")) : 200);
    if (g_speed < 25 || g_speed > 400) g_speed = 200;
    if (on && fadefx_available()) {
        int hue = prop_int("wildhue", 0);
        s |= FX_RED | (uint32_t)(((hue % 360) + 360) % 360) << 8;
    }
    g_state = s;
}

uint32_t fadefx_stamp(void) { return g_state; }

// ================================================================== render thread
void fadefx_exec(uint32_t state) { g_exec = state; }

bool fadefx_candidate(uint32_t w, uint32_t h, uint32_t bpb) {
    return g_have && bpb == 8 && ((w == g_bg_w && h == g_bg_h) || (w == g_ring_w && h == g_ring_h));
}

int fadefx_role(uint64_t key) {
    if (!g_have) return 0;
    if (key == g_key_bg) return 1;
    for (int k = 0; k < NRING; k++)
        if (key == g_key_ring[k]) return 2 + k;
    return 0;
}

uint32_t fadefx_want(int role) {
    uint32_t s = g_exec;
    if (role == 1) return s & FX_RED ? 0x1000 | s >> 8 : 0;
    if (role >= 2 && role < 2 + NRING - 1)  // (the last image has no next one)
        return s & FX_HALF && __atomic_load_n(&g_mid_ready, __ATOMIC_ACQUIRE) ? 1 : 0;
    return 0;
}

// A BC1 colour (5:6:5) with its hue turned: the hues around green (120 degrees) are gathered around `to`, at 0.35 of
// their distance from it - the streaks' yellow-green to teal becomes pink-red to orange, their white stays white.
static uint16_t turn565(uint16_t v, float to) {
    float r = (float)(v >> 11) / 31, g = (float)((v >> 5) & 63) / 63, b = (float)(v & 31) / 31;
    float mx = fmaxf(r, fmaxf(g, b)), mn = fminf(r, fminf(g, b)), d = mx - mn;
    if (d <= 0) return v;
    float h = mx == r ? fmodf((g - b) / d, 6) : mx == g ? (b - r) / d + 2 : (r - g) / d + 4;
    h *= 60;
    float off = fmodf(h - 120 + 540, 360) - 180;  // -180..180 from green
    h = fmodf(to + off * 0.35f + 720, 360) / 60;
    float x = d * (1 - fabsf(fmodf(h, 2) - 1));
    float rr, gg, bb;
    switch ((int)h) {
    case 0: rr = d, gg = x, bb = 0; break;
    case 1: rr = x, gg = d, bb = 0; break;
    case 2: rr = 0, gg = d, bb = x; break;
    case 3: rr = 0, gg = x, bb = d; break;
    case 4: rr = x, gg = 0, bb = d; break;
    default: rr = d, gg = 0, bb = x; break;
    }
    uint32_t R = (uint32_t)lroundf((rr + mn) * 31), G = (uint32_t)lroundf((gg + mn) * 63), B = (uint32_t)lroundf((bb + mn) * 31);
    return (uint16_t)((R > 31 ? 31 : R) << 11 | (G > 63 ? 63 : G) << 5 | (B > 31 ? 31 : B));
}

// BC1 block rows with every block's two colours turned. A block's mode is in their order (colour 0 > colour 1: four
// colours; else three and a transparent one), so the order is kept: swapped back, with the texels' indices, when the
// turn reversed it.
static void red_rows(uint8_t *rows, uint64_t size, float to) {
    for (uint64_t o = 0; o + 8 <= size; o += 8) {
        uint16_t c0 = (uint16_t)(rows[o] | rows[o + 1] << 8), c1 = (uint16_t)(rows[o + 2] | rows[o + 3] << 8);
        uint32_t idx = rd32(rows + o + 4);
        uint16_t n0 = turn565(c0, to), n1 = turn565(c1, to);
        bool four = c0 > c1;
        if (four && n0 == n1) {  // (two colours that became one: kept apart by the least step, the mode kept)
            if (n0 & 31) n1--; else n0++;
        }
        if (four ? n0 < n1 : n0 > n1) {
            uint16_t s = n0;
            n0 = n1, n1 = s;
            if (four) idx ^= 0x55555555u;  // 0 <-> 1, 2 <-> 3
            else {
                for (int i = 0; i < 16; i++)
                    if (!(idx >> (2 * i + 1) & 1)) idx ^= 1u << (2 * i);  // 0 <-> 1; the middle and the transparent one stay
            }
        }
        rows[o] = (uint8_t)n0, rows[o + 1] = (uint8_t)(n0 >> 8), rows[o + 2] = (uint8_t)n1, rows[o + 3] = (uint8_t)(n1 >> 8);
        memcpy(rows + o + 4, &idx, 4);
    }
}

bool fadefx_apply(int role, uint32_t variant, uint8_t *rows, uint64_t size) {
    if (!g_have || !variant) return false;
    if (role == 1) {
        if (size != g_bg_size) return false;
        red_rows(rows, size, (float)(variant & 0x1ff));
        return true;
    }
    if (role < 2 || role >= 2 + NRING - 1 || size != g_ring_size) return false;
    if (!__atomic_load_n(&g_mid_ready, __ATOMIC_ACQUIRE)) return false;
    memcpy(rows, g_mid[role - 2], size);
    return true;
}
