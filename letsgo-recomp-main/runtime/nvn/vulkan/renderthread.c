// The render thread (LARECOMP_RENDER_THREAD): the game's calls into the backend (command lists, presents, texture
// destruction) are queued in the order the game made them and run on one thread of ours, so the game thread goes on with
// the next frame while the Vulkan commands of this one are recorded (docs/PESQUISA-GPU.md: without the backend's work the
// game's chain runs at ~160 fps, with it at ~90).
//
// What the console's contract gives us: after nvnQueueSubmitCommands the game may not touch what the lists use until a
// fence says the GPU is done, so running the lists later changes nothing it can see. The rest is kept in order here:
//  - fences are tickets (the jobs queued so far): nvnSyncWait waits for the render thread to pass its ticket and then for
//    the GPU submission it ended with, not for everything queued since (that would put the game thread right back in
//    step with the render thread);
//  - what the game writes to memory the GPU reads (backend_pool_written) is stamped on each list, so a list sees the writes
//    made before it was submitted and no later ones (textures.c dirty_check);
//  - destroying a texture runs on this thread, after the lists queued before it (rt_call);
//  - the counters the game and the scripted tests see (renderer_game_frame) count the presents it has made; the backend's
//    own (renderer_present_count) count the ones it has shown.
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "../../rt.h"
#include "../../settings.h"
#include "../nvn.h"

void vk_wait_seq(uint64_t seq);                    // exec.c
uint64_t renderer_fence_seq(void);                 // exec.c: GPU submissions so far (the one being filled included)
void renderer_wait_seq(uint64_t seq);              // exec.c
uint64_t backend_dirty_seq(void);                  // textures.c
void backend_set_dirty_limit(uint64_t seq);        // textures.c
uint64_t renderer_present_count(void);             // device.c: presents shown
void input_frame(uint64_t frame);                  // hle/input.c
void fnprof_frame(uint64_t frame);                 // fnprof.c
void reboot_test_frame(uint64_t frame);            // main.c
bool vk_pending_next(uint64_t *due);               // device.c: the next scheduled image's time (false: none)
void vk_pending_run(bool all);                     // device.c: show the scheduled images due by now
void vk_pending_drop(void);                        // device.c: forget them (a reboot)
void renderer_submit(void);                        // exec.c: the open submission to the GPU now
uint32_t fadefx_stamp(void);                       // hle/fadefx.c
void fadefx_exec(uint32_t state);

// Each command list's work goes to the GPU when its job has run, not with the next present's. Recorded and left in the
// open submission, a frame's lists reached the GPU only once the game presented the frame - and the game, before that,
// waited on its fences (the frame before's work, ~7 ms a frame on Route 1): the CPU and the GPU took turns, the GPU idle
// ~3 ms a frame, 83 % busy at 55 fps, so its governor never clocked it up. A fence also named that open submission, so
// waiting on it waited for the ones before only. debug.lgpe.list_submit=0 (live): as before.
static bool list_submit_on(void) {
    static bool on = true;
#ifdef __ANDROID__
    static uint64_t at;
    if (++at % 64 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.list_submit", v);
        on = v[0] != '0';
    }
#endif
    return on;
}

// A game fence is passed once the render thread has run its job and submitted that work (list_submit), not once the GPU
// has run it. What the GPU reads of the game's memory is copied while a list is recorded (constants, vertex and index
// data on the copy thread - drained before each submission -, texture uploads into staging), and on Android nothing of
// it is written back (no host-memory import: storage buffers are read-only copies; texture readbacks and buffer copies
// that need the GPU's results wait for it inside the job). So once recorded and submitted, the game may reuse its memory.
// Each frame the game waits on the fence of the frame it just presented (Route 1: ~6 ms a frame, the GPU's time): with
// the render thread between it and the GPU, the two took turns (Route 1 by hand, RP6: the game's GPU waits went from ~6
// ms a frame to none). debug.lgpe.fence_cpu=0 (live): wait for the GPU, as before.
static bool fence_cpu_on(void) {
    static bool on = true;
#ifdef __ANDROID__
    static uint64_t at;
    if (at++ % 64 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.fence_cpu", v);
        on = v[0] != '0';
    }
#endif
    return on;
}

enum { RJ_EXEC, RJ_PRESENT, RJ_CALL };
typedef struct {
    int kind;
    uint64_t handle, dirty;
    NvnTexture *tex;
    int crop[4];  // (RJ_PRESENT: the window crop when it was presented)
    void (*fn)(void *);
    void *arg;
    volatile int *done;
    uint32_t fx;  // runtime/fadefx.h: the transition's state when the list was submitted
} Job;

#define QN 256       // jobs queued at most (the game thread waits when it is full)
#define MAX_PRESENTS 2  // presents queued at most: the game runs up to two frames ahead of what the window shows
static Job queue[QN];
static unsigned qhead, qtail;
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t c_work = PTHREAD_COND_INITIALIZER, c_done = PTHREAD_COND_INITIALIZER;
static uint64_t enq, fin;              // tickets: jobs queued / finished
static uint64_t seq_after[1024];       // the GPU submission count after each finished job (by ticket)
static uint64_t pres_at[1024];         // (research, debug.lgpe.fence_trace: presents queued when each job was, by ticket)
static uint64_t pres_enq, pres_fin;
static uint64_t game_frames;
static bool started, busy, dropping;
static __thread bool on_render_thread;
static pthread_t thread;

bool rt_active(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_RENDER_THREAD");
        on = e ? atoi(e) != 0 : g_settings.render_thread;  // (the environment wins over larecomp.ini)
        if (on) LOG("[rt] render thread on\n");
    }
    return on;
}
bool rt_on_render_thread(void) { return on_render_thread; }

uint64_t renderer_game_frame(void) {
    return rt_active() ? __atomic_load_n(&game_frames, __ATOMIC_RELAXED) : renderer_present_count();
}

static void run(Job *j) {
    switch (j->kind) {
    case RJ_EXEC:
        backend_set_dirty_limit(j->dirty);
        fadefx_exec(j->fx);
        backend_execute(j->handle);
        backend_set_dirty_limit(0);
        break;
    case RJ_PRESENT: backend_present(j->tex, j->crop); break;
    case RJ_CALL: j->fn(j->arg); break;
    }
}

// The images a present scheduled for later (frame interpolation: device.c vk_pending_*) are shown here when due:
// between jobs, or while waiting for one - the next frame's lists run meanwhile instead of waiting with them.
// A job runs to its end first, so an image can come up to one job late (a command list: well under a millisecond).
static void wait_work(void) {  // (holds lk; returns with a job queued)
    while (qhead == qtail) {
        uint64_t due;
        if (!vk_pending_next(&due)) { pthread_cond_wait(&c_work, &lk); continue; }
        uint64_t now = SDL_GetTicksNS();
        // Until it is due, slices of at most 1 ms with SDL's high-resolution timer, looking for work between them: a
        // timed wait on the condition (winpthreads) woke up to ~7 ms late, absolute or relative - the scheduled image
        // came with the next present instead (2x: shown in pairs, 15 / 2 ms apart instead of 8.3 / 8.3)
        pthread_mutex_unlock(&lk);
        if (due > now) SDL_DelayPrecise(due - now > 1000000 ? 1000000 : due - now);
        vk_pending_run(false);
        pthread_mutex_lock(&lk);
    }
}

static void *render_main(void *arg) {
    { extern void perf_thread_name(const char *); extern void perf_hint_join(int); perf_thread_name("lgpe-render"); perf_hint_join(1); }
    (void)arg;
    on_render_thread = true;
    crash_handler_install();
    pthread_mutex_lock(&lk);
    for (;;) {
        wait_work();
        Job j = queue[qhead % QN];
        busy = true;
        pthread_mutex_unlock(&lk);
        if (!dropping || j.kind == RJ_CALL) run(&j);  // (a reboot drops queued lists and presents, never a caller's call)
        if (!dropping && j.kind == RJ_EXEC && list_submit_on()) renderer_submit();
        if (!dropping) vk_pending_run(false);
        uint64_t seq = renderer_fence_seq();
        pthread_mutex_lock(&lk);
        qhead++;
        fin++;
        seq_after[fin & 1023] = seq;
        if (j.kind == RJ_PRESENT) pres_fin++;
        if (j.done) *j.done = 1;
        busy = false;
        pthread_cond_broadcast(&c_done);
    }
    return NULL;
}

// Waits on c_done for up to 5 ms (the caller holds lk); false once a reboot is stopping the guest threads.
static bool wait_done(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 5000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_cond_timedwait(&c_done, &lk, &ts);
    return !g_rt_unwind;
}

// Queues a job; returns its ticket (0: not queued, a reboot is stopping the guest threads).
static uint64_t push(Job j) {
    pthread_mutex_lock(&lk);
    if (!started) {
        started = true;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 64ull << 20);
        pthread_create(&thread, &attr, render_main, NULL);
        pthread_attr_destroy(&attr);
    }
    while (qtail - qhead >= QN)
        if (!wait_done()) { pthread_mutex_unlock(&lk); return 0; }
    queue[qtail % QN] = j;
    qtail++;
    uint64_t t = ++enq;
    pres_at[t & 1023] = pres_enq;
    pthread_cond_signal(&c_work);
    pthread_mutex_unlock(&lk);
    return t;
}

void rt_submit(uint64_t handle) {
    if (!rt_active()) { fadefx_exec(fadefx_stamp()); backend_execute(handle); return; }
    Job j = {.kind = RJ_EXEC, .handle = handle, .dirty = backend_dirty_seq(), .fx = fadefx_stamp()};
    nvn_list_submitted(handle, push(j));  // (the fences recorded in it: this job's)
}

// Game thread: the frame's present. The window shows it when the render thread gets there; the game's own bookkeeping that a
// present used to run at its end (scripted input, function profile, reboot tests) happens here, in the game's order.
void rt_present(NvnTexture *t, const int crop[4]) {
    if (!t) return;
    if (!rt_active()) { backend_present(t, crop); return; }
    // Frame interpolation replays the frame's command lists at its present (exec.c vk_interp_replay): the game may not
    // write them again for the frame after the next until then, so it runs one present ahead instead of two (with two,
    // its next-but-one frame went into the memory being replayed: a crash in the replay)
    extern bool vk_interp_enabled(void);
    int ahead = vk_interp_enabled() ? 1 : MAX_PRESENTS;
    pthread_mutex_lock(&lk);
    while (pres_enq - pres_fin >= (uint64_t)ahead)
        if (!wait_done()) { pthread_mutex_unlock(&lk); return; }
    pres_enq++;
    pthread_mutex_unlock(&lk);
    Job j = {.kind = RJ_PRESENT, .tex = t};
    memcpy(j.crop, crop, sizeof j.crop);
    push(j);
    uint64_t n = __atomic_add_fetch(&game_frames, 1, __ATOMIC_RELAXED);
    input_frame(n);
    fnprof_frame(n);
    reboot_test_frame(n);
}

// Runs fn(arg) on the render thread, after everything queued before it, and returns when it is done.
void rt_call(void (*fn)(void *), void *arg) {
    if (!rt_active() || on_render_thread) { fn(arg); return; }
    volatile int done = 0;
    Job j = {.kind = RJ_CALL, .fn = fn, .arg = arg, .done = &done};
    if (!push(j)) { return; }  // (a reboot: the call is dropped with the guest thread's work)
    pthread_mutex_lock(&lk);
    while (!done) pthread_cond_wait(&c_done, &lk);  // (the render thread never waits for the game: this ends)
    pthread_mutex_unlock(&lk);
}

// Runs fn(arg) on the render thread after everything queued before it, without waiting for it (the game thread goes
// on). false: not queued (no render thread, or a reboot is stopping the guest threads) - the caller does it itself.
bool rt_post(void (*fn)(void *), void *arg) {
    if (!rt_active() || on_render_thread) return false;
    Job j = {.kind = RJ_CALL, .fn = fn, .arg = arg};
    return push(j) != 0;
}

// Everything queued so far has run.
void rt_drain(void) {
    if (!rt_active() || on_render_thread) return;
    pthread_mutex_lock(&lk);
    uint64_t target = enq;
    while (fin < target)
        if (!wait_done()) break;
    pthread_mutex_unlock(&lk);
}

uint64_t rt_fence_ticket(void) {
    pthread_mutex_lock(&lk);
    uint64_t t = enq;
    pthread_mutex_unlock(&lk);
    return t;
}

// The fence of a ticket: the render thread has passed it, and the GPU has run what it submitted up to there.
void rt_wait_ticket(uint64_t ticket, uint64_t *job_ns, uint64_t *gpu_seq) {
    if (!ticket) return;
    uint64_t start = job_ns ? SDL_GetTicksNS() : 0;
    pthread_mutex_lock(&lk);
    while (fin < ticket)
        if (!wait_done()) { pthread_mutex_unlock(&lk); return; }
    uint64_t seq = seq_after[ticket & 1023];
    pthread_mutex_unlock(&lk);
    if (job_ns) *job_ns = SDL_GetTicksNS() - start;
    if (gpu_seq) *gpu_seq = seq;
    if (fence_cpu_on() && list_submit_on()) return;  // (recorded and submitted: see fence_cpu_on)
    renderer_wait_seq(seq);
}

// Research (debug.lgpe.fence_trace): for a ticket, how many jobs and presents have been queued since it, and how many
// jobs the render thread still had to run when the wait began
void rt_ticket_info(uint64_t ticket, uint64_t *jobs_since, uint64_t *presents_since, uint64_t *jobs_left) {
    pthread_mutex_lock(&lk);
    *jobs_since = enq - ticket;
    *presents_since = pres_enq - pres_at[ticket & 1023];
    *jobs_left = ticket > fin ? ticket - fin : 0;
    pthread_mutex_unlock(&lk);
}

// Reboot (backend_reset, the guest threads stopped): the queued work belongs to the game that is going away.
void rt_reset(void) {
    if (!started) return;
    pthread_mutex_lock(&lk);
    dropping = true;
    while (qhead != qtail || busy) pthread_cond_wait(&c_done, &lk);
    dropping = false;
    pres_enq = pres_fin = 0;
    pthread_mutex_unlock(&lk);
    vk_pending_drop();
    __atomic_store_n(&game_frames, renderer_present_count(), __ATOMIC_RELAXED);
}
