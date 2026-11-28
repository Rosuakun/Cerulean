// 60 fps (experimental): the world and the menus at 60, battles and captures as the game made them (30). 120 (more
// experimental): the world at 120 the same way (G[1] = 8.33 ms), menus still 30 with the in-between image (60).
// The F12 menu switches the rate while the game runs (fps60_present, on the game thread: hooks added then).
//
// The game keeps a table of frame durations G (main+0xf7eeb8: 16.67 ms, 33.33 ms, 50 ms, ...; read through the pointer
// at main+0x15fb438). The world's update step comes from G[1] through the accessor f_7000039600; menus, battles and
// captures count their own frames, so at 60 fps they run twice as fast (docs/PESQUISA-60FPS.md). A community "60 FPS"
// patch changes G[1] for every reader; here:
//  - the animation systems take "elapsed time" as a fixed 33.33 ms per update and divide it by G[1] to get frames: the
//    time the accessor hands out is that elapsed time, so with 16.67 ms there they advance half a frame per update at
//    60 fps - right, by time (menus, the world's animations);
//  - battles and captures also count integer frames of their own: they keep the game's 33.33 ms and 30 fps (the entry
//    points of both scenes, mapped in docs/MODO-BATALHA.md, switch to it until the world's update runs again).
// Scenes move from the 30 fps side to the 60 fps side one at a time, once their frame counters are fixed.
//
// LARECOMP_FPS60=1 turns it on (settings: fps = 60). LARECOMP_G1_READERS="<addr>[,<addr>...]" (research): G[1] is
// 16.67 ms only while those functions run, to find which readers a speed comes from.
#include <stdatomic.h>
#include <stdbool.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "../hle.h"
#include "../settings.h"

void rt_register_fnhook(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));  // runtime/fnhook.c
uint64_t rt_addr(uint64_t eevee);  // runtime/fnhook.c: an Eevee 1.0.0 address in the running build (0: not known there)
void rt_call_original(Cpu *c, uint64_t addr);
uint64_t renderer_game_frame(void);

#define G1_ADDR GUEST_ADDRESS(0x7000f7eec0ull)  // G[1]: 33333334 ns
#define G1_ORIGINAL 33333334u
#define G1_60HZ 16666667u
static uint32_t g_g1 = G1_60HZ;  // the world's step: 16.67 ms (60 fps) or 8.33 ms (120)
// The step for a rate, rounded up as the game's own 33333334 is: the animation timers add rate x step in float, and a
// step a hair short (1e9 / 60 = 16666666 ns) left them just below a whole frame - 39.99999 instead of 40 - so a looping
// one turned over one update late, and on that update the walking animation added nothing to the player's position: a
// step lost, then a double one, once per stride (the world's "little jumps" walking at 60 fps; 30 fps lands on 40).
static uint32_t g1_for(int rate) { return (uint32_t)((1000000000u + (uint32_t)rate - 1) / (uint32_t)rate); }
static int g_rate = 60;
// The world's step for the next update: g_g1 at full rate; after a frame that took longer, a whole multiple of it, so
// the game keeps its speed through dips (a 33 ms frame gets a 33.33 ms step - what the game itself does at 30 fps).
// Whole vsyncs of the panel only - what an image can be shown for: 16.67 / 33.33 ms at 60 Hz, 16.67 / 25 / 33.33 at
// 120 Hz - so the animation timers stay on the quarter-frame grid the rounding note above needs, and the largest step
// is the game's own 33.33 ms. The time lost is read off the pacing grid (world_step, below), so on a 60 Hz panel a run
// of 25 ms frames alternates 1 and 2 steps. debug.lgpe.varstep=0 (live) / LARECOMP_FPS60_VARSTEP=0: the fixed step.
static uint32_t g_step = G1_60HZ;
static unsigned long g_n_double, g_n_steps;  // (research: updates given more than one step / all, logged every 5 s)
#define FIELD_UPDATE GUEST_ADDRESS(0x70002f8bb0ull)  // the world's update, every frame while it runs
#define G_ACCESSOR GUEST_ADDRESS(0x7000039600ull)    // G[index]: the world's step comes through here

static bool g_on;
static bool g_world = true;             // 60 fps now (not inside a battle or a capture)
static bool g_all60;                    // LARECOMP_FPS60=2
static bool g_special;                  // a battle or a capture started and the world hasn't updated since
#define ENCOUNTER_SCENE GUEST_ADDRESS(0x700028ef70ull)  // creates the capture scene (x0 = the encounter object)
#define BATTLE_START GUEST_ADDRESS(0x700028bb60ull)     // copies the battle's configuration

static long g_scene_start = -1;  // research: the present a capture began in (LARECOMP_SHOT_REL)
long fps60_scene_start(void) { return g_scene_start; }
static int scene_start_hook(Cpu *c, uint64_t addr) {
    if (g_scene_start < 0) {
        g_scene_start = (long)renderer_game_frame();
        LOG("[fps60] scene start %ld (f_%llx)\n", g_scene_start, (unsigned long long)addr);
    }
    (void)c, (void)addr;
    return 0;
}

static bool g_scene;  // inside a battle or a capture (until the world updates again)
static bool g_capture;  // that scene is a capture (ENCOUNTER_SCENE)
static int g_scene60;  // LARECOMP_FPS60_SCENE (below): 1 battles, captures and menus; 2 everything but the world too (cutscenes)
static bool g_nonworld;  // (the world didn't update in the last frame: at 2 always - a menu, a cutscene, the title, loading; at 1 with a menu open)
// A menu is open: a scene runs on a scene stack other than the field's. The X menu (vtable main+0x15ab420) and the save
// screen (+0x15b0d20) each come as their own scene on that second stack; the field's stack keeps the field scene
// (+0x154c978) under them. A cutscene stops the world without a scene there (Odin 3, debug.lgpe.stacklog, 2026-11-22).
// Both 1.0.0 builds (data: the same address in each).
#define FIELD_SCENE_VT GUEST_ADDRESS(0x700154c978ull)
static uint64_t g_field_stack;
static volatile bool g_menu_open;
// Not before the world's first update (the title, its Pikachu sequence, the intro): that runs on a path the holds below
// don't reach (the scene stack is empty there), so it ran twice per tick - Pikachu covering ground at twice the pace
// of his animations. At 30 there, as the game made it.
static bool g_played;  // (below)
static bool scene60_now(void) { return g_scene60 && g_on && g_rate == 60 && g_played && (g_scene || g_nonworld); }
// Which updates of such a scene run its logic: by the time shown, not by counting - one tick per 33.3 ms. At a steady 60
// that is every other update; when the images take longer (the title's sequence: ~42 a second on a Snapdragon 8 Gen 2)
// more of them do, so the game keeps its speed. g_half: this update has no logic. g_scene_g1: the animations' step
// for this update - the half tick, or what is left of the whole one when the update before ran the logic too.
static bool g_half, g_was_half;
static double g_tick_acc;
static uint32_t g_scene_g1;

// The frame counters a scene's timeline runs on (tools/patches.py) step on every other update at 60 fps: 1 = step now.
// Research (LARECOMP_FPS60_STATS=1): once a second, what the game did: presents, world updates (FIELD_UPDATE), reads of G through
// the accessor, and how many times the scene counters (tools/patches.py) were offered a step / allowed to take it.
static bool g_stats;
static unsigned long g_n_world, g_n_acc, g_n_tick_ask, g_n_tick_do;
int rt_scene_tick(void) {
    int r = scene60_now() ? !g_half : !(g_all60 && g_scene && (renderer_game_frame() & 1));
    g_n_tick_ask++, g_n_tick_do += r;
    return r;
}

// Every battle / capture and the world's return after it, in the log ("[scene]"; tools/capture_loop.py reads them) and for
// the scripted input (LARECOMP_INPUT_LOOP holds still for a while after the world comes back: input.c)
static bool g_mark_scene;
static long g_world_back = -1;
long fps60_world_back(void) { return g_world_back; } bool fps60_in_scene(void) { return g_mark_scene; }
static int scene_hook(Cpu *c, uint64_t addr) {
    scene_start_hook(c, addr);  // (one hook per address: this one also marks the start for LARECOMP_SHOT_REL)
    if (!g_mark_scene) { g_mark_scene = true; LOG("[scene] start %llu (f_%llx)\n", (unsigned long long)renderer_game_frame(), (unsigned long long)addr); }
    g_scene = true;
    { extern uint64_t rt_addr(uint64_t eevee); g_capture = addr == rt_addr(ENCOUNTER_SCENE); }
    if (g_all60) return 0;  // LARECOMP_FPS60=2: battles and captures at 60 too (their counters halved)
    g_special = true;
    (void)c, (void)addr;
    return 0;
}

// A battle the game starts without BATTLE_START: the wild battles mode builds it through the static battles' process
// (runtime/hle/wildbattle.c), which never calls it. Without this it counted as a menu and got in-between images.
void fps60_scene_begin(void) {
    g_scene = true;
    if (!g_all60) g_special = true;
}

static bool g_field_ran;  // the world's update ran since the last present
static bool g_played;     // the world has updated at least once (before: the controller screen, the title, loading)
static volatile uint64_t g_world_frame;  // the present the world last updated in (fps60_world_frame)
static int field_hook(Cpu *c, uint64_t addr) {
    g_n_world++;
    g_world_frame = renderer_game_frame();
    if (g_mark_scene) { g_mark_scene = false; g_world_back = (long)renderer_game_frame(); LOG("[scene] world again %ld\n", g_world_back); }
    g_field_ran = true;
    if (!g_played) LOG("[scene] the world's first update at present %llu (the title screen is over)\n", (unsigned long long)renderer_game_frame());
    g_played = true;
    g_special = false;
    g_scene = g_capture = g_nonworld = false;
    (void)c, (void)addr;
    return 0;  // (the game's function runs as usual)
}

// The frame-step timers (the accessor's x0): entries of 16 bytes, step i at +0x10 + 16 i (setter f_7000039620)
static uint64_t g_timers;
uint64_t fps60_timers(void) { return g_timers; }  // (runtime/hle/fps60_research.c)

// G[1] at 60 Hz for the duration of f: the world's step; any other scene keeps the game's value.
static int accessor_hook(Cpu *c, uint64_t addr) {
    volatile uint32_t *g1 = (volatile uint32_t *)(uintptr_t)G1_ADDR;
    g_n_acc++;
    g_timers = c->x[0];
    if (!g_on || !g_world) return 0;
    *g1 = scene60_now() && g_scene_g1 ? g_scene_g1 : g_step;
    rt_call_original(c, addr);
    *g1 = G1_ORIGINAL;
    return 1;
}

static int g1_reader_hook(Cpu *c, uint64_t addr) {
    volatile uint32_t *g1 = (volatile uint32_t *)(uintptr_t)G1_ADDR;
    *g1 = G1_60HZ;
    rt_call_original(c, addr);
    *g1 = G1_ORIGINAL;
    return 1;
}

// Research (LARECOMP_FPS60_LOG=1): the frame-rate setting object the animation systems index G with (main+0x15fab08
// holds a pointer to a pointer to it; +0x88 is the index), once a second.
static void log_index(void) {
    static uint64_t last;
    uint64_t f = renderer_game_frame();
    if (f - last < 60) return;
    last = f;
    const uint64_t *slot = (const uint64_t *)(uintptr_t)(GUEST_ADDRESS(0x7000000000ull) + 0x15fab08);
    const uint64_t *obj = (const uint64_t *)(uintptr_t)*slot;
    if (!obj || (uint64_t)(uintptr_t)obj < GUEST_ADDRESS(0x7000000000ull)) return;
    const uint64_t *real = (const uint64_t *)(uintptr_t)*obj;
    if (!real || (uint64_t)(uintptr_t)real < GUEST_ADDRESS(0x7000000000ull)) return;
    LOG("[fps60] present %llu: frame-rate index %d (G[idx] = %u)\n", (unsigned long long)f, *(const int32_t *)((const uint8_t *)real + 0x88),
        *(const uint32_t *)(uintptr_t)(GUEST_ADDRESS(0x7000f7eeb8ull) + 8ull * (uint32_t)*(const int32_t *)((const uint8_t *)real + 0x88)));
}

bool fps60_enabled(void) { return g_on; }
int fps60_rate(void) { return g_rate; }  // the world's frame rate while on: 60 or 120
// The duration of a frame now (runtime/nvn/objects.c pacing, output_scale.c dynamic resolution): the world's at its
// rate, the rest at the game's 30
uint64_t fps60_period_ns(void) { return g_on && g_world ? 1000000000ull / (uint64_t)g_rate : 33333333ull; }
bool fps60_world(void) { return g_world; }
// A menu (the Pokédex, the bag...): the world stopped and no battle or capture runs. Logic at 30, shown at 60 with the
// in-between image (runtime/nvn/vulkan/exec.c); battles and captures get none (tried, left out: docs/HISTORICO.md 46).
bool fps60_menu(void) { return g_on && g_played && !g_world && !g_special; }
// What the game shows, for the touch controls' d-pad (runtime/hle/dpad_context.c), at any frame rate: a battle (not a
// capture), a scene on a stack other than the field's (a menu), and the present the world last updated in (0: not yet).
bool fps60_battle(void) { return g_scene && !g_capture; }
bool fps60_menu_scene(void) { return g_menu_open; }
uint64_t fps60_world_frame(void) { return g_world_frame; }
// Before the world's first update this boot: the logos, the title screen (the logo with Pikachu or Eevee), loading
// (runtime/nvn/vulkan/exec.c: SSAO at half its intensity, as in cutscenes)
bool game_title(void) { return !g_played; }

// At each present (before its pacing): was this a world frame?
void fps60_probe_present(void);
int rt_present_interval(void);
// ---- the player's walking at 60 / 120 fps
// The player moves by the walking animation's root motion (time-based: right at any rate) plus, once per world update,
// an offset of its own (MOVE_FN: position += facing x a vector x one of the movement component's parameters +0x70 /
// +0x74 / +0x78, by the stick's state - -2 cm at a run, sized for a 33.3 ms update). Per update, not per second: at 30
// fps it takes 60 cm/s off the animation's 450.8 (391 cm/s), at 60 fps 120 (331), at 120 fps 240 (211) - the player
// walked at 85 % and 53 % of the speed (measured with tools/walk_speed.sh; found with LARECOMP_WATCH_LIKE / memwatch.c:
// the writes to the player's position, in order). The same function turns the player toward the stick with a slerp
// (SLERP_FN) of t = 0.5 per update: twice / four times as fast at 60 / 120. While it runs in the world at 60 / 120 fps,
// the parameters are scaled by the step's share of 33.3 ms and the slerp's t becomes 1 - (1 - t)^share: per second,
// what the game does at 30. Eevee 1.0.0's addresses (Pikachu's: runtime/fnhook.c, tools/addrmap.py).
#define MOVE_FN GUEST_ADDRESS(0x700021b720ull)
#define SLERP_FN GUEST_ADDRESS(0x700020b810ull)
static __thread bool t_in_move;
static __thread float t_move_k;
static int move_hook(Cpu *c, uint64_t addr) {
    float k = g_on && g_world ? (float)g_step / (float)G1_ORIGINAL : 1.0f;
    if (k >= 0.999f || c->x[0] < GUEST_ADDRESS(0x7000000000ull)) return 0;  // (the game's own step: as it is)
    float *p = (float *)(uintptr_t)(c->x[0] + 0x70), was[3] = {p[0], p[1], p[2]};
    for (int i = 0; i < 3; i++) p[i] = was[i] * k;
    t_in_move = true, t_move_k = k;
    rt_call_original(c, addr);
    t_in_move = false;
    for (int i = 0; i < 3; i++) p[i] = was[i];
    return 1;
}
static int slerp_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!t_in_move) return 0;
    float t;
    memcpy(&t, &c->v[0], 4);
    if (t > 0 && t < 1) {
        t = 1.0f - powf(1.0f - t, t_move_k);
        memcpy(&c->v[0], &t, 4);
    }
    return 0;  // (the slerp runs with that t)
}
// ---- research: game-driven in-between frames in captures (LARECOMP_FPS60_SCENE=1, larecomp.env on Android)
// The capture runs the loop at 60 like the world (G[1] = 16.67 ms through the accessor: what advances by time takes
// half a step per update) while its logic runs on every other update only, so its frame counters keep 30 a second:
//  - the scene stack's update (f_7000039af0: the top scene, state +0x68 1 = Init polled, 2 = running: vtable +0x40 - the capture
//    minigame's own update, f_70007c88d0; the world's field scene is another stack's top) is skipped for that scene;
//  - so is every process's run (f_700013a1d0: state +0x6c 0 Init, 1 Update - vtable +0x48, 1 when it is over -,
//    2 over; returns 0 while it runs): the encounter's event process (f_700031c1a0);
//  - and the three scene timeline counters (rt_scene_tick).
// The other update draws the scene again with the animations half a frame on. Eevee 1.0.0's addresses (the function
// names in these notes are Pikachu 1.0.0's, where the research was done; runtime/fnhook.c has the pairs).
#define PROC_RUN GUEST_ADDRESS(0x700013a200ull)
// (Eevee 1.0.0 and Pikachu 1.0.0 only: Eevee 1.0.2's table lacks these hooks)
static bool full_build(void) { extern bool rt_game_build_full(void); return rt_game_build_full(); }
#define SCENE_STACK GUEST_ADDRESS(0x7000039af0ull)
static unsigned long g_n_cap, g_n_cap_skip;
static int g_charlog;  // (research: debug.lgpe.charlog, below)
static bool half_update(void) { return scene60_now() && g_half; }
bool fps60_half_update(void) { return half_update(); }  // (runtime/hle/input.c: the pad held over it)
bool fps60_scene60_active(void) { return scene60_now(); }  // (runtime/nvn/vulkan/exec.c: objects the logic moves, smoothed)
static int proc_run_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!full_build()) return 0;
    uint32_t state = *(volatile uint32_t *)(uintptr_t)(c->x[0] + 0x6c);
    if (!half_update() || state >= 2) return 0;
    c->x[0] = 0;  // ("still running")
    return 1;
}
// The battle camera stepped 1, 2 or 3 sixtieths of its sweep per logic update instead of 2 (about half the steps;
// 0 / 1 / 2 at 30). Each update the main thread runs the game's task list (f_7000020c80, right after the step accessor:
// the callbacks that read the frame-step timers and move what runs on them) while a worker starts the scene stack's
// update; the battle's camera controller in it read that state before or after this update's advance, depending on
// which thread got there first (the stack started ~0.30 - 0.75 ms after the accessor; the list ran 0.47 - 1 ms). So on
// an update with logic the stack's update waits for the list to have returned in this update, at most 2 ms (RP6,
// 2026-11-17: uneven steps 46 - 53 % -> 1 - 2 %, no wait reached the limit; the stack starts ~0.1 ms later).
// debug.lgpe.stackwait=0 (live) / LARECOMP_FPS60_STACKWAIT_OFF=1: not waited (to compare). Eevee 1.0.0's address (the same in Pikachu 1.0.0).
#define TASKLIST GUEST_ADDRESS(0x7000020c80ull)
static volatile uint64_t g_tl_in_p = ~0ull, g_tl_out_p = ~0ull;  // (the present the list last started / returned in)
static int tasklist_hook(Cpu *c, uint64_t addr) {
    if (!full_build()) return 0;
    __atomic_store_n(&g_tl_in_p, renderer_game_frame(), __ATOMIC_RELEASE);
    rt_call_original(c, addr);
    __atomic_store_n(&g_tl_out_p, renderer_game_frame(), __ATOMIC_RELEASE);
    return 1;
}
static bool stackwait_on(void) {
#ifdef __ANDROID__
    static uint64_t at;
    static bool on = true;
    if (at++ % 60 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.stackwait", v);
        on = v[0] != '0';
    }
    return on;
#else
    return !getenv("LARECOMP_FPS60_STACKWAIT_OFF");
#endif
}
// The same race at 30 fps (every update has logic there): 0 / 1 / 2 steps in battle camera sweeps, seen on the Mali
// tablet (Galaxy Tab A11+, 2026-11-28: a repeated image then a double step, with every present on time), so the wait
// is made at 30 too. Not in the world at 60 or the scenes left at 30 while 60 fps is on (not measured there).
static void stack_wait(void) {
    bool logic = scene60_now() ? !g_half : !g_on;
    if (!logic || !full_build() || !stackwait_on()) return;
    uint64_t p = renderer_game_frame();
    if (__atomic_load_n(&g_tl_in_p, __ATOMIC_ACQUIRE) != p) return;  // (not started in this update: nothing to wait for)
    extern uint64_t plat_now_ns(void);
    uint64_t t0 = plat_now_ns();
    static unsigned long n_late;
    while (__atomic_load_n(&g_tl_out_p, __ATOMIC_ACQUIRE) != p)
        if (plat_now_ns() - t0 > 2000000ull) {
            if (n_late++ % 100 == 0) LOG("[fps60] the scene stack's wait for the task list reached 2 ms (%lu times)\n", n_late);
            break;
        }
}
// Research (debug.lgpe.stacklog=1, live): each scene stack's contents (depth, every scene's vtable and state, the
// stack's +0x64) whenever they change, with whether the world updated in the frame before - to tell a menu from a
// cutscene (both stop the world).
static void stack_log(uint8_t *m) {
    static int on;
    static uint64_t at;
#ifdef __ANDROID__
    if (at++ % 60 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.stacklog", v);
        on = v[0] == '1';
    }
#endif
    if (!on || !full_build()) return;
    static struct { uint64_t m, sig; } seen[8];
    uint64_t n = *(uint64_t *)(m + 0x108), sig = 0xcbf29ce484222325ull ^ n ^ ((uint64_t)*(uint32_t *)(m + 0x64) << 40);
    char buf[512];
    int len = 0;
    for (uint64_t i = 0; i < n && i < 8; i++) {
        uint8_t *s = (uint8_t *)(uintptr_t)((uint64_t *)(uintptr_t)*(uint64_t *)(m + 0x100))[i];
        if ((uint64_t)(uintptr_t)s < GUEST_LO || (uint64_t)(uintptr_t)s >= GUEST_HI) break;
        uint64_t tv = *(uint64_t *)s;
        uint32_t st = *(uint32_t *)(s + 0x68);
        sig = (sig ^ tv ^ ((uint64_t)st << 56)) * 0x100000001B3ull;
        len += snprintf(buf + len, sizeof buf - len, " [%llu] %llx st %u", (unsigned long long)i, (unsigned long long)(tv - GUEST_ADDRESS(0x7000000000ull)), st);
    }
    int k = 0;
    while (k < 8 && seen[k].m && seen[k].m != (uint64_t)(uintptr_t)m) k++;
    if (k == 8) k = 0;
    if (seen[k].m == (uint64_t)(uintptr_t)m && seen[k].sig == sig) return;
    seen[k].m = (uint64_t)(uintptr_t)m, seen[k].sig = sig;
    LOG("[stacklog] present %llu world %d: stack %llx +64 %u depth %llu:%s\n", (unsigned long long)renderer_game_frame(), (int)g_world,
        (unsigned long long)(uintptr_t)m, *(uint32_t *)(m + 0x64), (unsigned long long)n, buf);
}
static int scene_stack_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    stack_log((uint8_t *)(uintptr_t)c->x[0]);
    if (full_build()) {  // (which stack is the field's, and whether another one runs a scene: g_menu_open)
        uint8_t *sm = (uint8_t *)(uintptr_t)c->x[0];
        uint64_t sn = *(uint64_t *)(sm + 0x108);
        if (sn && sn < 64) {
            uint64_t s0 = ((uint64_t *)(uintptr_t)*(uint64_t *)(sm + 0x100))[0];
            if (s0 >= GUEST_LO && s0 < GUEST_HI && *(uint64_t *)(uintptr_t)s0 == FIELD_SCENE_VT) g_field_stack = (uint64_t)(uintptr_t)sm;
        }
        if (g_field_stack && (uint64_t)(uintptr_t)sm != g_field_stack) g_menu_open = sn > 0 && sn < 64;
    }
    stack_wait();
    if (scene60_now()) g_n_cap++;
    if (!half_update() || !full_build()) return 0;
    uint8_t *m = (uint8_t *)(uintptr_t)c->x[0];
    uint64_t n = *(uint64_t *)(m + 0x108);
    {   // (research, debug.lgpe.charlog: why a scene's stack is or isn't held - once a second)
        static uint64_t t_l, f_l;
        extern uint64_t plat_now_ns(void);
        uint64_t t = plat_now_ns();
        if (g_charlog && t - t_l > 1000000000ull) t_l = t, f_l = renderer_game_frame();
        if (g_charlog && renderer_game_frame() == f_l) {  // (every stack updated in that update)
            uint32_t s = 99;
            uint64_t tv = 0;
            if (n && n < 64) {
                uint8_t *tp = (uint8_t *)(uintptr_t)((uint64_t *)(uintptr_t)*(uint64_t *)(m + 0x100))[n - 1];
                s = *(uint32_t *)(tp + 0x68), tv = *(uint64_t *)tp;
            }
            LOG("[stack] present %llu: stack %llx +64 %u depth %llu top state %u (vtable %llx)\n", (unsigned long long)renderer_game_frame(),
                (unsigned long long)(uintptr_t)m, *(uint32_t *)(m + 0x64), (unsigned long long)n, s, (unsigned long long)tv);
        }
    }
    if (!*(uint32_t *)(m + 0x64) || !n) return 0;
    uint8_t *top = (uint8_t *)(uintptr_t)((uint64_t *)(uintptr_t)*(uint64_t *)(m + 0x100))[n - 1];
    uint32_t st = *(uint32_t *)(top + 0x68);
    if (st != 1 && st != 2) return 0;  // (Init polled - 1 - or running - 2 - at 30; 0 / 3 / 4 as the game does: without
                                        // the Init half the intro ran 10 updates ahead)
    *(uint32_t *)(m + 0x64) = 1;
    c->x[0] = 1;
    g_n_cap_skip++;
    return 1;
}

// The camera: the game moves it in its logic (every other update here), so it would step at 30. Its update
// (f_7000646070, x0 the camera: its view matrix at +0x60, column-major, its position at +0x250) runs every update; the
// render views (f_700067abf0) and each draw's constants copy them after it. The camera is shown half a tick late: in an
// update where it moved, the view halfway between where it was and where it is now is put in the camera after its
// update, and the real one back at the present (before the next update's logic reads it); the update after shows where
// it is - a move on every image, one 60th of a second behind. A cut (3 m or more, or the axes turned over ~25 degrees)
// is shown as it is. LARECOMP_FPS60_CAM_OFF=1: not done (to compare).
#define CAM_UPDATE GUEST_ADDRESS(0x70006460d0ull)  // (Pikachu 0x7000646070)
// What a move changes in the camera (measured): the view at +0x60, the view x projection at +0xe0 and the camera's
// world matrix at +0x220 (its position at +0x250) in the update it moves in; +0x120, the view x projection of the
// update before (for the motion vectors), one update later.
static const uint32_t g_cam_off[3] = {0x60, 0xe0, 0x220};
static struct {
    uint64_t cam, moved, seen;  // (seen: the last update it was followed in)
    float real[3][16], prev[3][16], half[3][16];
    bool have, cut, shown;  // (shown: the halfway matrices are in the camera until the present)
} g_cam[4];
static unsigned long g_cam_blends, g_cam_cuts;
static void cam_put_back(void) {
    for (int i = 0; i < 4; i++) {
        if (!g_cam[i].shown) continue;
        g_cam[i].shown = false;
        if (memcmp((void *)(uintptr_t)(g_cam[i].cam + 0x60), g_cam[i].half[0], 64)) continue;  // (the game wrote it since)
        for (int k = 0; k < 3; k++) memcpy((void *)(uintptr_t)(g_cam[i].cam + g_cam_off[k]), g_cam[i].real[k], 64);
    }
}
static int cam_update_hook(Cpu *c, uint64_t addr) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_FPS60_CAM_OFF") != NULL;
    uint64_t cam = c->x[0];
    if (!scene60_now() || off || cam < GUEST_ADDRESS(0x7000000000ull) || !full_build()) return 0;
    rt_call_original(c, addr);
    uint64_t f = renderer_game_frame() + 1;
    int slot = -1, freei = 0;
    for (int i = 0; i < 4; i++) {
        if (g_cam[i].have && g_cam[i].cam == cam) slot = i;
        if (!g_cam[i].have || (!g_cam[i].shown && g_cam[i].moved + 600 < f)) freei = i;
    }
    float *m[3];
    for (int k = 0; k < 3; k++) m[k] = (float *)(uintptr_t)(cam + g_cam_off[k]);
    if (slot < 0) {  // (a camera not seen before: remembered, shown as it is)
        slot = freei;
        g_cam[slot].cam = cam, g_cam[slot].have = true, g_cam[slot].moved = 0, g_cam[slot].shown = false, g_cam[slot].seen = f;
        for (int k = 0; k < 3; k++) memcpy(g_cam[slot].real[k], m[k], 64);
        return 1;
    }
    // Not followed in the update before (the world ran in between, where this isn't done: talking to someone stops
    // the world, and the camera had last been seen at the end of the conversation before - somewhere else on the
    // map, often under the 3 m of a cut): where it was then is no "before" for this image. Without this the first
    // image of a conversation was drawn from halfway back to that old place - one image of another view, the whole
    // screen jumping (RP6, 2026-11-15). As a camera seen for the first time.
    bool stale = g_cam[slot].seen + 1 < f;
    g_cam[slot].seen = f;
    if (stale) {
        g_cam[slot].moved = 0, g_cam[slot].shown = false;
        for (int k = 0; k < 3; k++) memcpy(g_cam[slot].real[k], m[k], 64);
        return 1;
    }
    if (g_cam[slot].moved != f && memcmp(g_cam[slot].real[0], m[0], 64)) {  // (moved: this update shows the halfway view)
        memcpy(g_cam[slot].prev, g_cam[slot].real, sizeof g_cam[slot].prev);
        for (int k = 0; k < 3; k++) memcpy(g_cam[slot].real[k], m[k], 64);
        bool first = g_cam[slot].moved + 2 != f;  // (not right after another move: nothing to show before it but a hold)
        g_cam[slot].moved = f;
        const float *was = g_cam[slot].prev[0], *wp = &g_cam[slot].prev[2][12], *pos = &m[2][12];
        float d2 = 0, dot = 0;
        for (int i = 0; i < 3; i++) d2 += (pos[i] - wp[i]) * (pos[i] - wp[i]);
        for (int col = 0; col < 3; col++)
            for (int r = 0; r < 3; r++) dot += was[col * 4 + r] * m[0][col * 4 + r];
        g_cam[slot].cut = d2 > 300.0f * 300.0f || dot < 3 * 0.9f;
        (void)first;
        if (g_cam[slot].cut) g_cam_cuts++;
        else {
            g_cam_blends++;
            for (int k = 0; k < 3; k++)
                for (int i = 0; i < 16; i++) g_cam[slot].half[k][i] = 0.5f * (g_cam[slot].prev[k][i] + g_cam[slot].real[k][i]);
        }
    }
    if (g_cam[slot].moved == f && !g_cam[slot].cut) {  // (again if the update ran twice this frame)
        for (int k = 0; k < 3; k++) memcpy(m[k], g_cam[slot].half[k], 64);
        g_cam[slot].shown = true;
    } else if (g_cam[slot].moved + 1 == f && !g_cam[slot].cut)
        memcpy((void *)(uintptr_t)(cam + 0x120), g_cam[slot].half[1], 64);  // (the update before showed the halfway one)
    return 1;
}

// The graphics resource manager's per-frame release (f_700002ead0, Pikachu 1.0.0; x0 the manager M). Under M's locks
// (+0x1c0, +0xe0) it takes the other buffer's list of resources to release (o = 1 - the buffer index [*0x15fb430]: the
// vector at M + 0x50 + 0x30 o) and, for each, erases its first occurrence from the vectors at M + 0x100 and M + 0x130
// (a linear search each), calls its destructor (vtable 0) and gives its memory back (its allocator's vtable 3, with its
// +0x10 / +0x18 / +0x20); then empties the list, moves in what was queued meanwhile (M + 0xb0, through f_2ed00 /
// f_2ee60) and goes round again until nothing is left; last it flips the buffer index.
// When a Pokemon leaves the screen ~2000 - 2700 resources go at once, and the vectors hold ~1300 - 2000 - none of them
// in there as a rule, so each search ran to the end: 20 - 32 ms of a game thread (44 ms entering an encounter), the
// hitches when Pokemon spawn and despawn on Route 1 (RP6, 2026-11-15). Done here, the same in every step but the
// searches: each round's erasures from the two vectors are made in one pass first - for each value, as many first
// occurrences as the round releases it, in order: what the searches would have erased. (The round's other entries
// are not in them a moment longer; nothing the destructors were seen doing reads those vectors.)
// debug.lgpe.resfast=0 (live): the game's own function. Calls of 3 ms or more are logged either way ("[resrel]").
// (Eevee 1.0.0 addresses; guest_call doesn't translate: rt_addr. Pikachu's lock / unlock are 0x7000d2fb98 / d2fba8)
#define RES_RELEASE GUEST_ADDRESS(0x700002ead0ull)
#define RES_LOCK GUEST_ADDRESS(0x7000d2fb88ull)
#define RES_UNLOCK GUEST_ADDRESS(0x7000d2fb98ull)
#define RES_RESERVE GUEST_ADDRESS(0x700002ed00ull)
#define RES_INSERT GUEST_ADDRESS(0x700002ee60ull)
static bool res_fast_on(void) {
    static bool on = true;
#ifdef __ANDROID__
    static uint64_t at;
    if (at++ % 60 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.resfast", v);
        on = v[0] != '0';
    }
#endif
    return on;
}
// Erase from the vector at vec (begin, end, capacity) the first k occurrences of each value that [p, e) holds k times
static void res_erase_all(uint64_t vec, uint64_t p, uint64_t e) {
    uint64_t *v = (uint64_t *)(uintptr_t)vec;
    uint64_t *b = (uint64_t *)(uintptr_t)v[0], *en = (uint64_t *)(uintptr_t)v[1];
    size_t n = (size_t)(e - p) / 8;
    if (b == en || !n) return;
    size_t cap = 64;
    while (cap < 2 * n) cap <<= 1;
    static __thread uint64_t *key;
    static __thread uint32_t *cnt;
    static __thread size_t have;
    if (have < cap) {
        free(key), free(cnt);
        key = malloc(cap * sizeof *key), cnt = malloc(cap * sizeof *cnt), have = cap;
    }
    memset(key, 0, cap * sizeof *key);
    const uint64_t *q = (const uint64_t *)(uintptr_t)p;
    bool zero = false;  // (a null entry: kept apart, 0 marks a free slot)
    uint32_t nzero = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t k = q[i];
        if (!k) { zero = true, nzero++; continue; }
        size_t h = (size_t)((k >> 3) * 0x9E3779B97F4A7C15ull) & (cap - 1);
        while (key[h] && key[h] != k) h = (h + 1) & (cap - 1);
        if (!key[h]) key[h] = k, cnt[h] = 0;
        cnt[h]++;
    }
    uint64_t *w = b;
    for (uint64_t *r = b; r < en; r++) {
        uint64_t k = *r;
        if (!k) {
            if (zero && nzero) { nzero--; continue; }
            *w++ = k;
            continue;
        }
        size_t h = (size_t)((k >> 3) * 0x9E3779B97F4A7C15ull) & (cap - 1);
        while (key[h] && key[h] != k) h = (h + 1) & (cap - 1);
        if (key[h] && cnt[h]) { cnt[h]--; continue; }
        *w++ = k;
    }
    v[1] = (uint64_t)(uintptr_t)w;
}
static void res_call1(Cpu *c, uint64_t fn, uint64_t a0) { c->x[0] = a0; guest_call(c, fn); }
static uint64_t res_t_lock, res_t_erase, res_t_dtor, res_t_free, res_t_dtor_max, res_dtor_max_fn;  // (research: the last call's)
static void res_release_fast(Cpu *c) {
    extern uint64_t plat_now_ns(void);
    uint64_t m = c->x[0];
    uint64_t t = plat_now_ns(), t1;
    res_t_erase = res_t_dtor = res_t_free = res_t_dtor_max = res_dtor_max_fn = 0;
    res_call1(c, rt_addr(RES_LOCK), m + 0x1c0);
    res_call1(c, rt_addr(RES_LOCK), m + 0xe0);
    res_t_lock = plat_now_ns() - t;
    volatile int32_t *pidx = (volatile int32_t *)(uintptr_t)*(volatile uint64_t *)(uintptr_t)(GUEST_ADDRESS(0x7000000000ull) + 0x15fb430);
    int32_t idx = *pidx;
    uint64_t pv = m + 0x50 + 0x30 * (uint64_t)(int64_t)(1 - idx);  // (the list: begin, end, capacity)
    volatile uint64_t *P = (volatile uint64_t *)(uintptr_t)pv;
    uint64_t cur = P[0], end = P[1];
    if (cur != end) {
        for (;;) {
            t = plat_now_ns();
            res_erase_all(m + 0x100, cur, end);
            res_erase_all(m + 0x130, cur, end);
            res_t_erase += plat_now_ns() - t;
            for (; cur != end; cur += 8) {
                uint64_t item = *(volatile uint64_t *)(uintptr_t)cur;
                const volatile uint64_t *it = (const volatile uint64_t *)(uintptr_t)item;
                uint64_t vt = it[0], alloc = it[1], a1 = it[2], a2 = it[3], a3 = it[4];
                uint64_t dfn = *(volatile uint64_t *)(uintptr_t)vt;
                t = plat_now_ns();
                res_call1(c, dfn, item);
                t1 = plat_now_ns();
                res_t_dtor += t1 - t;
                if (t1 - t > res_t_dtor_max) res_t_dtor_max = t1 - t, res_dtor_max_fn = dfn;
                c->x[0] = alloc, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3;
                guest_call(c, *(volatile uint64_t *)(uintptr_t)(*(volatile uint64_t *)(uintptr_t)alloc + 0x18));
                res_t_free += plat_now_ns() - t1;
            }
            uint64_t b0 = P[0];
            P[1] = b0;  // (emptied)
            volatile uint64_t *Q = (volatile uint64_t *)(uintptr_t)(m + 0xb0);  // (queued meanwhile)
            uint64_t nb, ne;
            if (Q[0] != Q[1]) {
                uint64_t capn = (P[2] - b0) / 8, qn = (Q[1] - Q[0]) / 8;
                c->x[0] = pv, c->x[1] = capn < qn ? qn : capn;
                guest_call(c, rt_addr(RES_RESERVE));
                c->x[0] = pv, c->x[1] = P[0], c->x[2] = Q[0], c->x[3] = Q[1];
                guest_call(c, rt_addr(RES_INSERT));
                Q[1] = Q[0];
                nb = P[0], ne = P[1];
            } else nb = ne = b0;
            if (nb == ne) break;
            cur = nb, end = ne;
        }
    }
    *pidx = 1 - *pidx;
    res_call1(c, rt_addr(RES_UNLOCK), m + 0xe0);
    res_call1(c, rt_addr(RES_UNLOCK), m + 0x1c0);
}
static int res_release_hook(Cpu *c, uint64_t addr) {
    extern uint64_t plat_now_ns(void);
    uint64_t m = c->x[0];
    if (m < GUEST_ADDRESS(0x7000000000ull) || !full_build()) return 0;
    int32_t idx = *(volatile int32_t *)(uintptr_t)*(volatile uint64_t *)(uintptr_t)(GUEST_ADDRESS(0x7000000000ull) + 0x15fb430);
    const uint64_t *q = (const uint64_t *)(uintptr_t)(m + 0x50 + 0x30 * (int64_t)(1 - idx));
    uint64_t pend = (q[1] - q[0]) / 8;
    const uint64_t *v1 = (const uint64_t *)(uintptr_t)(m + 0x100), *v2 = (const uint64_t *)(uintptr_t)(m + 0x130);
    uint64_t n1 = (v1[1] - v1[0]) / 8, n2 = (v2[1] - v2[0]) / 8;
    bool fast = res_fast_on();
    uint64_t t0 = plat_now_ns();
    if (fast) res_release_fast(c);
    else rt_call_original(c, addr);
    uint64_t dt = plat_now_ns() - t0;
    if (dt >= 3000000)
        LOG("[resrel] present %llu: %.2f ms (%s); released %llu, lists %llu / %llu (after: %llu / %llu); locks %.2f, searches %.2f, destructors %.2f (longest %.2f: f_%llx), frees %.2f\n", (unsigned long long)renderer_game_frame(),
            dt / 1e6, fast ? "ours" : "game's", (unsigned long long)pend, (unsigned long long)n1, (unsigned long long)n2,
            (unsigned long long)((v1[1] - v1[0]) / 8), (unsigned long long)((v2[1] - v2[0]) / 8),
            fast ? res_t_lock / 1e6 : 0, fast ? res_t_erase / 1e6 : 0, fast ? res_t_dtor / 1e6 : 0, fast ? res_t_dtor_max / 1e6 : 0,
            (unsigned long long)res_dtor_max_fn, fast ? res_t_free / 1e6 : 0);
    return 1;
}

// Research (debug.lgpe.charlog=1, live; Pikachu 1.0.0): the characters' model update f_70005ed120 (x0 the character:
// every N-th call, N at +0x494 and the call count at +0x498, it advances the animation by step x +0x49c and adds the
// root motion to the position at +0xb0 - f_70005ed550). Once a second, for each character updated in a scene at 60:
// N, the speed, and how often its position moved inside the update (animation) or between updates (the game's logic),
// on in-between updates and on logic ones.
#define CHAR_UPDATE GUEST_ADDRESS(0x70005ed180ull)  // (Pikachu 0x70005ed120)
static struct { uint64_t obj; float last[3]; uint32_t n, sp_bits; unsigned calls, in_h, in_l, out_h, out_l; } g_chr[48];
static pthread_mutex_t g_chr_lock = PTHREAD_MUTEX_INITIALIZER;
// debug.lgpe.charlog=2: which fields change between a character's updates or in them, on in-between updates and on
// logic ones. Regions of 0x200 bytes: the character (0x600), its +0x88 object and the first model of its +0x190 (0x400
// each), and every heap object the character or that model points to (one level, as far as CS_NR goes), the list built
// at the first visit. Logged once a second: the fields that changed on one kind of update only (moving at 30).
#define CS_NR 64
#define CS_RW (0x200 / 4)
#define CS_WORDS (CS_NR * CS_RW)
static struct {
    uint64_t obj, reg[CS_NR];
    uint32_t lab[CS_NR];  // (how a region was found: source << 16 | offset - source 'c' / 'a' / 'm' direct, 'C' / 'M' a pointer there)
    int nreg;
    uint32_t snap[CS_WORDS];
    uint16_t ch_h[CS_WORDS], ch_l[CS_WORDS];
    bool have;
    unsigned calls;
} g_cs[64];
static bool cs_ptr(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 7); }
static bool cs_heap(uint64_t p) { return p >= GUEST_ADDRESS(0x7100000000ull) && p + 0x200 <= GUEST_HI && !(p & 15); }
static void cs_add(int i, uint64_t at, uint32_t lab) {
    if (g_cs[i].nreg >= CS_NR || !at) return;
    for (int k = 0; k < g_cs[i].nreg; k++) if (g_cs[i].reg[k] == at) return;
    g_cs[i].reg[g_cs[i].nreg] = at, g_cs[i].lab[g_cs[i].nreg++] = lab;
}
static void cs_build(int i, uint64_t o) {
    uint64_t a = *(volatile uint64_t *)(uintptr_t)(o + 0x88);
    uint64_t m = *(volatile uint64_t *)(uintptr_t)(o + 0x190), f = 0;
    if (cs_ptr(m)) {
        uint64_t b = *(volatile uint64_t *)(uintptr_t)(m + 0x60), e = *(volatile uint64_t *)(uintptr_t)(m + 0x68);
        if (cs_ptr(b) && e > b) f = *(volatile uint64_t *)(uintptr_t)b;
    }
    if (!cs_heap(a)) a = 0;
    if (!cs_heap(f)) f = 0;
    for (uint32_t k = 0; k < 3; k++) cs_add(i, o + 0x200 * k, 'c' << 16 | 0x200 * k);
    for (uint32_t k = 0; k < 2 && a; k++) cs_add(i, a + 0x200 * k, 'a' << 16 | 0x200 * k);
    for (uint32_t k = 0; k < 2 && f; k++) cs_add(i, f + 0x200 * k, 'm' << 16 | 0x200 * k);
    for (uint32_t off = 0; off < 0x600; off += 8) {
        uint64_t q = *(volatile uint64_t *)(uintptr_t)(o + off);
        if (cs_heap(q) && (q < o || q >= o + 0x600)) cs_add(i, q, 'C' << 16 | off);
    }
    for (uint32_t off = 0; f && off < 0x400; off += 8) {
        uint64_t q = *(volatile uint64_t *)(uintptr_t)(f + off);
        if (cs_heap(q) && (q < f || q >= f + 0x400)) cs_add(i, q, 'M' << 16 | off);
    }
}
// (another model class: the object, 0x600 bytes, and every heap object it points to there)
static void cs_build_generic(int i, uint64_t o) {
    for (uint32_t k = 0; k < 3; k++) cs_add(i, o + 0x200 * k, 'g' << 16 | 0x200 * k);
    for (uint32_t off = 0; off < 0x600; off += 8) {
        uint64_t q = *(volatile uint64_t *)(uintptr_t)(o + off);
        if (cs_heap(q) && (q < o || q >= o + 0x600)) cs_add(i, q, 'G' << 16 | off);
    }
}
static void cs_snap(int i) {
    for (int k = 0; k < g_cs[i].nreg; k++) memcpy(&g_cs[i].snap[k * CS_RW], (const void *)(uintptr_t)g_cs[i].reg[k], 0x200);
}
static void cs_compare(int i, bool h) {
    for (int k = 0; k < g_cs[i].nreg; k++) {
        const uint32_t *now = (const uint32_t *)(uintptr_t)g_cs[i].reg[k], *was = &g_cs[i].snap[k * CS_RW];
        if (!memcmp(now, was, 0x200)) continue;
        for (uint32_t w = 0; w < CS_RW; w++) {
            uint32_t x = was[w], y = now[w];
            if (x == y) continue;
            float fa, fb;
            memcpy(&fa, &x, 4), memcpy(&fb, &y, 4);
            if (!isfinite(fa) || !isfinite(fb) || fabsf(fa) > 1e5f || fabsf(fb) > 1e5f || fabsf(fa - fb) < 1e-4f) continue;
            if (h) g_cs[i].ch_h[k * CS_RW + w]++; else g_cs[i].ch_l[k * CS_RW + w]++;
        }
    }
}
// The character's slot (made, its regions listed, on its first visit); -1: the table is full
static int cs_slot(uint64_t o, bool generic) {
    int i = 0;
    while (i < 64 && g_cs[i].obj && g_cs[i].obj != o) i++;
    if (i >= 64) return -1;
    if (g_cs[i].obj != o) {
        memset(&g_cs[i], 0, sizeof g_cs[i]);
        g_cs[i].obj = o;
        if (generic) cs_build_generic(i, o); else cs_build(i, o);
    }
    return i;
}
static bool charlog_on(void) {
#ifdef __ANDROID__
    static uint64_t at;
    if (at++ % 2000 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.charlog", v);
        g_charlog = atoi(v);
    }
#endif
    return g_charlog != 0;
}
// (charlog=2) the other functions that turn the step into animation frames (f_7000663600, f_7000664c70; called from
// outside the characters' update - another model class, the Pokemon's?): the same scan on their x0
#define ANIM_STEP_A GUEST_ADDRESS(0x7000663660ull)  // (Pikachu 0x7000663600, 664c70)
#define ANIM_STEP_B GUEST_ADDRESS(0x7000664cd0ull)
static unsigned long g_anim_calls[2];
// Experiment (debug.lgpe.animhalf=1, live): these models keep a whole frame number at [+0x430] + 0x110 (a copy at
// [+0x470] + 0x20) that only the scene's logic moves - once a tick, so a motion posed from it (Pidgey's hop?) steps at
// 30. On an in-between update where it hasn't moved since the logic tick, it is shown half a tick on (+ half that
// tick's step) and put back at the present, as the camera is.
static struct { uint64_t obj; float at_l, step; bool have; } g_af[32];
static struct { volatile float *p, *q; float was_p, was_q; } g_af_put[32];
static int g_af_nput;
static unsigned long g_af_n;  // (research: frames shown halfway)
static bool animhalf_on(void) {
    static bool on;
#ifdef __ANDROID__
    static uint64_t at;
    if (at++ % 600 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.animhalf", v);
        on = v[0] == '1';
    }
#endif
    return on;
}
static void anim_frame_half(uint64_t o) {
    uint64_t a = *(volatile uint64_t *)(uintptr_t)(o + 0x430), b = *(volatile uint64_t *)(uintptr_t)(o + 0x470);
    if (!cs_heap(a)) return;
    volatile float *p = (volatile float *)(uintptr_t)(a + 0x110);
    volatile float *q = cs_heap(b) ? (volatile float *)(uintptr_t)(b + 0x20) : NULL;
    float v = *p;
    if (!isfinite(v) || v < 0 || v > 100000 || v != floorf(v)) return;  // (a whole frame number, or not this field)
    pthread_mutex_lock(&g_chr_lock);
    int i = 0;
    while (i < 32 && g_af[i].obj && g_af[i].obj != o) i++;
    if (i < 32) {
        if (g_af[i].obj != o) g_af[i].obj = o, g_af[i].have = false;
        if (!g_half) {  // (a logic update: its step)
            g_af[i].step = g_af[i].have ? v - g_af[i].at_l : 0;
            g_af[i].at_l = v, g_af[i].have = true;
        } else if (g_af[i].have && v == g_af[i].at_l && g_af[i].step > 0 && g_af[i].step <= 4 && g_af_nput < 32) {
            float hv = v + 0.5f * g_af[i].step;
            g_af_put[g_af_nput].p = p, g_af_put[g_af_nput].was_p = v;
            g_af_put[g_af_nput].q = q && *q == v ? q : NULL, g_af_put[g_af_nput].was_q = v;
            g_af_nput++;
            *p = hv;
            if (q && *q == v) *q = hv;
            g_af_n++;
        }
    }
    pthread_mutex_unlock(&g_chr_lock);
}
// (at the present, before the next update's logic: the real frame numbers back)
static void anim_frame_put_back(void) {
    for (int i = 0; i < g_af_nput; i++) {
        if (*g_af_put[i].p == floorf(*g_af_put[i].p)) continue;  // (the game wrote it since: kept)
        *g_af_put[i].p = g_af_put[i].was_p;
        if (g_af_put[i].q) *g_af_put[i].q = g_af_put[i].was_q;
    }
    g_af_nput = 0;
}
static int anim_step(Cpu *c, uint64_t addr, bool b) {
    uint64_t o = c->x[0];
    g_anim_calls[b]++;
    if (full_build() && scene60_now() && cs_heap(o) && animhalf_on()) anim_frame_half(o);
    {   // Research (debug.lgpe.mattrace=<new token>, live): for 90 updates from then, each of these models' two blocks at
        // [+0x120] and [+0x168] (+0x40..+0x5c: a matrix's first rows?), before and after its update, with the kind of update
        static char last[PROP_VALUE_MAX];
        static long until = -1;
        static uint64_t at;
#ifdef __ANDROID__
        if (at++ % 300 == 0) {
            char v[PROP_VALUE_MAX] = "";
            __system_property_get("debug.lgpe.mattrace", v);
            if (v[0] && strcmp(v, last)) { strcpy(last, v); until = (long)renderer_game_frame() + 90; LOG("[mat] trace from present %llu\n", (unsigned long long)renderer_game_frame()); }
        }
#endif
        uint64_t A = cs_heap(o) ? *(volatile uint64_t *)(uintptr_t)(o + 0x120) : 0, B = cs_heap(o) ? *(volatile uint64_t *)(uintptr_t)(o + 0x168) : 0;
        if ((long)renderer_game_frame() < until && cs_heap(A) && cs_heap(B) && full_build() && scene60_now()) {
            const volatile float *a = (const volatile float *)(uintptr_t)(A + 0x40), *b = (const volatile float *)(uintptr_t)(B + 0x40);
            float a0[8], b0[8];
            for (int k = 0; k < 8; k++) a0[k] = a[k], b0[k] = b[k];
            rt_call_original(c, addr);
            LOG("[mat] present %llu %c obj %llx f_%llx: A %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f -> %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f; B %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f -> %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n",
                (unsigned long long)renderer_game_frame(), g_half ? 'H' : 'L', (unsigned long long)o, (unsigned long long)addr,
                a0[0], a0[1], a0[2], a0[3], a0[4], a0[5], a0[6], a0[7], a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                b0[0], b0[1], b0[2], b0[3], b0[4], b0[5], b0[6], b0[7], b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
            return 1;
        }
    }
    if (!full_build() || !scene60_now() || !cs_heap(o) || !charlog_on() || g_charlog != 2) return 0;
    bool h = g_half;
    pthread_mutex_lock(&g_chr_lock);
    int i = cs_slot(o, true);
    if (i >= 0) {
        if (g_cs[i].have) cs_compare(i, h);
        g_cs[i].calls++;
        cs_snap(i);
    }
    pthread_mutex_unlock(&g_chr_lock);
    rt_call_original(c, addr);
    pthread_mutex_lock(&g_chr_lock);
    if (i >= 0 && g_cs[i].obj == o) cs_compare(i, h), cs_snap(i), g_cs[i].have = true;
    pthread_mutex_unlock(&g_chr_lock);
    return 1;
}
// (one entry per function: which one it is, without looking the running build's address up on every call)
static int anim_step_a_hook(Cpu *c, uint64_t addr) { return anim_step(c, addr, false); }
static int anim_step_b_hook(Cpu *c, uint64_t addr) { return anim_step(c, addr, true); }
static int char_update_hook(Cpu *c, uint64_t addr) {
    uint64_t o = c->x[0];
    if (!full_build() || !scene60_now() || o < GUEST_ADDRESS(0x7000000000ull) || !charlog_on()) return 0;
    if (g_charlog == 2) {
        bool h = g_half;
        pthread_mutex_lock(&g_chr_lock);
        int i = cs_slot(o, false);
        if (i >= 0) {
            if (g_cs[i].have) cs_compare(i, h);  // (written between updates)
            g_cs[i].calls++;
            cs_snap(i);
        }
        pthread_mutex_unlock(&g_chr_lock);
        rt_call_original(c, addr);
        pthread_mutex_lock(&g_chr_lock);
        if (i >= 0 && g_cs[i].obj == o) cs_compare(i, h), cs_snap(i), g_cs[i].have = true;  // (and by the update itself)
        pthread_mutex_unlock(&g_chr_lock);
        return 1;
    }
    const volatile float *p = (const volatile float *)(uintptr_t)(o + 0xb0);
    float before[3] = {p[0], p[1], p[2]};
    rt_call_original(c, addr);
    float after[3] = {p[0], p[1], p[2]};
    bool h = g_half;
    pthread_mutex_lock(&g_chr_lock);
    int i = 0;
    while (i < 48 && g_chr[i].obj && g_chr[i].obj != o) i++;
    if (i < 48) {
        if (!g_chr[i].obj) { memset(&g_chr[i], 0, sizeof g_chr[i]); g_chr[i].obj = o; memcpy(g_chr[i].last, before, 12); }
        g_chr[i].calls++;
        g_chr[i].n = *(volatile uint32_t *)(uintptr_t)(o + 0x494), g_chr[i].sp_bits = *(volatile uint32_t *)(uintptr_t)(o + 0x49c);
        if (memcmp(before, g_chr[i].last, 12)) h ? g_chr[i].out_h++ : g_chr[i].out_l++;
        if (memcmp(before, after, 12)) h ? g_chr[i].in_h++ : g_chr[i].in_l++;
        memcpy(g_chr[i].last, after, 12);
    }
    pthread_mutex_unlock(&g_chr_lock);
    return 1;
}
static void charlog_present(void) {
    static uint64_t t0;
    extern uint64_t plat_now_ns(void);
    uint64_t t = plat_now_ns();
    if (!t0) t0 = t;
    if (t - t0 < 1000000000ull) return;
    t0 = t;
    pthread_mutex_lock(&g_chr_lock);
    if (g_charlog >= 2) {
        int tot30 = 0, tot60 = 0, nobj = 0;
        for (int i = 0; i < 64 && g_cs[i].obj; i++) {
            char line[1400];
            int len = 0, n30 = 0, n60 = 0;
            for (int k = 0; k < g_cs[i].nreg; k++)
                for (uint32_t w = 0; w < CS_RW; w++) {
                    unsigned hh = g_cs[i].ch_h[k * CS_RW + w], ll = g_cs[i].ch_l[k * CS_RW + w];
                    if (hh >= 8 && ll >= 8) n60++;
                    bool lo = ll >= 6 && hh <= ll / 8, ho = hh >= 6 && ll <= hh / 8;
                    if (!lo && !ho) continue;
                    n30++;
                    float v;
                    memcpy(&v, (const void *)(uintptr_t)(g_cs[i].reg[k] + 4 * w), 4);
                    char src = (char)(g_cs[i].lab[k] >> 16);
                    unsigned off = g_cs[i].lab[k] & 0xffff;
                    if (len < (int)sizeof line - 64) {
                        if (src == 'C' || src == 'M' || src == 'G')
                            len += snprintf(line + len, sizeof line - len, " [%c+%x]+%x=%.2f(%c%u)", src == 'C' ? 'c' : src == 'M' ? 'm' : 'g', off, 4 * w, v, lo ? 'L' : 'H', lo ? ll : hh);
                        else
                            len += snprintf(line + len, sizeof line - len, " %c+%x=%.2f(%c%u)", src, off + 4 * w, v, lo ? 'L' : 'H', lo ? ll : hh);
                    }
                }
            tot30 += n30, tot60 += n60, nobj++;
            if (n30) LOG("[charf] present %llu obj %llx (%d regions): %d fields at 30, %d at 60;%s\n", (unsigned long long)renderer_game_frame(),
                         (unsigned long long)g_cs[i].obj, g_cs[i].nreg, n30, n60, len ? line : "");
            memset(g_cs[i].ch_h, 0, sizeof g_cs[i].ch_h), memset(g_cs[i].ch_l, 0, sizeof g_cs[i].ch_l);
        }
        if (scene60_now()) LOG("[charf] present %llu: %d objects, %d fields at 30, %d at 60 (other animation steps: %lu / %lu; frames shown halfway %lu)\n", (unsigned long long)renderer_game_frame(), nobj, tot30, tot60, g_anim_calls[0], g_anim_calls[1], g_af_n);
        // (characters not updated in the last second let their slot go: the table packed again)
        int w = 0;
        for (int i = 0; i < 64 && g_cs[i].obj; i++) {
            if (!g_cs[i].calls) continue;
            g_cs[i].calls = 0;
            if (w != i) memcpy(&g_cs[w], &g_cs[i], sizeof g_cs[i]);
            w++;
        }
        for (int i = w; i < 64; i++) g_cs[i].obj = 0;
        pthread_mutex_unlock(&g_chr_lock);
        return;
    }
    for (int i = 0; i < 48 && g_chr[i].obj; i++) {
        if (!g_chr[i].calls) continue;
        float sp;
        memcpy(&sp, &g_chr[i].sp_bits, 4);
        LOG("[char] present %llu obj %llx: N %u speed %.3f calls %u; moved in update %u half / %u logic, between %u half / %u logic; at (%.1f %.1f %.1f)\n",
            (unsigned long long)renderer_game_frame(), (unsigned long long)g_chr[i].obj, g_chr[i].n, sp, g_chr[i].calls,
            g_chr[i].in_h, g_chr[i].in_l, g_chr[i].out_h, g_chr[i].out_l, g_chr[i].last[0], g_chr[i].last[1], g_chr[i].last[2]);
    }
    memset(g_chr, 0, sizeof g_chr);
    pthread_mutex_unlock(&g_chr_lock);
}

static bool hooked;
static void hook_all(void) {
    if (hooked) return;
    hooked = true;
    rt_register_fnhook(FIELD_UPDATE, field_hook);
    rt_register_fnhook(RES_RELEASE, res_release_hook);
    rt_register_fnhook(ENCOUNTER_SCENE, scene_hook);
    rt_register_fnhook(BATTLE_START, scene_hook);
    rt_register_fnhook(G_ACCESSOR, accessor_hook);
    if (g_scene60) {
        rt_register_fnhook(PROC_RUN, proc_run_hook), rt_register_fnhook(SCENE_STACK, scene_stack_hook);
        rt_register_fnhook(TASKLIST, tasklist_hook);
        rt_register_fnhook(CAM_UPDATE, cam_update_hook);
        rt_register_fnhook(CHAR_UPDATE, char_update_hook);
        rt_register_fnhook(ANIM_STEP_A, anim_step_a_hook), rt_register_fnhook(ANIM_STEP_B, anim_step_b_hook);
        LOG("[fps60] research: captures at 60 with their logic on every other update\n");
    }
    if (!getenv("LARECOMP_FPS60_NOWALKFIX")) {
        extern uint64_t rt_addr(uint64_t eevee);
        rt_register_fnhook(MOVE_FN, move_hook), rt_register_fnhook(SLERP_FN, slerp_hook);
        LOG("[fps60] walking fix: movement f_%llx, turning f_%llx\n", (unsigned long long)rt_addr(MOVE_FN), (unsigned long long)rt_addr(SLERP_FN));
    }
}

// The F12 menu's frame rate (g_settings.fps), followed at each present (LARECOMP_FPS60 overrides it)
static void follow_setting(void) {
    if (getenv("LARECOMP_FPS60")) return;
#ifdef __ANDROID__
    {   // debug.lgpe.fps=30|60|120: the rate switched while the game runs (A/B tests over adb; empty / 0: the setting's)
        static unsigned n;
        static int forced, saved;  // (saved: the setting's own rate while forced, given back when the switch is cleared)
        if (n++ % 30 == 0) {
            char v[PROP_VALUE_MAX] = "";
            __system_property_get("debug.lgpe.fps", v);
            int f = atoi(v);
            f = f == 30 || f == 60 || f == 120 ? f : 0;
            if (f && f != forced) LOG("[fps60] debug.lgpe.fps=%d\n", f);
            if (f && !forced) saved = g_settings.fps;
            if (!f && forced) g_settings.fps = saved, LOG("[fps60] debug.lgpe.fps cleared: the setting's %d\n", saved);
            forced = f;
        }
        if (forced) g_settings.fps = forced;
    }
#endif
    extern uint64_t rt_addr(uint64_t eevee);
    bool on = g_settings.fps >= 60 && rt_addr(FIELD_UPDATE);
    int rate = g_settings.fps == 120 ? 120 : 60;
    if (on == g_on && rate == g_rate) return;
    if (on) hook_all();
    if (on && !g_on) g_world = true, g_special = g_scene = false;  // (g_played: kept - the world has run already or not)
    g_on = on, g_rate = rate, g_g1 = g_step = g1_for(rate);
    LOG("[fps60] %s (from present %llu)\n", on ? (rate == 120 ? "120 fps" : "60 fps") : "off: 30 fps",
        (unsigned long long)renderer_game_frame());
    // (display_hz = auto: the panel's rate follows the game's - 120 Hz at 60 fps, 60 Hz at 30: perf_android.c)
    extern void perf_set_refresh_hz(int hz);
    if (g_settings.display_hz < 0) perf_set_refresh_hz(g_settings.display_hz);
}

static bool varstep_on(void) {
    static int env = -1;
    if (env < 0) env = getenv("LARECOMP_FPS60_VARSTEP") ? atoi(getenv("LARECOMP_FPS60_VARSTEP")) != 0 : 1;
    bool on = env;
#ifdef __ANDROID__
    static uint64_t at;
    static bool prop = true;
    if (at++ % 60 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.varstep", v);
        prop = v[0] != '0';
    }
    on = on && prop;
#endif
    return on;
}
// How much time this present stands for (world_step and the scenes' logic ticks, below), in the panel's vsyncs: the
// period's *base of them when it is on time, one more for each vsync it is behind by 3/4 of one or more (the image
// misses that vsync, so the grid moves by it: rt_pace_push). A stall (loading, a breakpoint) counts as on time. At most
// `most` periods. Once per present, before present_pace.
// Counted in vsyncs, not periods: on a panel at 60 Hz the two are the same (base 1: a late image is held 33.4 ms and
// the world takes a 33.3 ms step - nothing finer can be shown). At 120 Hz with the game at 60 (base 2) an image that
// misses its slot goes on screen one 8.3 ms vsync later, not 16.7: a frame of 20 ms is shown for 25 ms with a 25 ms
// step, instead of falling to 33 ms (30 fps for that frame) - dips cost a third of a frame, not a whole one.
static int pace_quanta(int most, int *base) {
    extern uint64_t plat_now_ns(void);
    extern uint64_t rt_pace_due(void);
    extern void rt_pace_push(uint64_t ns);
    extern bool perf_vsync_grid(uint64_t *last_ns, uint64_t *period_ns);
    extern volatile uint64_t g_pace_period_ns;
    uint64_t t = plat_now_ns(), due = rt_pace_due(), p = g_pace_period_ns, vb, r;
    int b = 1;
    // (objects.c present_pace makes the period a whole number of measured vsyncs; without the vsync clock, or with
    // debug.lgpe.pace=0, it isn't one: then the period is the unit, as before)
    if (p && perf_vsync_grid(&vb, &r) && r && p > r + r / 2) b = (int)((p + r / 2) / r);
    *base = b;
    if (!due || !p) return b;
    uint64_t q = p / (uint64_t)b, late = t > due ? t - due : 0;
    int n = late > 100000000ull ? b : b + (int)((late + q / 4) / q);
    if (n > most * b) n = most * b;
    if (n > b) rt_pace_push((uint64_t)(n - b) * q);
    return n;
}
// debug.lgpe.scenegrid=0 (live): the scenes' logic ticks from the raw time between presents, as before (to compare)
static bool scenegrid_on(void) {
#ifdef __ANDROID__
    static uint64_t at;
    static bool prop = true;
    if (at++ % 60 == 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.scenegrid", v);
        prop = v[0] != '0';
    }
    return prop;
#else
    return !getenv("LARECOMP_FPS60_SCENEGRID_OFF");
#endif
}
// At each present: the world's step for the update that follows, from the time this frame took (g_step, above).
// world: the world updated in this frame and updates at 60 / 120 (not a scene on its own clock).
static void world_step(bool world) {
    extern uint64_t plat_now_ns(void);
    extern uint64_t rt_pace_due(void);
    extern volatile uint64_t g_pace_period_ns;
    static bool was_world;
    uint64_t t = plat_now_ns(), due = rt_pace_due(), p = g_pace_period_ns;
    if (!world || !was_world || !varstep_on() || !due || !p) {
        // (first world frame after a menu, a battle or loading: their time isn't the world's)
        was_world = world, g_step = g_g1;
        return;
    }
    // How far behind the pacing grid this present is (runtime/nvn/objects.c present_pace: one present per period of
    // the panel, each waiting for its own time; one made late doesn't wait, and the next ones catch up). Not the time
    // between presents: that swings by the game's own work from one frame to the next with every frame still on time
    // and shown for one vsync, and counting it (with the short ones rounded up to a period) added up to a double step
    // every few seconds for no lost time - the world jumping ahead by a frame while running (measured on Route 1: two
    // in 11 s, no frame held on the panel). Behind by 3/4 of a period or more: the image misses its vsync, so the
    // update that follows takes that period too and the grid moves by it. A stall (loading, a breakpoint) isn't
    // caught up.
    // The step is that many vsyncs of the nominal rate, rounded up as g1_for: on time 16666667 (base 1 or 2), late by
    // one 8.3 ms vsync 25000000, by a whole period 33333334 - the game's own, at most (pace_quanta). Whole quarters of
    // the game's 33.3 ms frame at most, so the animation timers (30 x step in float) still sum to exact whole frames:
    // 0.5, 0.75, 1.0 - never a hair under one (the rounding note at g1_for).
    int base, n = pace_quanta(g_rate / 30, &base);
    uint64_t units = (uint64_t)g_rate * (uint64_t)base;  // (steps a second at one vsync each: 60 or 120)
    g_step = (uint32_t)(((uint64_t)n * 1000000000ull + units - 1) / units);
    g_n_steps++, g_n_double += n > base;
    static uint64_t t_log;
    if (!t_log) t_log = t;
    if (t - t_log >= 5000000000ull) {
        if (g_n_double) LOG("[varstep] %lu of %lu world updates took a longer step (%.1f%%)\n", g_n_double, g_n_steps, 100.0 * g_n_double / g_n_steps);
        t_log = t, g_n_double = g_n_steps = 0;
    }
}

void fps60_present(void) {
#ifdef _WIN32
    { extern void memwatch_present(void); memwatch_present(); }  // (research: LARECOMP_WATCH_LIKE)
#elif defined(__ANDROID__)
    { extern void memwatch_present(void); memwatch_present(); }  // (research: debug.lgpe.watch, hle/memwatch_android.c)
#endif
    cam_put_back();  // (the camera's real view back before the next update: runtime/hle/fps60.c cam_update_hook)
    anim_frame_put_back();
    follow_setting();
    fps60_probe_present();
    if (g_stats) {
        static uint64_t t0, p0;
        extern uint64_t plat_now_ns(void);
        uint64_t now = plat_now_ns(), p = renderer_game_frame();
        if (!t0) t0 = now, p0 = p;
        if (now - t0 >= 1000000000ull) {
            LOG("[stats] t+%.2fs presents %llu world %lu acc %lu tick_ask %lu tick_do %lu scene %d interval %d G1 %u cap %lu skip %lu cam blends %lu cuts %lu\n", (now - t0) / 1e9,
                (unsigned long long)(p - p0), g_n_world, g_n_acc, g_n_tick_ask, g_n_tick_do, g_scene, rt_present_interval(), *(volatile uint32_t *)(uintptr_t)G1_ADDR, g_n_cap, g_n_cap_skip, g_cam_blends, g_cam_cuts);
            t0 = now, p0 = p, g_n_world = g_n_acc = g_n_tick_ask = g_n_tick_do = g_n_cap = g_n_cap_skip = 0;
        }
    }
    if (getenv("LARECOMP_FPS60_LOG")) log_index();
    if (charlog_on()) charlog_present();
    if (!g_on) return;
    // 60 only while the world itself updates: menus, the Pokédex and other screens that stop it count their own frames
    // and ran twice as fast (measured: the menu opened in 4 game frames instead of 8)
    static int menu_native = -1;  // (research, LARECOMP_FPS60_MENU_NATIVE=1: menus at 60 natively, as before HISTORICO 47)
    if (menu_native < 0) menu_native = getenv("LARECOMP_FPS60_MENU_NATIVE") != NULL;
    bool w = !g_special && (g_field_ran || menu_native);
    g_nonworld = !g_field_ran && (g_scene60 >= 2 || (g_scene60 == 1 && g_menu_open));
    if (scene60_now()) {
        w = true;  // (captures and battles - 2: all that isn't the world - at 60, their logic at 30)
        extern uint64_t plat_now_ns(void);
        static uint64_t t_last;
        uint64_t t = plat_now_ns();
        double dt = t_last ? (double)(t - t_last) / 1e6 : 16.666667;
        t_last = t;
        if (scenegrid_on()) {
            // The time this image stands for, read off the pacing grid (pace_quanta): the time between these calls is
            // measured before the pacing wait, so it swings with the game's own work from one frame to the next while
            // every image still reaches its vsync. Counted as it was (20 - 30 ms in full, shorter gaps rounded up),
            // the excess added up to two logic updates in a row now and then: the battle camera's sweep jumped a
            // whole step in one image (RP6 recording, 2026-11-17). Here: one period per image unless it is late, by
            // the panel's vsyncs (at 120 Hz an image one vsync late stands for 25 ms).
            int base, n = pace_quanta(3, &base);
            dt = 16.666667 * n / base;
        } else if (dt < 19.5) dt = 16.666667;  // (the display's own pace, not quite 60: every other update, no beat against it)
        else if (dt > 30 && dt < 37) dt = 33.333333;
        else if (dt > 50) dt = 50;
        g_tick_acc += dt;
        g_was_half = g_half;
        // (an image of 25 ms after a half lands on 41.7 and the next on time exactly on 25: ties run the logic, not left
        // to the float sums' last digit)
        g_half = g_tick_acc < 25 - 1e-3;
        if (!g_half) { g_tick_acc -= 33.333333; if (g_tick_acc > 16.666667) g_tick_acc = 16.666667; }
        g_scene_g1 = g_half || g_was_half ? g1_for(60) : G1_ORIGINAL;
    } else g_half = g_was_half = false, g_tick_acc = 0, g_scene_g1 = 0;
    world_step(w && g_field_ran && !scene60_now());
    g_field_ran = false;
    g_world = w;
    static int last = -1;  // 0 world, 1 menu (in-between images), 2 battle / capture
    int state = w ? 0 : fps60_menu() ? 1 : 2;
    static const char *const name[] = {"world: %d fps", "menu: 30 fps", "battle / capture: 30 fps"};
    if (state != last) {
        char what[64];
        snprintf(what, sizeof what, name[state], g_rate);
        LOG("[fps60] %s from present %llu\n", what, (unsigned long long)renderer_game_frame());
    }
    last = state;
}

// Before each boot (runtime/main.c): the launcher's "60 fps (experimental)" (larecomp.ini fps = 60) turns the mode on
// when LARECOMP_FPS60 doesn't say otherwise.
void fps60_configure(void) {
    extern void settings_load(void);
    settings_load();  // (read once; without the launcher it would come later, in boot)
    if (!getenv("LARECOMP_FPS60")) g_on = g_settings.fps >= 60, g_all60 = false;
    // (1 by default since 2026-11-22: cutscenes at the game's 30, menus at 60 (g_menu_open). At 2 the cutscenes' logic ran on every other
    // update with the images between drawn half a step on, and Pikachu's place and animations in the lab cutscene came out
    // wrong - Odin 3; not worth the work while the world, battles and captures are at 60)
    g_scene60 = getenv("LARECOMP_FPS60_SCENE") ? atoi(getenv("LARECOMP_FPS60_SCENE")) : 1;  // (0: battles and captures at 30 too)
    if (getenv("LARECOMP_FPS60_STATS")) g_stats = true;
    g_rate = g_settings.fps == 120 ? 120 : 60, g_g1 = g_step = g1_for(g_rate);
    extern uint64_t rt_addr(uint64_t eevee);  // (runtime/fnhook.c: 0 in a build it doesn't know)
    if (!rt_addr(FIELD_UPDATE)) g_on = g_all60 = false;
    if (g_on || g_stats || getenv("LARECOMP_INPUT_LOOP")) hook_all();
    // the world's update always: g_played tells the title screen (game_title) whatever the frame rate
    else if (rt_addr(FIELD_UPDATE)) {
        rt_register_fnhook(FIELD_UPDATE, field_hook);
        // (and at 30 the state hooks fps60_battle / fps60_menu_scene read: off 60 fps they only set g_scene,
        // g_capture, g_special and g_menu_open, which nothing reads at 30 but runtime/hle/dpad_context.c)
        rt_register_fnhook(ENCOUNTER_SCENE, scene_hook);
        rt_register_fnhook(BATTLE_START, scene_hook);
        rt_register_fnhook(SCENE_STACK, scene_stack_hook);
        rt_register_fnhook(TASKLIST, tasklist_hook);  // (stack_wait: the battle camera's race, at 30 too)
    }
    g_world = true, g_special = g_scene = g_played = false;
    if (g_on) LOG("[fps60] on: the world at %d, menus, battles and captures at 30\n", g_rate);
}

__attribute__((constructor)) static void fps60_init(void) {
    const char *e = getenv("LARECOMP_FPS60");
    g_on = e && atoi(e);
    g_all60 = e && atoi(e) == 2;
    g_stats = getenv("LARECOMP_FPS60_STATS") != NULL;  // (the hooks: fps60_configure)
    if (!g_on && (getenv("LARECOMP_SHOT_REL") || getenv("LARECOMP_WINDOW_SHOTS_REL"))) { rt_register_fnhook(ENCOUNTER_SCENE, scene_start_hook); rt_register_fnhook(BATTLE_START, scene_start_hook); }
    e = getenv("LARECOMP_G1_READERS");
    char buf[512];
    if (!e) return;
    snprintf(buf, sizeof buf, "%s", e);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) rt_register_fnhook(strtoull(t, NULL, 16), g1_reader_hook);
}
