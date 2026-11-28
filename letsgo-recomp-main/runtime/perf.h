// Frame-time plumbing for handhelds (runtime/perf_android.c; no-ops on other platforms):
//  - thread names, so profilers and `top -H` show what each thread is;
//  - the display's vsync clock (AChoreographer), for pacing on the panel's own grid;
//  - an ADPF performance hint session (APerformanceHint) for the game's present thread and the render thread: the
//    scheduler sizes CPU clocks to the frame's real work instead of guessing (steadier frame times, less heat);
//  - thermal headroom / status and the GPU's clock, load and temperature, sampled a few times a second;
//  - the panel's refresh rate (the window's preferred display mode).
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { PERF_GAME, PERF_RENDER, PERF_ROLES };

void perf_thread_name(const char *name);  // (at most 15 characters are kept)
uint64_t perf_now_ns(void);               // CLOCK_MONOTONIC, the clock of the vsync grid and of display timing
uint64_t perf_thread_cpu_ns(void);        // the calling thread's CPU time

// The panel's last vsync and its period (CLOCK_MONOTONIC ns); false until the clock has seen a few vsyncs.
bool perf_vsync_grid(uint64_t *last_ns, uint64_t *period_ns);
// Display-locked pacing on (FIFO, whole-vsync periods, display times): Android default; debug.lgpe.pace=0 turns it off.
bool perf_pace_locked(void);

// ADPF: the calling thread does `role`'s frame work; perf_frame_work reports its CPU time for this frame (render role:
// the frame's report goes to the session, with the larger of the two). perf_set_target: the frame period.
void perf_hint_join(int role);
void perf_frame_work(int role, uint64_t cpu_ns);
void perf_set_target(uint64_t period_ns);

typedef struct {
    int gpu_mhz;        // -1: unknown
    int gpu_busy_pct;
    int gpu_temp_c;
    int thermal_status; // AThermal: 0 none .. 6 shutdown, -1 unknown
    float headroom;     // AThermal forecast for 10 s (1.0 = throttling), NaN unknown
    int cpu_big_mhz;    // the prime core's clock
} PerfSample;
void perf_sample(PerfSample *s);

void perf_set_refresh_hz(int hz);  // 0: leave the system's choice
void perf_init(void);              // once the window exists (vk device creation)
