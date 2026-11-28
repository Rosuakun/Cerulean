// Guest function hooks. Every generated function starts with FN_ENTER (runtime/cpu.h); while g_fnhook is set it
// calls rt_fnhook first, and a hook that returns 1 has handled the call - the guest function returns at once (the
// hook sets x0 etc. as the function would). rt_call_original runs the game's own function from inside a hook
// (wrapping). Cost when no hook is registered: one predictable branch per call.
//
// Investigation (docs/MODO-BATALHA.md): LARECOMP_HOOK_DUMP="<addr>:<arg>,<arg>...[;<addr>:...]" logs, the first
// LARECOMP_HOOK_DUMP_MAX (default 4) times each function is entered, the registers x0..x7 and the memory the args
// name: "x2:30" = 0x30 bytes at x2, "*x0:400" = 0x400 bytes at the pointer stored at x0. LARECOMP_HOOK_DUMP_FRAMES=
// <first>-<last> limits it to those presents (the count then starts there).
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gamelib.h"
#include "gamesetup.h"
#include "hle.h"

volatile int g_fnhook;
uint8_t g_fnhook_bits[8192];  // (runtime/cpu.h FN_ENTER)

typedef int (*FnHook)(Cpu *c, uint64_t addr);
#define NHOOK 1024
static struct { uint64_t addr; FnHook fn; } hooks[NHOOK];
static __thread uint64_t bypass;  // rt_call_original: the next entry of this function is the original running

// The runtime's hooks are written with addresses of Let's Go Eevee 1.0.0's main (the build the research was done on,
// docs/). The same functions in the other known builds, found by tools/addrmap.py (the code matches instruction by
// instruction, struct offsets included): each registration is kept as written and the hook table is rebuilt for the
// running build (rt_fnhook_set_build, before each boot; an unknown build gets none). Hooks at addresses the user gave
// (LARECOMP_HOOK_DUMP) are taken as they are.
static const uint64_t k_pikachu_100[][2] = {
    {GUEST_ADDRESS(0x700011ece0), GUEST_ADDRESS(0x700011ecb0)}, {GUEST_ADDRESS(0x700011ee50), GUEST_ADDRESS(0x700011ee20)}, {GUEST_ADDRESS(0x7000134af0), GUEST_ADDRESS(0x7000134ac0)}, {GUEST_ADDRESS(0x700017f0a0), GUEST_ADDRESS(0x700017f070)},
    {GUEST_ADDRESS(0x70002185d0), GUEST_ADDRESS(0x70002185a0)}, {GUEST_ADDRESS(0x70002186a0), GUEST_ADDRESS(0x7000218670)}, {GUEST_ADDRESS(0x7000289ac0), GUEST_ADDRESS(0x7000289a90)},
    {GUEST_ADDRESS(0x7000289b40), GUEST_ADDRESS(0x7000289b10)}, {GUEST_ADDRESS(0x7000289f60), GUEST_ADDRESS(0x7000289f30)}, {GUEST_ADDRESS(0x7000289fd0), GUEST_ADDRESS(0x7000289fa0)},
    {GUEST_ADDRESS(0x700028bb60), GUEST_ADDRESS(0x700028bb30)}, {GUEST_ADDRESS(0x700028ef70), GUEST_ADDRESS(0x700028ef40)}, {GUEST_ADDRESS(0x70002bad00), GUEST_ADDRESS(0x70002bacd0)},
    {GUEST_ADDRESS(0x70002f60c0), GUEST_ADDRESS(0x70002f6090)}, {GUEST_ADDRESS(0x70002f65d0), GUEST_ADDRESS(0x70002f65a0)}, {GUEST_ADDRESS(0x70002f78d0), GUEST_ADDRESS(0x70002f78a0)},
    {GUEST_ADDRESS(0x70002f8bb0), GUEST_ADDRESS(0x70002f8b80)}, {GUEST_ADDRESS(0x70003058f0), GUEST_ADDRESS(0x70003058c0)}, {GUEST_ADDRESS(0x7000305a98), GUEST_ADDRESS(0x7000305a68)},
    {GUEST_ADDRESS(0x7000305ad0), GUEST_ADDRESS(0x7000305aa0)}, {GUEST_ADDRESS(0x70006237b0), GUEST_ADDRESS(0x7000623750)}, {GUEST_ADDRESS(0x7000641190), GUEST_ADDRESS(0x7000641130)},
    {GUEST_ADDRESS(0x7000663660), GUEST_ADDRESS(0x7000663600)}, {GUEST_ADDRESS(0x7000664cd0), GUEST_ADDRESS(0x7000664c70)},
    {GUEST_ADDRESS(0x70002462e0), GUEST_ADDRESS(0x70002462b0)}, {GUEST_ADDRESS(0x7000197e90), GUEST_ADDRESS(0x7000197e60)}, {GUEST_ADDRESS(0x7000198b20), GUEST_ADDRESS(0x7000198af0)},
    {GUEST_ADDRESS(0x700021b720), GUEST_ADDRESS(0x700021b6f0)}, {GUEST_ADDRESS(0x700020b810), GUEST_ADDRESS(0x700020b7e0)},  // (fps60.c: the walking at 60 / 120 fps)
    {GUEST_ADDRESS(0x70000395f0), GUEST_ADDRESS(0x70000395f0)}, {GUEST_ADDRESS(0x7000039600), GUEST_ADDRESS(0x7000039600)}, {GUEST_ADDRESS(0x700004eb50), GUEST_ADDRESS(0x700004eb50)},  // (same place)
    {GUEST_ADDRESS(0x7000180a20), GUEST_ADDRESS(0x70001809f0)}, {GUEST_ADDRESS(0x7000180a70), GUEST_ADDRESS(0x7000180a40)},  // (cutscene.c: the natives EvCameraStart / End)
    {GUEST_ADDRESS(0x70001a8d40), GUEST_ADDRESS(0x70001a8d10)}, {GUEST_ADDRESS(0x70001a86e0), GUEST_ADDRESS(0x70001a86b0)}, {GUEST_ADDRESS(0x70001a8c00), GUEST_ADDRESS(0x70001a8bd0)},
    {GUEST_ADDRESS(0x700019dc20), GUEST_ADDRESS(0x700019dbf0)}, {GUEST_ADDRESS(0x700019dc60), GUEST_ADDRESS(0x700019dc30)},  // (dpad_context.c: the natives YesNoWin_, ListMenuStart_Seq, ScrollListStart_, Execute{Buy,Sell}ShopEvent_; from both images' native tables)
    {GUEST_ADDRESS(0x7000191700), GUEST_ADDRESS(0x70001916d0)},  // (wildbattle.c: is a field object the player)
    // (wildbattle.c: catching during the battle)
    {GUEST_ADDRESS(0x700028be80), GUEST_ADDRESS(0x700028be50)}, {GUEST_ADDRESS(0x70001afc00), GUEST_ADDRESS(0x70001afbd0)}, {GUEST_ADDRESS(0x700031a0e0), GUEST_ADDRESS(0x700031a0b0)}, {GUEST_ADDRESS(0x7000368330), GUEST_ADDRESS(0x70003682d0)},
    {GUEST_ADDRESS(0x70006786b0), GUEST_ADDRESS(0x7000678650)}, {GUEST_ADDRESS(0x700071dfd0), GUEST_ADDRESS(0x700071df70)}, {GUEST_ADDRESS(0x70007dcb00), GUEST_ADDRESS(0x70007dcb30)}, {GUEST_ADDRESS(0x7000919970), GUEST_ADDRESS(0x70009199a0)},
    {GUEST_ADDRESS(0x70009e2490), GUEST_ADDRESS(0x70009e24a0)}, {GUEST_ADDRESS(0x70009e4280), GUEST_ADDRESS(0x70009e4290)}, {GUEST_ADDRESS(0x7000ab1670), GUEST_ADDRESS(0x7000ab1680)}, {GUEST_ADDRESS(0x7000ab1af0), GUEST_ADDRESS(0x7000ab1b00)},
    {GUEST_ADDRESS(0x7000ab1e80), GUEST_ADDRESS(0x7000ab1e90)}, {GUEST_ADDRESS(0x7000ab2730), GUEST_ADDRESS(0x7000ab2740)}, {GUEST_ADDRESS(0x7000ab49f0), GUEST_ADDRESS(0x7000ab4a00)}, {GUEST_ADDRESS(0x7000ab4a20), GUEST_ADDRESS(0x7000ab4a30)},
    {GUEST_ADDRESS(0x7000ab4a30), GUEST_ADDRESS(0x7000ab4a40)}, {GUEST_ADDRESS(0x7000ab4a50), GUEST_ADDRESS(0x7000ab4a60)}, {GUEST_ADDRESS(0x700028c770), GUEST_ADDRESS(0x700028c740)}, {GUEST_ADDRESS(0x70009d8ae0), GUEST_ADDRESS(0x70009d8af0)},
    {GUEST_ADDRESS(0x70007de080), GUEST_ADDRESS(0x70007de0b0)}, {GUEST_ADDRESS(0x7000a5c350), GUEST_ADDRESS(0x7000a5c360)}, {GUEST_ADDRESS(0x7000aaf230), GUEST_ADDRESS(0x7000aaf240)}, {GUEST_ADDRESS(0x7000319bc0), GUEST_ADDRESS(0x7000319b90)}, {GUEST_ADDRESS(0x70007de440), GUEST_ADDRESS(0x70007de470)}, {GUEST_ADDRESS(0x70009f7300), GUEST_ADDRESS(0x70009f7310)},
    {GUEST_ADDRESS(0x7000a7e090), GUEST_ADDRESS(0x7000a7e0a0)}, {GUEST_ADDRESS(0x7000a99b40), GUEST_ADDRESS(0x7000a99b50)}, {GUEST_ADDRESS(0x7000a9c700), GUEST_ADDRESS(0x7000a9c710)}, {GUEST_ADDRESS(0x700016d060), GUEST_ADDRESS(0x700016d030)}, {GUEST_ADDRESS(0x700017f280), GUEST_ADDRESS(0x700017f250)},
    // The hooks first written for Pikachu 1.0.0 (2026-11-27: Eevee 1.0.0 dumped). Every pair's whole function is the
    // same instruction for instruction with only PC-relative fields (b / bl / adr / adrp / literal loads and adrp's low
    // 12 bits) differing, struct offsets included; the two return addresses follow a bl to the mapped callee. The data
    // segment is laid out alike in both builds (vtables, globals and GOT slots at the same addresses): not translated.
    // (wildbattle.c: map change, throw sequences, capture skip, catch Bag, the engine's ball, nickname)
    {GUEST_ADDRESS(0x700028fb70), GUEST_ADDRESS(0x700028fb40)}, {GUEST_ADDRESS(0x7000a81370), GUEST_ADDRESS(0x7000a81380)}, {GUEST_ADDRESS(0x7000a81e90), GUEST_ADDRESS(0x7000a81ea0)}, {GUEST_ADDRESS(0x7000a81690), GUEST_ADDRESS(0x7000a816a0)},
    {GUEST_ADDRESS(0x7000a8a360), GUEST_ADDRESS(0x7000a8a370)}, {GUEST_ADDRESS(0x7000aa2210), GUEST_ADDRESS(0x7000aa2220)}, {GUEST_ADDRESS(0x70007e5b10), GUEST_ADDRESS(0x70007e5b40)}, {GUEST_ADDRESS(0x70007ebdc0), GUEST_ADDRESS(0x70007ebdf0)},
    {GUEST_ADDRESS(0x70007d2290), GUEST_ADDRESS(0x70007d22c0)}, {GUEST_ADDRESS(0x70007d20b0), GUEST_ADDRESS(0x70007d20e0)}, {GUEST_ADDRESS(0x70007d21a0), GUEST_ADDRESS(0x70007d21d0)}, {GUEST_ADDRESS(0x70007d2380), GUEST_ADDRESS(0x70007d23b0)},
    {GUEST_ADDRESS(0x70007d26d0), GUEST_ADDRESS(0x70007d2700)}, {GUEST_ADDRESS(0x70007d24f0), GUEST_ADDRESS(0x70007d2520)}, {GUEST_ADDRESS(0x70007d25e0), GUEST_ADDRESS(0x70007d2610)}, {GUEST_ADDRESS(0x70007d2800), GUEST_ADDRESS(0x70007d2830)},
    {GUEST_ADDRESS(0x70007d2980), GUEST_ADDRESS(0x70007d29b0)}, {GUEST_ADDRESS(0x70007d2a70), GUEST_ADDRESS(0x70007d2aa0)}, {GUEST_ADDRESS(0x70007d2bb0), GUEST_ADDRESS(0x70007d2be0)}, {GUEST_ADDRESS(0x70007d2d00), GUEST_ADDRESS(0x70007d2d30)},
    {GUEST_ADDRESS(0x70007d2df0), GUEST_ADDRESS(0x70007d2e20)}, {GUEST_ADDRESS(0x70008000e0), GUEST_ADDRESS(0x7000800110)}, {GUEST_ADDRESS(0x7000d2d860), GUEST_ADDRESS(0x7000d2d870)}, {GUEST_ADDRESS(0x700075ee90), GUEST_ADDRESS(0x700075ee30)},
    {GUEST_ADDRESS(0x7000ac11e0), GUEST_ADDRESS(0x7000ac11f0)}, {GUEST_ADDRESS(0x700076bccc), GUEST_ADDRESS(0x700076bc6c)}, {GUEST_ADDRESS(0x700076bcf0), GUEST_ADDRESS(0x700076bc90)}, {GUEST_ADDRESS(0x7000a61ec0), GUEST_ADDRESS(0x7000a61ed0)},
    {GUEST_ADDRESS(0x7000727e60), GUEST_ADDRESS(0x7000727e00)}, {GUEST_ADDRESS(0x7000a6f000), GUEST_ADDRESS(0x7000a6f010)}, {GUEST_ADDRESS(0x7000a6f050), GUEST_ADDRESS(0x7000a6f060)},
    // (fps60.c: scenes at 60, the resource release; fadefx.c: the layout's animation; natscan.c; network.c: CheckFlag and
    // the X menu's return address. The lock is Eevee 0xd2fb88 and the unlock 0xd2fb98, which is Pikachu's lock: both are
    // only ever passed to rt_addr from the runtime, never a running address to rt_call_original)
    {GUEST_ADDRESS(0x700013a200), GUEST_ADDRESS(0x700013a1d0)}, {GUEST_ADDRESS(0x7000039af0), GUEST_ADDRESS(0x7000039af0)}, {GUEST_ADDRESS(0x7000020c80), GUEST_ADDRESS(0x7000020c80)}, {GUEST_ADDRESS(0x70006460d0), GUEST_ADDRESS(0x7000646070)},
    {GUEST_ADDRESS(0x700002ead0), GUEST_ADDRESS(0x700002ead0)}, {GUEST_ADDRESS(0x7000d2fb88), GUEST_ADDRESS(0x7000d2fb98)}, {GUEST_ADDRESS(0x7000d2fb98), GUEST_ADDRESS(0x7000d2fba8)}, {GUEST_ADDRESS(0x700002ed00), GUEST_ADDRESS(0x700002ed00)},
    {GUEST_ADDRESS(0x700002ee60), GUEST_ADDRESS(0x700002ee60)}, {GUEST_ADDRESS(0x70005ed180), GUEST_ADDRESS(0x70005ed120)}, {GUEST_ADDRESS(0x7000663710), GUEST_ADDRESS(0x70006636b0)},
    {GUEST_ADDRESS(0x7000624cc0), GUEST_ADDRESS(0x7000624c60)}, {GUEST_ADDRESS(0x70005e16b0), GUEST_ADDRESS(0x70005e1650)}, {GUEST_ADDRESS(0x70005e30f0), GUEST_ADDRESS(0x70005e3090)}, {GUEST_ADDRESS(0x7000644c90), GUEST_ADDRESS(0x7000644c30)},
    {GUEST_ADDRESS(0x70005e3000), GUEST_ADDRESS(0x70005e2fa0)}, {GUEST_ADDRESS(0x70001c3fb0), GUEST_ADDRESS(0x70001c3f80)}, {GUEST_ADDRESS(0x700092b9f0), GUEST_ADDRESS(0x700092ba00)},
};
// Let's Go Eevee 1.0.2 (the update: the code moved by up to -0x130; the data, globals and GOT slots are where they
// were). The four not unique by addrmap (two destructors, the factory, the frame constructor) by their neighbours' offset,
// checked instruction by instruction.
static const uint64_t k_eevee_102[][2] = {
    {GUEST_ADDRESS(0x70000395f0), GUEST_ADDRESS(0x70000395f0)}, {GUEST_ADDRESS(0x7000039600), GUEST_ADDRESS(0x7000039600)}, {GUEST_ADDRESS(0x700004eb50), GUEST_ADDRESS(0x700004eb50)}, {GUEST_ADDRESS(0x700011ece0), GUEST_ADDRESS(0x700011ece0)},
    {GUEST_ADDRESS(0x700011ee50), GUEST_ADDRESS(0x700011ee50)}, {GUEST_ADDRESS(0x700016d060), GUEST_ADDRESS(0x700016cff0)}, {GUEST_ADDRESS(0x700017f0a0), GUEST_ADDRESS(0x700017f030)}, {GUEST_ADDRESS(0x700017f280), GUEST_ADDRESS(0x700017f210)},
    {GUEST_ADDRESS(0x70001809f0), GUEST_ADDRESS(0x7000180980)}, {GUEST_ADDRESS(0x7000180a20), GUEST_ADDRESS(0x70001809b0)}, {GUEST_ADDRESS(0x7000180a40), GUEST_ADDRESS(0x70001809d0)}, {GUEST_ADDRESS(0x7000180a70), GUEST_ADDRESS(0x7000180a00)},
    {GUEST_ADDRESS(0x7000197e90), GUEST_ADDRESS(0x7000197e20)}, {GUEST_ADDRESS(0x7000198b20), GUEST_ADDRESS(0x7000198ab0)}, {GUEST_ADDRESS(0x70001afc00), GUEST_ADDRESS(0x70001afb90)}, {GUEST_ADDRESS(0x700020b810), GUEST_ADDRESS(0x700020b6e0)},
    {GUEST_ADDRESS(0x70002185d0), GUEST_ADDRESS(0x70002184a0)}, {GUEST_ADDRESS(0x70002186a0), GUEST_ADDRESS(0x7000218570)}, {GUEST_ADDRESS(0x700021b720), GUEST_ADDRESS(0x700021b5f0)}, {GUEST_ADDRESS(0x70002462e0), GUEST_ADDRESS(0x70002461b0)},
    {GUEST_ADDRESS(0x7000289ac0), GUEST_ADDRESS(0x7000289990)}, {GUEST_ADDRESS(0x7000289b40), GUEST_ADDRESS(0x7000289a10)}, {GUEST_ADDRESS(0x7000289f60), GUEST_ADDRESS(0x7000289e30)}, {GUEST_ADDRESS(0x7000289fd0), GUEST_ADDRESS(0x7000289ea0)},
    {GUEST_ADDRESS(0x700028bb60), GUEST_ADDRESS(0x700028ba30)}, {GUEST_ADDRESS(0x700028be80), GUEST_ADDRESS(0x700028bd50)}, {GUEST_ADDRESS(0x700028c770), GUEST_ADDRESS(0x700028c640)}, {GUEST_ADDRESS(0x700028ef70), GUEST_ADDRESS(0x700028ee40)},
    {GUEST_ADDRESS(0x70002bad00), GUEST_ADDRESS(0x70002babd0)}, {GUEST_ADDRESS(0x70002f60c0), GUEST_ADDRESS(0x70002f5f90)}, {GUEST_ADDRESS(0x70002f65d0), GUEST_ADDRESS(0x70002f64a0)}, {GUEST_ADDRESS(0x70002f78d0), GUEST_ADDRESS(0x70002f77a0)},
    {GUEST_ADDRESS(0x70002f8bb0), GUEST_ADDRESS(0x70002f8a80)}, {GUEST_ADDRESS(0x70003058f0), GUEST_ADDRESS(0x70003057c0)}, {GUEST_ADDRESS(0x7000305a98), GUEST_ADDRESS(0x7000305968)}, {GUEST_ADDRESS(0x7000305ad0), GUEST_ADDRESS(0x70003059a0)},
    {GUEST_ADDRESS(0x7000319bc0), GUEST_ADDRESS(0x7000319a90)}, {GUEST_ADDRESS(0x700031a0e0), GUEST_ADDRESS(0x7000319fb0)}, {GUEST_ADDRESS(0x7000368330), GUEST_ADDRESS(0x7000368200)}, {GUEST_ADDRESS(0x70006237b0), GUEST_ADDRESS(0x7000623680)},
    {GUEST_ADDRESS(0x7000641190), GUEST_ADDRESS(0x7000641060)}, {GUEST_ADDRESS(0x7000663660), GUEST_ADDRESS(0x7000663530)}, {GUEST_ADDRESS(0x7000664cd0), GUEST_ADDRESS(0x7000664ba0)}, {GUEST_ADDRESS(0x70006786b0), GUEST_ADDRESS(0x7000678580)},
    {GUEST_ADDRESS(0x700071dfd0), GUEST_ADDRESS(0x700071dea0)}, {GUEST_ADDRESS(0x70007dcb00), GUEST_ADDRESS(0x70007dc9d0)}, {GUEST_ADDRESS(0x70007de080), GUEST_ADDRESS(0x70007ddf50)}, {GUEST_ADDRESS(0x70007de440), GUEST_ADDRESS(0x70007de310)},
    {GUEST_ADDRESS(0x70009114b0), GUEST_ADDRESS(0x7000911380)}, {GUEST_ADDRESS(0x7000912640), GUEST_ADDRESS(0x7000912510)}, {GUEST_ADDRESS(0x7000919970), GUEST_ADDRESS(0x7000919840)}, {GUEST_ADDRESS(0x70009d8ae0), GUEST_ADDRESS(0x70009d8a20)},
    {GUEST_ADDRESS(0x70009e2490), GUEST_ADDRESS(0x70009e23d0)}, {GUEST_ADDRESS(0x70009e4280), GUEST_ADDRESS(0x70009e41c0)}, {GUEST_ADDRESS(0x70009f7300), GUEST_ADDRESS(0x70009f7240)}, {GUEST_ADDRESS(0x7000a5c350), GUEST_ADDRESS(0x7000a5c290)},
    {GUEST_ADDRESS(0x7000a7e090), GUEST_ADDRESS(0x7000a7dfd0)}, {GUEST_ADDRESS(0x7000a99b40), GUEST_ADDRESS(0x7000a99a80)}, {GUEST_ADDRESS(0x7000a9c700), GUEST_ADDRESS(0x7000a9c640)}, {GUEST_ADDRESS(0x7000aaac10), GUEST_ADDRESS(0x7000aaab50)},
    {GUEST_ADDRESS(0x7000aaf230), GUEST_ADDRESS(0x7000aaf170)}, {GUEST_ADDRESS(0x7000ab1670), GUEST_ADDRESS(0x7000ab15b0)}, {GUEST_ADDRESS(0x7000ab1af0), GUEST_ADDRESS(0x7000ab1a30)}, {GUEST_ADDRESS(0x7000ab1e80), GUEST_ADDRESS(0x7000ab1dc0)},
    {GUEST_ADDRESS(0x7000ab2730), GUEST_ADDRESS(0x7000ab2670)}, {GUEST_ADDRESS(0x7000ab49f0), GUEST_ADDRESS(0x7000ab4930)}, {GUEST_ADDRESS(0x7000ab4a20), GUEST_ADDRESS(0x7000ab4960)}, {GUEST_ADDRESS(0x7000ab4a30), GUEST_ADDRESS(0x7000ab4970)},
    {GUEST_ADDRESS(0x7000ab4a50), GUEST_ADDRESS(0x7000ab4990)},
};
static int g_build = -1;  // GAME_BUILD_* (runtime/gamesetup.h); -1 before the first boot
int rt_game_build(void) { return g_build; }
// Eevee 1.0.0 or Pikachu 1.0.0: the builds every hook address is known for (Eevee 1.0.2's table has only the older
// part). The features built on the later hooks (catching in the battle, scenes at 60, the red transition...) check it.
bool rt_game_build_full(void) { return g_build == GAME_BUILD_EEVEE_100 || g_build == GAME_BUILD_PIKACHU_100; }

// The running build's table (NULL: Eevee 1.0.0 itself, or a build without one)
static const uint64_t (*build_table(size_t *n))[2] {
#define TABLE(t) (*n = sizeof t / sizeof *t, t)
    if (g_build == GAME_BUILD_PIKACHU_100) return TABLE(k_pikachu_100);
    if (g_build == GAME_BUILD_EEVEE_102) return TABLE(k_eevee_102);
#undef TABLE
    *n = 0;
    return NULL;
}

uint64_t rt_addr(uint64_t eevee) {
    if (g_build == GAME_BUILD_EEVEE_100 || g_build < 0) return eevee;
    size_t n;
    const uint64_t (*t)[2] = build_table(&n);
    for (size_t i = 0; i < n; i++)
        if (t[i][0] == eevee) return t[i][1];
    return 0;
}

#define NREG 256
static struct { uint64_t addr; FnHook fn; bool user; } regs[NREG];
static int nregs;

// The filter again, from what wants the entries now (after a change of the profiler's or a memory watch's state)
void rt_fnhook_sync(void) {
#ifdef __ANDROID__
    extern volatile int g_watch_active;
    bool all = g_fnprof || g_watch_active;
#else
    bool all = g_fnprof;
#endif
    if (all) { memset(g_fnhook_bits, 0xff, sizeof g_fnhook_bits); return; }
    // (the hooked ones' bits set first, then the others cleared: a hooked function's bit is never seen clear)
    static uint8_t want[sizeof g_fnhook_bits];
    memset(want, 0, sizeof want);
    for (int i = 0; i < NHOOK; i++)
        if (hooks[i].addr) want[(hooks[i].addr >> 5) & 8191] |= (uint8_t)(1u << ((hooks[i].addr >> 2) & 7));
    for (size_t i = 0; i < sizeof want; i++) g_fnhook_bits[i] |= want[i];
    for (size_t i = 0; i < sizeof want; i++) g_fnhook_bits[i] = want[i];
}

static void add_hook(uint64_t addr, FnHook fn) {
    if (!addr) return;
    uint32_t s = (uint32_t)((addr >> 2) * 0x9E3779B1u) & (NHOOK - 1);
    while (hooks[s].addr && hooks[s].addr != addr) s = (s + 1) & (NHOOK - 1);
    // (the function before the address: hooks are also added while the game runs - the F12 menu's frame rate - and a
    // thread looking the slot up must not find the address without its function)
    hooks[s].fn = fn;
    atomic_thread_fence(memory_order_release);
    hooks[s].addr = addr;
    g_fnhook = 1;
    g_fnhook_bits[(addr >> 5) & 8191] |= (uint8_t)(1u << ((addr >> 2) & 7));
}

static void reg(uint64_t addr, FnHook fn, bool user) {
    for (int i = 0; i < nregs; i++)
        if (regs[i].addr == addr && regs[i].user == user) { regs[i].fn = fn; goto add; }
    if (nregs == NREG) { LOG("[fnhook] too many hooks\n"); return; }
    regs[nregs].addr = addr, regs[nregs].fn = fn, regs[nregs].user = user, nregs++;
add:
    if (user) add_hook(addr, fn);
    else if (g_build >= 0) {
        uint64_t a = rt_addr(addr);
        if (!a) LOG("[fnhook] %llx: no such function in this build\n", (unsigned long long)addr);
        add_hook(a, fn);
    }
}

void rt_register_fnhook(uint64_t addr, FnHook fn) { reg(addr, fn, false); }
// A hook at an address of the running build as it is (research: LARECOMP_STEP_SCALE, as LARECOMP_HOOK_DUMP's)
void rt_register_fnhook_raw(uint64_t addr, FnHook fn) { reg(addr, fn, true); }

void rt_fnhook_set_build(int build) {
    if (build == g_build) return;
    g_build = build;
    memset(hooks, 0, sizeof hooks);
    g_fnhook = 0;
    rt_fnhook_sync();
    int n = nregs;
    nregs = 0;
    for (int i = 0; i < n; i++) reg(regs[i].addr, regs[i].fn, regs[i].user);
}

// (Every game function's entry passes here: the table first - bypass only ever names a hooked function, and the
// thread-local read cost every call)
#ifdef __ANDROID__
extern volatile int g_watch_rearm, g_watch_active;  // (runtime/hle/memwatch_android.c: a watched page protected again;
extern __thread uint64_t t_watch_hist[16];          //  the functions entered last on this thread, while a watch is on)
extern __thread unsigned t_watch_hi;
extern __thread Cpu *t_watch_cpu;
void memwatch_rearm(void);
#endif
int rt_fnhook(Cpu *c, uint64_t addr) {
#ifdef __ANDROID__
    if (__builtin_expect(g_watch_rearm, 0)) memwatch_rearm();
    if (__builtin_expect(g_watch_active, 0)) t_watch_hist[t_watch_hi++ & 15] = addr, t_watch_cpu = c;  // (who called the store's function)
#endif
    if (__builtin_expect(g_fnprof, 0)) fnprof_hit(addr, c->x[30], c->x[0]);
    uint32_t s = (uint32_t)((addr >> 2) * 0x9E3779B1u) & (NHOOK - 1);
    while (hooks[s].addr) {
        if (hooks[s].addr == addr) {
            if (bypass == addr) { bypass = 0; return 0; }
            return hooks[s].fn(c, addr);
        }
        s = (s + 1) & (NHOOK - 1);
    }
    return 0;
}

// The game's function at addr (gamelib tables), run as if called: x0.. as set by the caller of the hook.
// addr: the hooked function (as the hook received it) or an Eevee 1.0.0 address from the runtime's code (translated).
// A pointer read from the game's memory (a vtable entry, a callback) is the running build's own address and goes to
// rt_call_running instead: on Pikachu it can equal an Eevee key of the table (Pikachu's vtables point at its
// f_7000a6f000, which is also the Eevee key for Pikachu's f_7000a6f010) and would be sent to another function.
void rt_call_running(Cpu *c, uint64_t addr);
void rt_call_original(Cpu *c, uint64_t addr) {
    size_t n;
    const uint64_t (*bt)[2] = build_table(&n);
    for (size_t i = 0; i < n; i++)
        if (bt[i][0] == addr) { addr = bt[i][1]; break; }
    rt_call_running(c, addr);
}

// The running build's function at addr, untranslated (otherwise as rt_call_original: its own hook is passed over).
void rt_call_running(Cpu *c, uint64_t addr) {
    const GameLibTables *t = gamelib_tables();
    for (uint32_t m = 0; t && m < t->nmods; m++) {
        const GameLibModule *md = &t->mods[m];
        uint64_t lo = 0, hi = *md->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (md->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < *md->count && md->addrs[lo] == addr) {
            bypass = addr;
            md->fns[lo](c);
            bypass = 0;  // (a function with no hook never took it: rt_fnhook reads it only on a hooked address)
            return;
        }
    }
    LOG("[fnhook] no game function at %llx\n", (unsigned long long)addr);
}

// ---- LARECOMP_HOOK_DUMP
typedef struct { uint64_t addr; int nargs; struct { int reg, deref; uint32_t len; } arg[8]; _Atomic int hits; } Dump;
static Dump dumps[32];
static int ndumps, dump_max = 4;

static bool guest_ptr(uint64_t p) { return p >= GUEST_ADDRESS(0x7000000000ull) && p < GUEST_ADDRESS(0x7800000000ull); }

static void hexdump(const char *what, uint64_t p, uint32_t len) {
    LOG("[hook]   %s @%llx (%u bytes):\n", what, (unsigned long long)p, len);
    if (!guest_ptr(p)) { LOG("[hook]     (not guest memory)\n"); return; }
    const uint8_t *b = (const uint8_t *)(uintptr_t)p;
    for (uint32_t o = 0; o < len; o += 16) {
        char line[128];
        int n = snprintf(line, sizeof line, "[hook]     +%03x:", o);
        for (uint32_t k = 0; k < 16 && o + k < len; k += 4) n += snprintf(line + n, sizeof line - n, " %08x", *(const uint32_t *)(b + o + k));
        LOG("%s\n", line);
    }
}

static long dump_from = -1, dump_to = -1;  // LARECOMP_HOOK_DUMP_FRAMES=<first>-<last>: only during those presents

static int dump_hook(Cpu *c, uint64_t addr) {
    extern uint64_t renderer_present_count(void);
    uint64_t frame = renderer_present_count();
    if (dump_from >= 0 && ((long)frame < dump_from || (long)frame > dump_to)) return 0;
    for (int i = 0; i < ndumps; i++) {
        Dump *d = &dumps[i];
        if (d->addr != addr || atomic_fetch_add(&d->hits, 1) >= dump_max) continue;
        LOG("[hook] f%llu %llx entered (#%d) from lr %llx: x0 %llx x1 %llx x2 %llx x3 %llx x4 %llx x5 %llx x6 %llx x7 %llx\n",
            (unsigned long long)frame, (unsigned long long)addr, d->hits, (unsigned long long)c->x[30], (unsigned long long)c->x[0], (unsigned long long)c->x[1],
            (unsigned long long)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned long long)c->x[5],
            (unsigned long long)c->x[6], (unsigned long long)c->x[7]);
        for (int k = 0; k < d->nargs; k++) {
            uint64_t p = c->x[d->arg[k].reg];
            char what[16];
            snprintf(what, sizeof what, "%sx%d", d->arg[k].deref ? "*" : "", d->arg[k].reg);
            if (d->arg[k].deref) p = guest_ptr(p) ? *(const uint64_t *)(uintptr_t)p : 0;
            hexdump(what, p, d->arg[k].len);
        }
    }
    return 0;  // (the game's function runs as usual)
}

__attribute__((constructor)) static void hook_dump_init(void) {
    const char *e = getenv("LARECOMP_HOOK_DUMP");
    if (!e) return;
    if (getenv("LARECOMP_HOOK_DUMP_MAX")) dump_max = atoi(getenv("LARECOMP_HOOK_DUMP_MAX"));
    if (getenv("LARECOMP_HOOK_DUMP_FRAMES")) {
        const char *f = getenv("LARECOMP_HOOK_DUMP_FRAMES");
        dump_from = atol(f);
        dump_to = strchr(f, '-') ? atol(strchr(f, '-') + 1) : dump_from;
    }
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", e);
    for (char *fn = strtok(buf, ";"); fn && ndumps < 32; fn = strtok(NULL, ";")) {
        Dump *d = &dumps[ndumps];
        char *colon = strchr(fn, ':');
        d->addr = strtoull(fn, NULL, 16);
        for (char *a = colon ? colon + 1 : NULL; a && *a && d->nargs < 8;) {
            int deref = *a == '*';
            if (deref) a++;
            if (*a != 'x') break;
            int reg = (int)strtol(a + 1, &a, 10);
            uint32_t len = *a == ':' ? (uint32_t)strtoul(a + 1, &a, 16) : 0x40;
            d->arg[d->nargs].reg = reg;
            d->arg[d->nargs].deref = deref;
            d->arg[d->nargs].len = len;
            d->nargs++;
            while (*a == ',') a++;
        }
        ndumps++;
    }
    for (int i = 0; i < ndumps; i++) reg(dumps[i].addr, dump_hook, true);
}
