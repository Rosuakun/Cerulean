// Better Chaining (Cerulean's sidebar; larecomp.ini better_chaining): a catch combo's extra shiny rolls on every spawn of
// the chained species while the combo lasts, instead of only on the first one after it went up.
//
// The game's catch combo lives in the game data object G = [[GOT 0x70015fad08]] + 0x98 (addresses here: Pikachu 1.0.0,
// the hook's own is Eevee 1.0.0's):
//  - [G+0xa68] the chained species, [G+0xa70] the count (capped at 999), [G+0xa78] a "bonus waiting" byte;
//  - f_70001349e0(G, species), after a catch: the same species counts one more and, from a count of 2, sets the byte;
//    another species starts a new combo of 1 with the byte clear;
//  - the two spawn builders (f_70003054d0, f_70003056c0) fill the spawn's spec: [spec+0x50] = the count
//    for the chained species (0 for others), and, for the chained species only, [spec+0x58] = the byte (f_7000134ac0),
//    then clear it (f_70001349d0) - so only the next spawn of that species sees it;
//  - the configuration builder f_70002f65a0 -> f_70002f6730 makes the shiny rolls: 1, 3 with the Shiny Charm (item 632),
//    +1 when f_70001c48b0 answers 2 (a lure, as I read it), and with [spec+0x58] set: +3 for a count of 11-20, +7 for
//    21-30, +11 above 30 (byte +0x25 of the Pokémon's spec). The count's other use (the guaranteed perfect IVs, 2f69ac)
//    doesn't look at the byte.
// So answering "set" from the byte's getter while the option is on gives every spawn of the chained species the bonus its
// count earns; the count thresholds and the species test stay the game's own, the byte is still cleared as usual (off
// again = the game's behaviour from the next combo step), and nothing in the save changes. The getter has no other caller.
// Both 1.0.0 builds (runtime/fnhook.c's table); Eevee 1.0.2 has no address for it and keeps the game's behaviour.
#include <stdbool.h>
#include <stdint.h>

#include "../hle.h"
#include "../settings.h"

void rt_register_fnhook(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));  // runtime/fnhook.c
uint64_t rt_addr(uint64_t eevee);
bool rt_game_build_full(void);
uint64_t renderer_game_frame(void);

#define R8(p, o) (*(volatile uint8_t *)((uintptr_t)(p) + (o)))
#define R32(p, o) (*(volatile uint32_t *)((uintptr_t)(p) + (o)))
#define R64(p, o) (*(volatile uint64_t *)((uintptr_t)(p) + (o)))

#define COMBO_BONUS_WAITING GUEST_ADDRESS(0x7000134af0ull)  // (x0 = G) -> the byte [G+0xa78]

static bool g_available;

// Called by the spawn builders only for a spawn of the chained species (they test [G+0xa68] first)
static int bonus_waiting_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_settings.better_chaining) return 0;  // (the game's own answer)
    uint64_t g = c->x[0];
    uint32_t species = R32(g, 0xa68);
    uint64_t count = R64(g, 0xa70);
    bool game = R8(g, 0xa78) & 1;
    // (the log: one line when the combo changes, then every 10th spawn at the same combo)
    static uint32_t last_species;
    static uint64_t last_count, spawns;
    if (species != last_species || count != last_count) last_species = species, last_count = count, spawns = 0;
    if (spawns++ % 10 == 0)
        LOG("[chain] f%llu spawn of species %u at combo %llu: bonus rolls on (the game's own: %s; spawn %llu at this combo)\n",
            (unsigned long long)renderer_game_frame(), species, (unsigned long long)count, game ? "on" : "off",
            (unsigned long long)spawns);
    c->x[0] = 1;
    return 1;
}

bool chaining_available(void) { return g_available; }

// At each boot, once the build is known (runtime/main.c). The setting is read on every call, so the sidebar's switch
// applies from the next spawn.
void chaining_configure(void) {
    g_available = rt_game_build_full() && rt_addr(COMBO_BONUS_WAITING) != 0;
    if (g_available) rt_register_fnhook(COMBO_BONUS_WAITING, bonus_waiting_hook);
    LOG("[chain] Better Chaining %s\n", !g_available ? "unavailable in this build" : g_settings.better_chaining ? "on" : "off");
}
