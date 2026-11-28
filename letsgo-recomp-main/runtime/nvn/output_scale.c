// Output resolution, shared by the Metal and Vulkan backends (each calls output_scale() once per presented frame).
// Render targets the game sizes for the Switch's 1920x1080 screen are allocated at (sx, sy) times their size; the
// image is then drawn into (vx, vy, vw, vh) of the window. Video tab "Internal resolution" (g_settings.res_mode):
//   Match display  render at the window's own pixel size (default)
//   1x .. 4x       N times the Switch's docked image: 1080 lines x N (wide windows keep their shape: 32:9 at 2x =
//                  7680 x 2160); capped to the GPU's 16384-pixel texture limit
//   .75x / .50x / .25x  of Match display (scaled up to the window - with MetalFX on macOS when chosen)
//   FSR 3.1        (the upscaler) Match display / the preset's ratio: 1.0 Native AA ... 3.0 Ultra Performance
//   Dynamic        Match display, lowered in steps while the GPU can't hold 60 fps and raised again when it can
//                  (each change reallocates the render targets: a short hitch, so it changes rarely, with hysteresis)
// Test overrides: LARECOMP_SCALE=<f> (render height = 1080 x f), LARECOMP_WIDE_TEST=<f> (forced shape).
#include <math.h>
#include <stdlib.h>

#include "../hle.h"
#include "../settings.h"
#include "output_scale.h"

#define MAX_TEX 16384.0

// Dynamic resolution: a factor on the Match display scale, 0.5 .. 1 in 0.05 steps.
static double g_dyn = 1.0;
static double g_dyn_gpu_sum, g_dyn_dt_sum, g_last_t;
static int g_dyn_n, g_dyn_gpu_n, g_dyn_good;
static double g_dyn_cool_until, g_dyn_probe_wait = 5.0, g_dyn_probe_at;
static double g_dyn_last_raise = -100;
static double g_dyn_target_ms;

// The GPU's share of a 16.7 ms frame above which the resolution goes down a step, and below which it comes back up.
// Android: the GPU's real time at whatever clock its governor chose. On the RP6 the Adreno's governor holds the clock
// where the GPU is ~80 % busy, and with the CPU and GPU taking turns (the game waits on its fences) it never sees more:
// Route 1 ran at 55 fps with 15 ms of GPU work at 475 of 680 MHz, 83 % busy. So images late while the GPU was busy for
// most of the frame (DYN_GPU_SHARE) also lower the resolution; a step is ~9 % of the work.
#ifdef __ANDROID__
#define DYN_GPU_HIGH 15.3
#define DYN_GPU_LOW 12.5
#define DYN_GPU_SHARE 0.75
#else
#define DYN_GPU_HIGH 14.5
#define DYN_GPU_LOW 10.5
#define DYN_GPU_SHARE 2.0  // (never: the GPU's time alone decides)
#endif
static void dyn_update(double now, double gpu_ms, double target_ms) {
    // Do not mix 30 Hz scene samples with 60 Hz world/menu samples.
    if (g_dyn_target_ms != target_ms) {
        g_dyn_target_ms = target_ms;
        g_last_t = now;
        g_dyn_dt_sum = g_dyn_gpu_sum = 0;
        g_dyn_n = g_dyn_gpu_n = g_dyn_good = 0;
        return;
    }
    double dt = g_last_t > 0 ? (now - g_last_t) * 1000.0 : target_ms;
    g_last_t = now;
    if (dt > 250) return;  // (loading, menus, a stall: not the GPU's steady state)
    g_dyn_dt_sum += dt;
    g_dyn_n++;
    if (gpu_ms >= 0) { g_dyn_gpu_sum += gpu_ms; g_dyn_gpu_n++; }
    if (g_dyn_n < 30) return;  // decide every ~half second
    double avg_dt = g_dyn_dt_sum / g_dyn_n, avg_gpu = g_dyn_gpu_n ? g_dyn_gpu_sum / g_dyn_gpu_n : -1;
    g_dyn_dt_sum = g_dyn_gpu_sum = 0;
    g_dyn_n = g_dyn_gpu_n = 0;
    if (now < g_dyn_cool_until) return;
    double prev = g_dyn;
    // With the GPU's time known, it alone decides: late images with the GPU at half its capacity (its governor a
    // moment behind a heavier view, a compile, the CPU) are not helped by fewer pixels - on the RP6 that changed the
    // resolution 46 times in 205 s of Route 1, a flash and a hitch each, with the GPU at 8 - 10 of 16.7 ms.
    bool late = avg_dt > target_ms * (17.4 / 16.666667);
    bool slow = avg_gpu >= 0 ? avg_gpu > target_ms * (DYN_GPU_HIGH / 16.666667) || (late && avg_gpu > avg_dt * DYN_GPU_SHARE) : late;
    // A change reallocates the render targets: one frame shows them half made (a flash), so it takes a second of
    // being slow (two windows in a row) to go down, and changes are 3 s apart at least (below).
    static int slow_n;
    slow_n = slow ? slow_n + 1 : 0;
    if (slow && slow_n < 2) return;
    if (slow) {
        slow_n = 0;
        double floor_ = g_settings.res_floor >= 0.5f && g_settings.res_floor <= 1.0f ? g_settings.res_floor : 0.5;  // (0: a build without the setting)
        g_dyn = fmax(floor_, g_dyn - (avg_dt > target_ms * (22.0 / 16.666667) ? 0.1 : 0.05));
        g_dyn_good = 0;
        if (now - g_dyn_last_raise < 10.0) g_dyn_probe_wait = fmin(g_dyn_probe_wait * 2, 120.0);  // raised too eagerly
        else if (now - g_dyn_last_raise > 120.0) g_dyn_probe_wait = 5.0;
        g_dyn_probe_at = now + g_dyn_probe_wait;
    } else if (g_dyn < 1.0) {
        g_dyn_good++;
        // with GPU timing: raise when there is clear headroom; without (Vulkan): probe upwards now and then
        // (with GPU timing, after a raise that had to be taken back, not again before probe_at: 10 s, 20, 40 ... 120)
        bool room = avg_gpu >= 0 ? avg_gpu < target_ms * (DYN_GPU_LOW / 16.666667) && !late && g_dyn_good >= 4 && now >= g_dyn_probe_at :
                                   now >= g_dyn_probe_at && g_dyn_good >= 2 * (int)g_dyn_probe_wait;
        if (room) { g_dyn = fmin(1.0, g_dyn + 0.05); g_dyn_good = 0; g_dyn_last_raise = now; g_dyn_probe_at = now + g_dyn_probe_wait; }
    }
    g_dyn = round(g_dyn * 20) / 20;
    if (g_dyn != prev) {
        g_dyn_cool_until = now + 3.0;
        LOG("[dynres] %.2f -> %.2f (frame %.1f ms, gpu %.1f ms)\n", prev, g_dyn, avg_dt, avg_gpu);
    }
}

double output_scale_dynamic_factor(void) { return g_dyn; }
// The render scale of the last presented frame (Cerulean's sidebar shows it as a resolution)
static double g_last_sx, g_last_sy;
void output_scale_last(double *sx, double *sy) { *sx = g_last_sx, *sy = g_last_sy; }

void output_scale(double dw, double dh, bool reshape_allowed, double now, double gpu_ms, double content, OutScale *o) {
    double fit = fmin(dw / 1920.0, dh / 1080.0);
    // lines of the game's image per target line at 1x: the choices below are for the image, the scale for its targets
    double per_line = content > 0.05 && content <= 1.0 ? 1.0 / content : 1.0;
    static double forced = -1, wide_test = -1;
    if (forced < 0) forced = getenv("LARECOMP_SCALE") ? atof(getenv("LARECOMP_SCALE")) : 0;
    if (wide_test < 0) wide_test = getenv("LARECOMP_WIDE_TEST") ? atof(getenv("LARECOMP_WIDE_TEST")) : 0;
    double shape = wide_test > 0 ? wide_test : (dw / dh) / (16.0 / 9.0);
    bool reshape = reshape_allowed && fabs(shape - 1.0) > 0.005;
    if (!reshape) shape = 1.0;
    // render height in units of the Switch's 1080 lines
    double h;
    int mode = g_settings.res_mode;
    if (forced > 0) h = forced;
    // FSR 3.1: the window's resolution divided by its preset's ratio (the launcher's choice does not apply)
    else if (g_settings.upscaler == UPSCALE_FSR3) h = (reshape ? dh / 1080.0 : fit) / settings_fsr3_ratio() * per_line;
    else if (g_settings.res_height > 0) h = g_settings.res_height / 1080.0 * per_line;  // (the launcher's choice)
    else if (mode >= 1 && mode <= 8) h = mode;
    else {
        h = (reshape ? dh / 1080.0 : fit) * per_line;  // Match display
        // Cerulean's Handheld profile: the Switch's handheld screen, 720 lines at most (scaled up to the display)
        if (g_settings.handheld) h = fmin(h, 720.0 / 1080.0 * per_line);
        static int was_dynamic = -1;
        if ((mode == RES_DYNAMIC) != was_dynamic) {  // (switched on again: from the full resolution, a fresh window)
            if (mode == RES_DYNAMIC && was_dynamic == 0) g_dyn = 1.0, g_dyn_target_ms = 0, g_dyn_probe_wait = 5.0;
            was_dynamic = mode == RES_DYNAMIC;
        }
        if (mode == RES_DYNAMIC) {
            extern bool fps60_enabled(void), fps60_world(void), fps60_menu(void);
            extern int fps60_rate(void);
            double budget = !fps60_enabled() ? 33.333333 : fps60_world() ? 1000.0 / fps60_rate() : (fps60_menu() && g_settings.frame_gen) ? 16.666667 : 33.333333;
            dyn_update(now, gpu_ms, budget);
            h *= g_dyn;
        }
        else if (mode == RES_Q75) h *= 0.75;
        else if (mode == RES_Q25) h *= 0.25;
        else if (mode == RES_Q50) h *= 0.5;
    }
    h = fmax(h, 0.1);  // (.25x of a small window)
    double sx = h * shape, sy = h;
    double cap = fmin(MAX_TEX / (1920.0 * sx), MAX_TEX / (1080.0 * sy));
    if (cap < 1.0) { sx *= cap; sy *= cap; }
    o->sx = sx; o->sy = sy; o->shape = shape;
    g_last_sx = sx / per_line, g_last_sy = sy / per_line;
    // where the image goes in the window: fills it when reshaped, else a fitted 16:9 box
    if (reshape) { o->vw = dw; o->vh = dh; }
    else { o->vw = 1920.0 * fit; o->vh = 1080.0 * fit; }
    if (wide_test > 0) {
        double f2 = fmin(dw / (1920.0 * wide_test), dh / 1080.0);
        o->vw = 1920.0 * wide_test * f2; o->vh = 1080.0 * f2;
    }
    o->vx = (dw - o->vw) / 2; o->vy = (dh - o->vh) / 2;
}
