// Wild battles (experimental, docs/MODO-BATALHA.md): touching a wild Pokémon starts a battle (the game's "static
// encounter" process: Snorlax, the legendary birds, Mewtwo) instead of the Pokémon GO-style capture.
//
// How the game does a static battle (docs/MODO-BATALHA.md, stage 3c): a script command builds a process of class A
// (factory f_700017f0a0, constructor f_7000289ac0, object of 0xA8 bytes) whose [+0x98] holds the battle's 64-bit hash;
// its state machine loads bin/script_event_data/event_encount.bin (0x40-byte records), looks the hash up
// (f_70002bad00(table, &key) -> parsed record of 0x59 bytes), fills the battle configuration from the record
// (f_70002f60c0) and starts the battle. Here:
//  - the capture's entry point (f_700028ef70: x0 = the process manager, x1 = the allocator) builds a class A process
//    through that factory instead of the capture scene;
//  - the constructor hook then writes our own hash in [+0x98];
//  - the lookup hook answers that hash with a record of our own: Snorlax's real record as the mould (so everything the
//    game keeps in it stays valid) with the species, level and moves replaced.
// Catching during the battle (stage 6, below): the menu's fifth button, CATCH (runtime/hle/catch_button.c), ends the
// battle into the game's own capture with a catch rate raised by the wild Pokémon's HP and status, one ball at a time
// (a throw that doesn't hold brings the battle back, HP and status kept); a wild Pokémon that faints is lost.
// LARECOMP_WILDBATTLE=1 turns it on. Test settings (until the touched Pokémon is read): LARECOMP_WILDBATTLE_SPECIES=<n>
// (default 19), _LEVEL=<n> (3), _MOVES=<a,b,c,d> (33,45,0,0), _MAX=<n> (battles per run, default 1), _A6=1 (the "mode 3"
// flag of the process), _STATE_LOG=1 (log the process' state changes); the catch's: docs/DEPURACAO.md.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "../hle.h"
#include "../settings.h"

void rt_register_fnhook(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));  // runtime/fnhook.c
void rt_call_original(Cpu *c, uint64_t addr);
void rt_call_running(Cpu *c, uint64_t addr);    // runtime/fnhook.c: a running-build address (a pointer read from memory), untranslated
uint64_t rt_addr(uint64_t eevee);  // runtime/fnhook.c: an Eevee 1.0.0 address in the running build (0: unknown build)
uint64_t renderer_game_frame(void);

#define ENCOUNTER_TRIGGER GUEST_ADDRESS(0x7000305ad0ull)  // a touched wild Pokémon (x0 = it, x1 -> the world's object): starts the capture
#define GOT_ALLOCATOR GUEST_ADDRESS(0x70015faab8ull)      // GOT slot -> pointer to the object holding the allocator at +0x68
#define CLASS_A_DTOR0 GUEST_ADDRESS(0x7000289f60ull)
#define CLASS_A_DTOR1 GUEST_ADDRESS(0x7000289fd0ull)
#define STATIC_FACTORY GUEST_ADDRESS(0x700017f0a0ull)  // (x0 manager, x1 allocator, x8 -> out handle): creates a class A process
#define STATIC_CTOR GUEST_ADDRESS(0x7000289ac0ull)     // class A constructor (x0 = the object)
#define TABLE_LOOKUP GUEST_ADDRESS(0x70002bad00ull)    // (x0 table, x1 -> u64 key) -> parsed record
#define SNORLAX_HASH 0x343e35139d576e27ull
#define WILD_HASH 0x57494c4442415454ull  // "WILDBATT": ours

static bool g_pending;  // the next class A constructor is ours
static int g_count, g_max = 1;
static int g_species = 19, g_level = 3, g_moves[4] = {33, 45, 0, 0};
static int g_a6;

#define R32(p, o) (*(volatile uint32_t *)((uintptr_t)(p) + (o)))
#define R8(p, o) (*(volatile uint8_t *)((uintptr_t)(p) + (o)))
#define R64(p, o) (*(volatile uint64_t *)((uintptr_t)(p) + (o)))

// The encounter trigger replaced whole: the game's own one starts the capture scene (f_700028ef70) and then keeps
// configuring the handle it gets back, which a battle process can't take. x1 -> [x1] -> [+0x68] is the process manager,
// [[*GOT 0x70015faab8]+0x68] the allocator (both as in the game's call to f_700028ef70).
static bool g_active;  // a static battle process of ours is alive: the touch that keeps calling the trigger is swallowed
// Catching during the battle (stage 6, below): what the player asked for and the wild Pokémon's state when the battle ended
static struct {
    bool requested;  // the player asked to catch: the run away that ends the battle is a catch
    bool catching;   // the capture after our battle is running (its catch rate is ours)
    bool have;       // hp / max_hp / status are the wild Pokémon's, from the battle that just ended
    unsigned hp, max_hp, status;  // status: pml's 1 paralysis, 2 sleep, 3 freeze, 4 burn, 5 poison (0 none)
    int choices;     // menu choices in this battle (LARECOMP_WILDBATTLE_AUTOCATCH)
    bool chose;      // the menu was answered in this battle (the quick opening's end)
    bool ended;      // this battle's end (the battle event's state 5) was handled
    bool caught;     // a throw of this capture held (its shake checks: 4)
    int throws;      // throws judged in this capture
    bool rebattle;   // the capture ended without the Pokémon: the battle starts again with its HP and status
    bool their_turn; // ... after a ball that broke: the throw was the player's turn, the wild Pokémon moves first
    uint8_t status_raw[5][8];  // the battle's own status blocks (+0xa0.., below), put back in the next battle
    bool sure;       // Traditional Catching Mode: the throw was judged in the battle and held; the capture can't fail
    bool skipped;    // ... and its capture was sent from its opening to its result (capture_sm_hook)
    int balls;       // Traditional Catching Mode: balls thrown in this battle (the result's "First Throw")
} g_catch;
static uint64_t g_mgr, g_alloc;  // the process manager and allocator of the touch that started the battle (again: the same)
static int g_broke;  // (defined below, with the run away that fails)
static uint64_t g_client;  // (below: the battle client, seq_play_hook)
static bool play_sequence(Cpu *c, const char *path);
static void nickname_ask(void);
static void nickname_set(Cpu *c, uint64_t w);
// The throw's sequence and the turn that waits for it (throw_wait_hook, below)
enum { THROW_NONE, THROW_PENDING, THROW_PLAYING };
static struct {
    int state;
    char path[160];
    bool have_win;             // the broke-free line's window call was kept (msgwin_hook)
    uint64_t win, str, flag;   // ... its arguments
    uint64_t since;            // the frame the sequence started in
    bool no_line;              // the kept line isn't shown after the sequence (the throw that held)
} g_throw;
// Traditional Catching Mode's menu (stage C, below): CATCH opens the battle's own Bag screen on the balls and berries
static bool g_catch_bag;               // the Bag screen's lists are the catch items (battle_pocket_hook)
static bool catch_bag_open(Cpu *c, bool on);
static uint32_t g_berry;               // the berry fed in this battle (its item; 0 none), until a ball breaks
static double berry_factor(void) { return g_berry == 164 ? 1.5 : g_berry == 861 ? 2.25 : g_berry == 862 ? 4.0 : 1.0; }  // (the capture's own: [W+0x1d8..], read on the RP6)
static void berry_fed(Cpu *c);
static bool g_ball_playing;            // the engine's ball: our throw's sequence is playing (ball_act_hook)
static bool g_nick_line;               // the nickname's question is being made (nickname_prompt, msg_hook)
extern uint64_t g_wild_bpp;
bool wildbattle_traditional_catch(void);
static uint64_t g_bag_ui, g_bag_out;   // f_7000ac11f0's arguments in this battle (bag_lists_hook)

// The touched Pokémon's own battle/capture configuration: the object (0x2b8 bytes) that f_70003058f0 builds from the wild Pokémon (species, form, level, nature,
// IVs, shiny...); the battle's configuration is the same kind of object, filled by f_70002f60c0 from a table record. So
// instead of trusting a hand-made record, the trigger keeps a copy of the real configuration and the hook on f_70002f60c0
// lays it over the record-built one (keeping the word at +0x298, which that function sets to 1 for a static battle).
// LARECOMP_WILDBATTLE_USECFG=0 keeps the synthetic record (species / level from LARECOMP_WILDBATTLE_*).
#define CFG_SIZE 0x2b8
#define CONFIG_FROM_RECORD GUEST_ADDRESS(0x70002f60c0ull)  // (x0 = configuration, x1 = record)
static uint8_t g_cfg[CFG_SIZE] __attribute__((aligned(16)));
static bool g_cfg_valid, g_usecfg;  // (off: copying the builder's configuration crashed; see docs/MODO-BATALHA.md)
static uint8_t g_rec[0x60] __attribute__((aligned(16)));  // (the synthetic record, below)

#define CONFIG_BUILD GUEST_ADDRESS(0x70002f65d0ull)         // (x0 = configuration object, x1 = allocator, x2 = struct, x8 = out): fills it
#define WILD_BUILDER_RETURN GUEST_ADDRESS(0x7000305a98ull)  // the return address of its call inside f_70003058f0, the wild Pokémon's builder
// f_70003058f0 runs in the same update as the trigger, right before it, so the last configuration it built is the touched
// Pokémon's: keep a copy (the species is the word at +0x58, as in the record-built one).
// Research (LARECOMP_WILDBATTLE_LOGPOKE=1): the wild builder f_70003058f0 gets x1 -> holder -> P, the Pokémon's own object.
// Log what the game reads from it (species f_70002185d0, form f_70002186a0, and the raw fields the builder copies), to
// compare with what the capture screen shows (species name, level).
#define WILD_BUILDER GUEST_ADDRESS(0x70003058f0ull)
// What the builder reads from the touched Pokémon's object P (docs/MODO-BATALHA.md): species f_70002185d0(P), form
// f_70002186a0(P), level = byte P+0xf0c, IVs = six bytes P+0xf18, +0xf1c, ... +0xf2c, gender = word P+0x40c (0 male, 1 female,
// else none: the builder turns it into 1 / 2 / 0, the record's fixed-gender codes), shiny = byte P+0x410 (not 0: the
// spec's shiny mode 1 = shiny, else 2 = not shiny), size = the u16 scalars P+0xf10 / P+0xf12 (spec +0x4a / +0x4c).
static bool g_wild_valid;
static uint32_t g_wild_species, g_wild_form, g_wild_level, g_wild_gender;
static int8_t g_wild_iv[6];
static bool g_wild_shiny;
static uint16_t g_wild_size[2];  // (P+0xf10, P+0xf12)
static bool g_explicit;  // LARECOMP_WILDBATTLE_SPECIES given: that one, whatever was touched
static bool g_moves_given;  // LARECOMP_WILDBATTLE_MOVES given: those moves, not the level-up ones
static int logpoke_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    uint64_t holder = c->x[1], p = R64(holder, 0);
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->x[0] = p;
    rt_call_original(c, GUEST_ADDRESS(0x70002185d0ull));
    uint64_t species = c->x[0] & 0xffff;
    c->x[0] = p;
    rt_call_original(c, GUEST_ADDRESS(0x70002186a0ull));
    uint64_t form = c->x[0] & 0xff;
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr;
    c->sp = sp;
    g_wild_species = (uint32_t)species;
    g_wild_form = (uint32_t)form;
    g_wild_level = R8(p, 0xf0c);
    g_wild_gender = R32(p, 0x40c) == 0 ? 1 : R32(p, 0x40c) == 1 ? 2 : 0;
    for (int i = 0; i < 6; i++) g_wild_iv[i] = (int8_t)R8(p, 0xf18 + 4 * i);
    g_wild_shiny = R8(p, 0x410) != 0;
    g_wild_size[0] = *(volatile uint16_t *)(uintptr_t)(p + 0xf10);
    g_wild_size[1] = *(volatile uint16_t *)(uintptr_t)(p + 0xf12);
    g_wild_valid = true;
    if (!getenv("LARECOMP_WILDBATTLE_LOGPOKE")) return 0;
    LOG("[wild] f%llu builder: P %llx species %llu form %llu | +f0c %u +f10 %u +f12 %u | +f18..f2c %d %d %d %d %d %d | +40c %u +410 %u\n",
        (unsigned long long)renderer_game_frame(), (unsigned long long)p, (unsigned long long)species, (unsigned long long)form,
        R8(p, 0xf0c), (unsigned)(*(volatile uint16_t *)(uintptr_t)(p + 0xf10)), (unsigned)(*(volatile uint16_t *)(uintptr_t)(p + 0xf12)),
        (int8_t)R8(p, 0xf18), (int8_t)R8(p, 0xf1c), (int8_t)R8(p, 0xf20), (int8_t)R8(p, 0xf24), (int8_t)R8(p, 0xf28), (int8_t)R8(p, 0xf2c),
        R32(p, 0x40c), R8(p, 0x410));
    if (atoi(getenv("LARECOMP_WILDBATTLE_LOGPOKE")) >= 2) {   // the whole object, to find where the level lives by comparing with the capture screen (build/poke_<present>.bin)
        char path[96];
        snprintf(path, sizeof path, "build/poke_%llu.bin", (unsigned long long)renderer_game_frame());
        FILE *f = fopen(path, "wb");
        if (f) { fwrite((const void *)(uintptr_t)p, 1, 0x1100, f); fclose(f); }
    }
    return 0;  // (the builder runs)
}

// Test switches for the shiny / size path: debug.lgpe.wildshiny 1 makes every wild Pokémon built from now on shiny (its
// spec's shiny mode "roll" -> 1), debug.lgpe.wildsize <0-255> gives them both size scalars (read once, as the wild
// battles' hooks go in). Only outside our battles, and only specs still saying "roll" / "random size" (0x100): the
// spawns'. The battle's Pokémon is built through here too (its spec at cfg+0x58), and is left as config_hook made it -
// the battle and the caught Pokémon show the test's values only if they were carried over from the touched one.
static bool g_test_shiny;
static int g_test_size = -1;
static int build_hook(Cpu *c, uint64_t addr) {
    uint64_t spec = c->x[2];
    volatile uint16_t *size = (volatile uint16_t *)(uintptr_t)(spec + 0x4a);  // (+0x4a, +0x4c)
    if (g_active)
        LOG("[wild] test: the battle's Pokémon is built with shiny mode %u, size %u / %u\n", R32(spec, 8), size[0], size[1]);
    else {
        if (g_test_shiny && R32(spec, 8) == 0) R32(spec, 8) = 1;
        if (g_test_size >= 0 && size[0] == 0x100 && size[1] == 0x100) size[0] = size[1] = (uint16_t)g_test_size;
    }
    if (!g_usecfg) return 0;
    if (c->x[30] != rt_addr(WILD_BUILDER_RETURN)) return 0;  // (another builder: the game's own)
    uint64_t cfg = c->x[0], lr = c->x[30];
    rt_call_original(c, addr);
    c->x[30] = lr;
    memcpy(g_cfg, (const void *)(uintptr_t)cfg, CFG_SIZE);
    g_cfg_valid = true;
    LOG("[wild] f%llu wild Pokémon's configuration %llx kept: species word +0x58 = %u, +0x54 = %u\n",
        (unsigned long long)renderer_game_frame(), (unsigned long long)cfg, *(const uint32_t *)(g_cfg + 0x58), *(const uint32_t *)(g_cfg + 0x54));
    return 1;
}

static int config_hook(Cpu *c, uint64_t addr) {
    uint64_t cfg = c->x[0], rec = c->x[1];
    if (rec != (uint64_t)(uintptr_t)g_rec) return 0;  // (a real record: the game's own)
    uint64_t lr = c->x[30];
    rt_call_original(c, addr);  // the configuration from our synthetic record
    c->x[30] = lr;
    // The touched Pokémon's shininess and size, written where the game's own capture has them (f_70003058f0 fills the
    // same spec, here at cfg+0x58): the record can't carry them - Snorlax's says "roll anew" (0) for shiny, and its size
    // fields are taken only when 1 or more, while 0 is a valid scalar.
    if (g_wild_valid && !g_explicit) {
        uint64_t spec = cfg + 0x58;
        R32(spec, 8) = g_wild_shiny ? 1 : 2;
        *(volatile uint16_t *)(uintptr_t)(spec + 0x4a) = g_wild_size[0];
        *(volatile uint16_t *)(uintptr_t)(spec + 0x4c) = g_wild_size[1];
        LOG("[wild] the battle's Pokémon: %s, size %u / %u (the touched one's)\n", g_wild_shiny ? "shiny" : "not shiny",
            g_wild_size[0], g_wild_size[1]);
    }
    if (g_usecfg && g_cfg_valid) {
        uint8_t from_rec[CFG_SIZE];
        memcpy(from_rec, (const void *)(uintptr_t)cfg, CFG_SIZE);
        int n = 0;
        for (int o = 0; o < CFG_SIZE; o += 4) {
            if (memcmp(from_rec + o, g_cfg + o, 4) && n++ < 90)
                LOG("[wild]   cfg +%03x: record-built %08x, real %08x\n", o, *(const uint32_t *)(from_rec + o), *(const uint32_t *)(g_cfg + o));
        }
        LOG("[wild] real configuration laid over the record's (%d words differ)\n", n);
        uint32_t keep = *(const uint32_t *)(from_rec + 0x298);
        memcpy((void *)(uintptr_t)cfg, g_cfg, CFG_SIZE);
        *(uint32_t *)(uintptr_t)(cfg + 0x298) = keep;
    }
    return 1;
}

// Research: the game's own species / form accessors (f_70003058f0 reads them from [x22] to build the capture's
// configuration), tried on the objects the trigger gets, to find which one is the touched Pokémon's data.
static void probe_identity(Cpu *c) {
    uint64_t cand[3] = {c->x[0], c->x[0] - 0x48, R64(c->x[2], 0)};
    const char *name[3] = {"x0", "x0-0x48", "*x2"};
    uint64_t lr = c->x[30], sp = c->sp, save[32];
    memcpy(save, c->x, sizeof save);
    for (int i = 0; i < 3; i++) {
        c->x[0] = cand[i];
        rt_call_original(c, GUEST_ADDRESS(0x70002185d0ull));
        uint64_t species = c->x[0] & 0xffff;
        c->x[0] = cand[i];
        rt_call_original(c, GUEST_ADDRESS(0x70002186a0ull));
        uint64_t form = c->x[0] & 0xff;
        LOG("[wild]   probe %-8s %llx -> species %llu form %llu\n", name[i], (unsigned long long)cand[i], (unsigned long long)species,
            (unsigned long long)form);
    }
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr;
    c->sp = sp;
}

// The game's own answers about the party, from inside the trigger (its arguments are kept). In the game's own words the
// "partner" is the Pokémon walking with the player and the "buddy" is the starter (Pikachu form 8 / Eevee form 1):
// f_70002462e0(0, &slot) is how the script native GetPartnerIndex_ (f_700019a040) finds the walking one's party slot
// (-1: none); the script natives PokePartyGetCount (f_7000197e90) and PokePartyIsBuddy (f_7000198b20) are called with a
// parameter block of their own ({size, arg}, 64-bit cells).
#define WALKING_SLOT GUEST_ADDRESS(0x70002462e0ull)
#define NATIVE_PARTY_COUNT GUEST_ADDRESS(0x7000197e90ull)
#define NATIVE_IS_BUDDY GUEST_ADDRESS(0x7000198b20ull)
static uint64_t party_call(Cpu *c, uint64_t fn, uint32_t arg, bool native, int *slot) {
    uint64_t keep[19], lr = c->x[30], sp = c->sp;
    memcpy(keep, c->x, sizeof keep);
    c->sp -= 0x20;
    if (native) R64(c->sp, 0x10) = 8, R64(c->sp, 0x18) = arg, c->x[0] = 0, c->x[1] = c->sp + 0x10;
    else R32(c->sp, 0x10) = 6, c->x[0] = arg, c->x[1] = c->sp + 0x10;
    rt_call_original(c, fn);
    uint64_t r = c->x[0];
    if (slot) *slot = (r & 1) ? (int)R32(c->sp, 0x10) : -1;
    memcpy(c->x, keep, sizeof keep);
    c->x[30] = lr, c->sp = sp;
    return r;
}

// Whether the starter rides on the player's shoulder. Asked when no one walks with the player, as the party's answers
// don't say whether the shoulder is taken then. Asked of the field as the script native
// SetBuddyPokemonVisibility_ (Pikachu f_7000189d70) does: the field's objects ([field+0x90], list +0x130, count +0x138),
// the one that is the player (f_7000191700(obj+0x50), and [obj+0xb20] 0), its buddy [obj+0xb48].
// A battle empties that list, so the answer is the last one the map gave: field_hook looks while the player walks (the
// game's own battles ask only once they run).
#define IS_PLAYER_OBJ GUEST_ADDRESS(0x7000191700ull)
static bool g_rides;
static void ride_look(Cpu *c) {
    uint64_t field = R64(R64(R64(GUEST_ADDRESS(0x70015fad08ull), 0), 0), 0x98);
    uint64_t objs = field ? R64(field, 0x90) : 0;
    if (!objs) return;
    uint64_t list = R64(objs, 0x130), n = R64(objs, 0x138);
    uint64_t keep[32], sp = c->sp;
    memcpy(keep, c->x, sizeof keep);
    for (uint64_t i = 0; i < n; i++) {
        uint64_t obj = R64(list, 8 * i);
        c->sp = sp - 0x40;
        c->x[0] = obj + 0x50;
        rt_call_original(c, IS_PLAYER_OBJ);
        if ((c->x[0] & 1) && !R32(obj, 0xb20)) {
            g_rides = R64(obj, 0xb48) != 0;
            break;
        }
    }
    memcpy(c->x, keep, sizeof keep);
    c->sp = sp;
}
static bool starter_rides(Cpu *c) {
    ride_look(c);
    return g_rides;
}

// Whether the starter has no place on the shoulder: it walks with the player (the walking slot is its own), or no one
// walks and the player has no buddy (starter_rides). No one walking (slot -1) is the usual save with the starter riding.
// The battle sends the starter in with ee422.bseq (f_7000a88780 for the opening, f_7000a8ced0 for a switch), which moves
// the walking Pokémon's field model into the battle; with the starter walking alone, the static battle - the kind this
// mode starts - has none for it and the game stops (f_7000a9ddb0 reading a null pointer), whether the starter leads or
// is switched in. In ours it is then sent out from a Poké Ball, with its species' own model (the two hooks below).
static bool starter_walks_alone_q(Cpu *c, bool quiet) {
    int walking;
    party_call(c, WALKING_SLOT, 0, false, &walking);
    int n = (int)(uint32_t)party_call(c, NATIVE_PARTY_COUNT, 0, true, NULL), starter = -1;
    for (int i = 0; i < n && i < 6; i++)
        if (party_call(c, NATIVE_IS_BUDDY, (uint32_t)i, true, NULL) & 1) { starter = i; break; }
    bool rides = starter >= 0 && walking < 0 && starter_rides(c);
    if (!quiet)
        LOG("[wild] f%llu party: %d, walking with the player: slot %d, starter: slot %d%s\n", (unsigned long long)renderer_game_frame(),
            n, walking, starter, rides ? " (riding on the shoulder)" : "");
    return starter >= 0 && (walking == starter || (walking < 0 && !rides));
}
static bool starter_walks_alone(Cpu *c) { return starter_walks_alone_q(c, false); }
// The game's own battles (trainers, the static ones): the same guard. A starter that walks instead of riding on the
// shoulder (a save whose Oak's-lab cutscene never put it there) has no shoulder model for its send-out, and the trainer
// battle stopped there as ours did (f_7000a9ddc0 -> f_70000b78a0 reading [0 + 0x78]; Viridian Forest, Bug Catcher Rick,
// 2026-11-25: at 30 and 60 fps, with the wild battles off too). Asked of the party whenever the battle asks, so a save
// with the starter on the shoulder keeps the game's own send-out.
static bool game_starter_alone(Cpu *c) {
    static uint64_t logged_at = ~0ull;
    bool alone = starter_walks_alone_q(c, true);
    uint64_t f = renderer_game_frame();
    if (alone && (logged_at == ~0ull || f - logged_at > 600)) {
        logged_at = f;
        LOG("[wild] f%llu a battle of the game's own, the starter walks alone: sent out from a Poke Ball, with the species' model\n",
            (unsigned long long)f);
    }
    return alone;
}

// Is this battle Pokémon the starter (f_7000a7e090, the battle Pokémon's virtual: f_70001760d0, Pikachu form 8 / Eevee
// form 1)? The starter is sent out from the shoulder (ee422.bseq), which brings in the field model of the Pokémon walking
// with the player - the static battle has none when the starter walks alone, and f_7000a9ddb0 reads a null. In ours,
// while the starter walks alone: no, so it's sent out from a Poké Ball like the others.
#define BATTLE_IS_STARTER GUEST_ADDRESS(0x7000a7e090ull)
static bool g_starter_alone;  // this battle's player walks with the starter only
static int battle_starter_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_active ? !g_starter_alone : !game_starter_alone(c)) return 0;
    c->x[0] = 0;
    return 1;
}

// A battle model's joint (f_7000a9c700: x0 = the model, x1 = the joint's name; the joint, or null when the model has no
// such joint): it looks the model's resource up by its key ([+0x1e0], or [+0x1e8]) and reads the result even when there
// is none. The Pokémon's fainting in our battles (the trainer battles' sequence ee620: setup_limit_hook) asks it of a model
// that a wild battle doesn't have (its key is 0: an opponent trainer's, presumably); in ours that answers "no joint",
// the game's own answer for a missing joint.
#define MODEL_JOINT GUEST_ADDRESS(0x7000a9c700ull)
static int model_joint_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    uint64_t m = c->x[0];
    if (!g_active || !m || (R8(m, 0x192) && R64(m, 0x1e8)) || R64(m, 0x1e0)) return 0;
    c->x[0] = 0;
    return 1;
}

// A battle model's Pokémon (f_7000a99b40: x0 = the model, x2 -> {u32 species, u8 form, ...}, 0x14 bytes): for the starter
// (f_7000176140: Pikachu form 8, Eevee form 1) the model is the field one of the Pokémon on the player's shoulder or
// walking along, which the static battle doesn't load when the starter walks alone - its key stays 0 and the starter is
// never seen (and its moves crash: f_7000a9bf20 looks the model's resource up by that key). In ours, then, the starter's
// model is loaded as the species' own (form 0: there is no pm0133_01, the starter forms are field models), in a static
// copy that outlives the call.
#define BATTLE_MODEL_POKE GUEST_ADDRESS(0x7000a99b40ull)
static int battle_model_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if ((g_active && !g_starter_alone) || !c->x[2]) return 0;
    uint32_t sp = R32(c->x[2], 0);
    uint8_t form = R8(c->x[2], 4);
    if (!((sp == 25 && form == 8) || (sp == 133 && form == 1))) return 0;
    if (!g_active && !game_starter_alone(c)) return 0;  // (the game's own battles: the same guard)
    static uint8_t desc[0x20] __attribute__((aligned(16)));
    memcpy(desc, (const void *)(uintptr_t)c->x[2], 0x14);
    desc[4] = 0;
    c->x[2] = (uint64_t)(uintptr_t)desc;
    LOG("[wild] f%llu the starter (species %u) walks alone: its battle model is the species' own\n", (unsigned long long)renderer_game_frame(), sp);
    return 0;  // (the game's function runs, with the copy)
}

// The static battle's process, built through its factory with the touch's manager and allocator (the constructor's hook
// then writes our hash in it). The registers are the caller's to restore.
static bool g_menu_seen;  // this battle's command menu has been shown (battle_event_hook)
static void start_battle(Cpu *c) {
    uint64_t out[2] = {0, 0}, sp = c->sp;
    g_pending = true;
    g_menu_seen = false;
    g_active = true;
    c->x[0] = g_mgr;
    c->x[1] = g_alloc;
    c->x[8] = (uint64_t)(uintptr_t)out;
    extern void fps60_scene_begin(void);  // (runtime/hle/fps60.c: a battle, 30 fps without in-between images)
    fps60_scene_begin();
    extern void input_mark(void);  // (runtime/hle/input.c: test scripts time the battle from here)
    input_mark();
    rt_call_original(c, STATIC_FACTORY);
    c->sp = sp;
    g_pending = false;
    LOG("[wild] factory returned, handle %llx\n", (unsigned long long)out[0]);
}

static volatile bool g_enabled;  // the mode is on now (Cerulean's sidebar switches it live: wildbattle_set_enabled)
// After a battle of ours the world is made again and its wild Pokémon with it: a new set, spawned afresh. The touched
// one is not among them - looked for on the RP6, 2026-11-17, in the field's objects (the list [+0x130], its length
// [+0x138], of the object manager [field+0x90], the field [[[GOT 0x70015fad08]]+0x98]) after knock outs and catches:
// no object with its species, level and place, and the recording shows the place empty and new Pokémon coming in. So
// nothing has to be taken off the map. (What makes one go, should it be needed: f_70002388e0(the Pokémon's object),
// which its own update calls when its time is up and the script native DisappearEncountSymbols, f_7000185c90, calls
// for all of them.) A new one can touch the standing player at once, though, and that started the next battle right
// away (RP6, 2026-11-16): touches are swallowed for 1.5 seconds after a battle (g_grace_until).
// g_last_obj / g_gone: the touched Pokémon known by its object and by what the builder read from it - from before
// the above was known; they never match a new object and are harmless.
static uint64_t g_last_obj, g_last_until, g_grace_until;
typedef struct { uint32_t species, form, level, gender; int8_t iv[8]; } WildPrint;  // (iv[8]: no padding, compared with memcmp)
static WildPrint g_print, g_gone[16];
static unsigned g_ngone;
static WildPrint wild_print(void) {
    WildPrint w = {g_wild_species, g_wild_form, g_wild_level, g_wild_gender, {0}};
    memcpy(w.iv, g_wild_iv, 6);
    return w;
}
static bool test_switch(const char *env, const char *prop);
static int trigger_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_active) return 1;  // (swallowed: our battle is running)
    // (test runs: debug.lgpe.notouch 1 swallows every touch - a walk on the map that no wild Pokemon can interrupt)
    if (test_switch("LARECOMP_WILDBATTLE_NOTOUCH", "notouch")) return 1;
    if (!g_enabled) return 0;  // (switched off: the game's capture runs)
    if (c->x[0] == g_last_obj && renderer_game_frame() < g_last_until) return 1;
    // (and any touch in the 1.5 seconds after a battle or a capture of ours: the map is made again after a capture, its
    // Pokémon are new objects, and one of them touched the player 8 seconds after a catch - RP6, 2026-11-16)
    if (renderer_game_frame() < g_grace_until) return 1;
    if (g_wild_valid) {
        WildPrint w = wild_print();
        for (unsigned i = 0; i < g_ngone && i < 16; i++)
            if (!memcmp(&w, &g_gone[i], sizeof w)) return 1;
        g_print = w;
    }
    g_last_obj = c->x[0], g_last_until = 0;
    if (g_count >= g_max) return 0;  // (the game's capture runs)
    g_starter_alone = starter_walks_alone(c);  // (issue #6: the starter's battle model, above)
    g_count++;
    memset(&g_catch, 0, sizeof g_catch);
    g_catch_bag = false, g_bag_ui = g_bag_out = 0, g_berry = 0;
    g_nick_line = false;
    g_broke = -1;
    g_throw.state = THROW_NONE;
    g_client = 0;
    if (getenv("LARECOMP_WILDBATTLE_PROBE")) probe_identity(c);
    uint64_t lr = c->x[30];
    g_mgr = R64(R64(c->x[1], 0), 0x68);
    g_alloc = R64(R64(R64(GOT_ALLOCATOR, 0), 0), 0x68);
    LOG("[wild] f%llu encounter intercepted (pokemon obj %llx, manager %llx, allocator %llx): building the static battle process\n",
        (unsigned long long)renderer_game_frame(), (unsigned long long)c->x[0], (unsigned long long)g_mgr, (unsigned long long)g_alloc);
    start_battle(c);
    c->x[30] = lr;
    c->x[0] = 0;
    return 1;
}

// Research (LARECOMP_WILDBATTLE_DEBUG=1): 240 presents after the battle's process is gone, dump the frame's render passes
// (build/pass_NNN.png) and every draw (the F9 request of the renderer): what a black screen after the battle is made of.
extern volatile int g_debug_frame_request;
static volatile long g_end_frame;  // the present the battle's process was destroyed in (fade-in timing)
static volatile long g_dbg_frame;  // the same, for the debug dump (which clears it)

#ifdef _WIN32
#include <windows.h>
static DWORD WINAPI debug_thread(LPVOID unused) {
    (void)unused;
    for (;;) {
        Sleep(50);
        if (g_dbg_frame && (long)renderer_game_frame() >= g_dbg_frame + 240) {
            LOG("[wild] f%llu debug dump requested\n", (unsigned long long)renderer_game_frame());
            g_debug_frame_request = 1;
            g_dbg_frame = 0;
        }
    }
    return 0;
}
#endif

// The game's screen fade (the script natives FadeIn_/FadeOut_, f_70001a7680 / f_70001a7860, end in these): the manager is
// [[*GOT 0x70015facf8]]. f_700011ece0(manager, 0, type, frames) fades in; f_700011ee50(manager, 0, type, ...) is the
// fade-out the object factories and FadeOut_ use. A script fades out before the battle and in after it; ours has no script,
// so (LARECOMP_WILDBATTLE_FADEIN=1) the last fade-out's type is repeated as a fade-in some presents after the battle.
#define FADE_IN_FN GUEST_ADDRESS(0x700011ece0ull)
#define FADE_OUT_FN GUEST_ADDRESS(0x700011ee50ull)
#define GOT_FADE GUEST_ADDRESS(0x70015facf8ull)
#define WORLD_TICK GUEST_ADDRESS(0x70002f78d0ull)  // the world's update, every frame (the parent of f_70002f8bb0, which fps60.c hooks: one hook per address)
static int g_fade_type = 1, g_fade_seen;
static bool g_fadein_on = true;
// (the delay: the world's updates between the battle's process going and the fade-in. It was 30, a guess of the first
// fix; the game's own capture that ends with the Pokémon gone is dark for 1.2 s, ours were for 1.9-2.1 s)
static int g_fadein_delay = 4, g_fadein_frames = 10;
static int g_capfade_type = 1, g_capfade_frames = 10;  // the result's fade-in after our battle (fade_log_hook)
static int g_wild_fade = 6, g_wild_fade_green;  // our battle's opening fade (fade_log_hook)
static bool g_catch_dark;  // the screen was faded out under the caught ball's sequence (catch_fade_out), no fade-in since
bool fadefx_available(void);  // runtime/hle/fadefx.c
void fadefx_set_red(bool on);
static bool g_fadein_done = true;

// The battle again after a capture, straight to its menu: its opening (the player's Pokémon sent out - a ball, or the
// partner off the shoulder - and "Go on, X!") runs through behind the dark screen the capture left, at full speed and
// silent; the battle's fade-in waits until its menu is made (views_hook), or 30 s of frames at most.
extern volatile int g_present_fast, g_audio_muted;  // runtime/nvn/objects.c, runtime/services/audio.c
static bool g_hidden;          // the opening is running hidden
static bool g_menu_up;         // ... and its menu is up, waiting for the answer the player doesn't see
static uint64_t g_hidden_since;
// (a safety: shown anyway after this many frames. ~540-770 measured, up to 860 with the turn answered at 60 fps)
#define HIDDEN_MAX 1500
static int g_hidden_fade = 0xa, g_hidden_fade_frames = 2;  // the battle's own fade-in (its type and length), held back
static void hidden_begin(void) {
    g_hidden = true, g_hidden_since = renderer_game_frame();
    g_present_fast = 1, g_audio_muted = 1;
    LOG("[wild] f%llu the battle again: its opening runs hidden\n", (unsigned long long)g_hidden_since);
}
static void hidden_end(Cpu *c, const char *why) {
    if (!g_hidden) return;
    g_hidden = false, g_menu_up = false;
    g_present_fast = 0, g_audio_muted = 0;
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->x[0] = R64(R64(GOT_FADE, 0), 0);
    c->x[1] = 0;
    c->x[2] = (uint64_t)g_hidden_fade;
    c->x[3] = (uint64_t)g_hidden_fade_frames;
    rt_call_original(c, FADE_IN_FN);
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
    LOG("[wild] f%llu the battle again: shown (%s, %llu frames hidden)\n", (unsigned long long)renderer_game_frame(), why,
        (unsigned long long)(renderer_game_frame() - g_hidden_since));
}

static int fade_log_hook(Cpu *c, uint64_t addr) {
    if (addr == rt_addr(FADE_OUT_FN)) fadefx_set_red(false);  // (said again below when it is our battle's)
    if (!g_enabled && !g_active && !g_hidden) return 0;  // (switched off: no log line for every fade of the game's)
    if (g_hidden && addr == rt_addr(FADE_IN_FN)) {  // (the battle's fade-in: held back, shown with its menu)
        g_hidden_fade = (int)c->x[2], g_hidden_fade_frames = (int)c->x[3];
        return 1;
    }
    if (g_hidden && renderer_game_frame() > g_hidden_since + HIDDEN_MAX) hidden_end(c, "too long");
    // The battle's own fade-out after a catch whose screen we already faded out (the nickname's question skipped or
    // answered while the caught ball's sequence still played): it goes from clear to black in 2 frames, so the battle
    // showed again for 3 presents between two blacks (RP6, 2026-11-20). It starts from the black the screen has.
    if (addr == rt_addr(FADE_IN_FN)) g_catch_dark = false;
    else if (g_catch_dark && c->x[2] == 1 && c->x[3] && c->x[4] && !getenv("LARECOMP_WILDBATTLE_CATCHDARK_OFF"))
        memcpy((void *)(uintptr_t)c->x[3], (void *)(uintptr_t)c->x[4], 16);
    // The capture's opening fades in from white (type 9, 5 frames), as it follows the encounter's white screen. After our
    // battle the screen is black (the battle's fade-out), so the result came up as black, a white flash, then the panel
    // (RP6, 2026-11-20). Ours fades in from the black it has (LARECOMP_WILDBATTLE_CAPFADE: the type, 0 = the game's own).
    // (also with Traditional Catching off, where the capture plays in full: 1.4 s black, 0.15 s white - RP6, 2026-11-20)
    if (addr == rt_addr(FADE_IN_FN) && g_catch.catching && c->x[2] == 9 && g_capfade_type) {
        c->x[2] = (uint64_t)g_capfade_type;
        c->x[3] = (uint64_t)g_capfade_frames;
    }
    // Our battle's opening: the game's static battles (Snorlax, the birds) fade to white and back (type 10). Ours take
    // the trainer battle's transition (type 6), in red (runtime/fadefx.h: the fade-out says whose it is, each time).
    // LARECOMP_WILDBATTLE_FADE / setprop debug.lgpe.wildfade: another type (10 = the game's), _FADE_GREEN=1 / wildgreen 1: not red.
    if (c->x[2] == 0xa && g_active && !g_hidden && !g_catch.rebattle) {
        int type = g_wild_fade && fadefx_available() ? g_wild_fade : 0;
#ifdef __ANDROID__
        char v[92] = "";
        __system_property_get("debug.lgpe.wildfade", v);
        if (atoi(v) > 0) type = atoi(v);
#endif
        if (type) c->x[2] = (uint64_t)type;
        if (addr == rt_addr(FADE_OUT_FN) && type == 6 && !g_wild_fade_green && !test_switch("LARECOMP_WILDBATTLE_FADE_GREEN", "wildgreen")) fadefx_set_red(true);
    }
    LOG("[wild] f%llu fade %s: x1 %llx x2(type) %llx x3 %llx x4 %llx x5 %llx\n", (unsigned long long)renderer_game_frame(),
        addr == rt_addr(FADE_IN_FN) ? "in " : "out", (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3],
        (unsigned long long)c->x[4], (unsigned long long)c->x[5]);
    if (addr == rt_addr(FADE_OUT_FN)) { g_fade_type = (int)c->x[2]; g_fade_seen = 1; }
    return 0;
}

// A battle of ours lost (the party fainted): the game's own static battles leave that to their script, which calls the
// native CallBattleLose_ (f_700017e880: the process manager and allocator from the globals at 0x70015fad08 / ab8, then
// f_700017f280 makes the "out of usable Pokémon" process - the black-out screen, then the last Pokémon Center or
// home, the party healed). Ours start from a touch in the world, with no script: the player came back where they were
// with the party fainted, and the next battle ended at once. On the world's next update it is called here.
#define BATTLE_LOSE_FN GUEST_ADDRESS(0x700017f280ull)
#define G_PROC_MANAGER GUEST_ADDRESS(0x70015fad08ull)
#define G_PROC_ALLOC GUEST_ADDRESS(0x70015faab8ull)
static bool g_lost;
static void battle_lost(Cpu *c) {
    uint64_t save[32], lr = c->x[30], sp = c->sp, out[2] = {0, 0};
    memcpy(save, c->x, sizeof save);
    c->x[0] = R64(R64(R64(G_PROC_MANAGER, 0), 0), 0x68);  // (pointers to the globals: [[[G]] + 0x68])
    c->x[1] = R64(R64(R64(G_PROC_ALLOC, 0), 0), 0x68);
    c->x[8] = (uint64_t)(uintptr_t)out;
    if (!c->x[0] || !c->x[1]) {
        LOG("[wild] f%llu the battle was lost, but no process manager: the black-out not shown\n", (unsigned long long)renderer_game_frame());
        memcpy(c->x, save, sizeof save);
        c->x[30] = lr, c->sp = sp;
        return;
    }
    LOG("[wild] f%llu the battle was lost: the black-out (manager %llx)\n", (unsigned long long)renderer_game_frame(), (unsigned long long)c->x[0]);
    rt_call_original(c, BATTLE_LOSE_FN);
    if (out[0]) {  // (its handle let go, as the native does)
        uint64_t o = out[0] + 0x48;
        c->x[0] = o;
        rt_call_running(c, R64(R64(o, 0), 0x18));
    }
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
}

// A guest function called from a hook: three arguments, x0 back.
// (fn: the running build's address - rt_addr(X) for the runtime's own, a vtable entry as read: runtime/fnhook.c
// rt_call_running)
static uint64_t call3(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2) {
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->sp = (sp - 0x100) & ~0xfull;
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2;
    rt_call_running(c, fn);
    uint64_t r = c->x[0];
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
    return r;
}
// A test's warp to a large town, for measurements there (never in the launcher; nothing is saved by it):
// setprop debug.lgpe.warp saffron | fuchsia | pallet | forest | fgate, taken once each time the value changes, on the world's update.
// The game's own map change (MAP_CHANGE, Pikachu 1.0.0 f_700028fb40, behind the script command MapChangeCore_): x0 = the allocator
// [[[GOT 0x70015faab8]]+0x68], w1 = 0, x2 -> the area {hash, -> name, length, 0}, x3 = the zone's hash, x4 -> x y z 0,
// w5 = 1 (black fade), w6 = 1, w7 = 0, x8 -> the process's handle, given back through [[h+0x48]+0x18](h+0x48).
// Hashes and arrival points: placement's ZoneNameHashTable / AreaNameHashTable and the Sky Dash arrival records.
#define MAP_CHANGE GUEST_ADDRESS(0x700028fb70ull)
static void debug_warp(Cpu *c) {
#ifdef __ANDROID__
    extern bool rt_game_build_full(void);
    static char last[92];
    static uint64_t at;
    if (at++ % 30) return;
    char v[92] = "";
    __system_property_get("debug.lgpe.warp", v);
    if (!strcmp(v, last)) return;
    snprintf(last, sizeof last, "%s", v);
    static const struct { const char *name, *area; uint64_t area_hash, zone; float x, y, z; } to[] = {
        { "saffron", "area07", 0x0f704110242f59b1ull, 0x3a49f11a2089c6f1ull, 2450, 0, 6300 },
        { "fuchsia", "area02", 0x0f704410242f5ecaull, 0x3a4d6e1a208cd12full, 16450, 150, 7500 },
        // Pallet Town (town001, in area02 with Fuchsia): its Sky Dash arrival point
        { "pallet", "area02", 0x0f704410242f5ecaull, 0x3a4d751a208cdd14ull, 1530, 0, 771 },
        // Viridian Forest (forest001, no Sky Dash point): just inside the south gate, from the zone's entrance records.
        { "forest", "forest", 0xfb5cda44c4b8aea0ull, 0x8702ad7e67f535c3ull, 2950, 0, 6310 },
        // Route 2's gate south of the forest (r002g0101): its middle - walk north into the forest by the game's own door
        { "fgate", "r002g01", 0xcdbe7dc0e71d26b1ull, 0xe960340e29d13a66ull, 600, 0, 600 },
    };
    int k = -1;
    for (int i = 0; i < (int)(sizeof to / sizeof to[0]); i++) if (!strcmp(v, to[i].name)) k = i;
    if (k < 0 || !rt_game_build_full() || g_active || g_hidden || g_catch.catching) return;
    uint64_t g = R64(GUEST_ADDRESS(0x70015faab8ull), 0), o = g ? R64(g, 0) : 0, alloc = o ? R64(o, 0x68) : 0;
    if (!alloc) return;
    Cpu save = *c;
    c->sp = (c->sp - 0x200) & ~0xfull;
    uint64_t *area = (uint64_t *)(uintptr_t)(c->sp + 0x40), *out = (uint64_t *)(uintptr_t)(c->sp + 0x80);
    float *pos = (float *)(uintptr_t)(c->sp + 0x60);
    char *name = (char *)(uintptr_t)(c->sp + 0xa0);
    memset(name, 0, 0x40);
    strcpy(name, to[k].area);
    area[0] = to[k].area_hash, area[1] = c->sp + 0xa0, area[2] = strlen(to[k].area), area[3] = 0;
    pos[0] = to[k].x, pos[1] = to[k].y, pos[2] = to[k].z, pos[3] = 0;
    *out = 0;
    c->x[0] = alloc, c->x[1] = 0, c->x[2] = c->sp + 0x40, c->x[3] = to[k].zone, c->x[4] = c->sp + 0x60;
    c->x[5] = 1, c->x[6] = 1, c->x[7] = 0, c->x[8] = c->sp + 0x80;
    LOG("[wild] f%llu test warp to %s (%s)\n", (unsigned long long)renderer_game_frame(), to[k].name, to[k].area);
    rt_call_original(c, MAP_CHANGE);
    uint64_t h = *out;
    if (h) {
        c->x[0] = h + 0x48;
        rt_call_running(c, R64(R64(h + 0x48, 0), 0x18));
    }
    *c = save;
#else
    (void)c;
#endif
}
static int field_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    static unsigned ticks;
    if (!(ticks++ % 30)) ride_look(c);  // (starter_rides: what the map says, for the battles that can't ask it)
    debug_warp(c);
    if (g_lost && !g_active) {
        g_lost = false;
        g_fadein_done = true;  // (the black-out screen does its own)
        battle_lost(c);
    }
    if (g_catch.rebattle && !g_active && g_end_frame && (long)renderer_game_frame() >= g_end_frame + 2) {
        uint64_t save[32], lr = c->x[30], sp = c->sp;
        memcpy(save, c->x, sizeof save);
        LOG("[wild] f%llu catch: the battle again (HP %u/%u, status %u)\n", (unsigned long long)renderer_game_frame(), g_catch.hp,
            g_catch.max_hp, g_catch.status);
        g_catch.requested = g_catch.ended = g_catch.caught = g_catch.sure = g_catch.skipped = false;
        g_catch.choices = g_catch.throws = 0;
        g_catch.chose = false;
        hidden_begin();
        start_battle(c);
        memcpy(c->x, save, sizeof save);
        c->x[30] = lr, c->sp = sp;
    }
    if (!g_fadein_done && g_end_frame && (long)renderer_game_frame() >= g_end_frame + g_fadein_delay) {
        g_fadein_done = true;
        uint64_t save[32], lr = c->x[30], sp = c->sp;
        memcpy(save, c->x, sizeof save);
        c->x[0] = R64(R64(GOT_FADE, 0), 0);
        c->x[1] = 0;
        c->x[2] = (uint64_t)g_fade_type;
        c->x[3] = (uint64_t)g_fadein_frames;
        LOG("[wild] f%llu fading in by hand: manager %llx type %d frames %d (last fade-out %s)\n",
            (unsigned long long)renderer_game_frame(), (unsigned long long)c->x[0], g_fade_type, g_fadein_frames, g_fade_seen ? "seen" : "NOT seen");
        rt_call_original(c, FADE_IN_FN);
        memcpy(c->x, save, sizeof save);
        c->x[30] = lr;
        c->sp = sp;
    }
    return 0;  // (the world's update runs)
}

// The background music's events (f_700016d060: x0 = the sound player, x2 -> {u64 hash, const char *name, u64 length}):
// a static battle pushes the field's music to the battle's when it starts (f_700028c770's process, after asking
// f_700016cee0 whether that is already done) and pops it back when its process ends - for us, when the capture after
// it ends. A capture that goes back to the battle popped it too, and the next battle pushed it only every other time
// (f_700016cee0 still saw the last push), so the field's music played over the battle's. In ours the battle's music
// goes on through the capture and the battle again: that pop and the next push are skipped.
#define BGM_EVENT GUEST_ADDRESS(0x700016d060ull)
static bool g_bgm_kept;  // the battle's music kept for the battle again
static bool bgm_is(Cpu *c, const char *name) {
    uint64_t e = c->x[2], s = e ? R64(e, 8) : 0;
    size_t n = strlen(name);
    return s && R64(e, 0x10) == n && !memcmp((const void *)(uintptr_t)s, name, n);
}
static int bgm_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    bool pop = bgm_is(c, "Pop_BGM_battle_to_field");
    if (pop && g_catch.catching && !g_catch.caught && g_catch.have)
        g_bgm_kept = true;
    else if (g_bgm_kept && g_active && bgm_is(c, "Push_BGM_field_to_battle"))
        g_bgm_kept = false;
    else {
        if (pop) g_bgm_kept = false;
        return 0;
    }
    LOG("[wild] f%llu the battle's music goes on: %s skipped\n", (unsigned long long)renderer_game_frame(), pop ? "its pop" : "the push");
    return 1;
}

static int dtor_hook(Cpu *c, uint64_t addr) {
    LOG("[wild] f%llu class A object %llx destroyed\n", (unsigned long long)renderer_game_frame(), (unsigned long long)c->x[0]);
    g_active = false;
    // a capture after our battle that ended without the Pokémon (run away from, or it fled): the battle again, from the
    // world's next update (still faded out: the battle's own fade-out follows)
    bool again = g_catch.catching && !g_catch.caught && g_catch.have;
    if (g_catch.catching)
        LOG("[wild] f%llu catch: the capture ended after %d throw(s), %s\n", (unsigned long long)renderer_game_frame(), g_catch.throws,
            g_catch.caught ? "caught" : again ? "not caught: the battle again" : "not caught");
    g_catch.requested = g_catch.catching = false;
    g_catch.rebattle = again;
    g_catch.their_turn = again && (g_catch.throws > 0 || getenv("LARECOMP_WILDBATTLE_THEIRTURN"));  // (test runs: any)
    g_end_frame = g_dbg_frame = (long)renderer_game_frame();
    if (g_fadein_on && !again) g_fadein_done = false;
    if (!again) {
        bool gone = g_catch.caught || (g_catch.have && g_catch.hp == 0);
        g_last_until = renderer_game_frame() + (gone ? 216000 : 90);
        g_grace_until = renderer_game_frame() + 90;  // (1.5 seconds, the user's choice, 2026-11-17; it was 5)
        if (gone && g_wild_valid) g_gone[g_ngone++ % 16] = g_print;
        LOG("[wild] f%llu the battle's Pokémon (%llx) %s: its touch is swallowed %s\n", (unsigned long long)renderer_game_frame(),
            (unsigned long long)g_last_obj, g_catch.caught ? "was caught" : gone ? "fainted" : "is still there", gone ? "from now on" : "for 1.5 seconds");
    }
    (void)addr;
    return 0;
}

static int ctor_hook(Cpu *c, uint64_t addr) {
    uint64_t lr = c->x[30], self = c->x[0];
    rt_call_original(c, addr);
    if (g_pending) {
        g_pending = false;
        R64(self, 0x98) = WILD_HASH;
        // as the script native CallWildBattle (f_700017e440) sets them after the factory: hash, a0 = a1 = 0, a2 = 1,
        // a3..a5 = !(flag bits 3, 1, 2) of the script's flags argument (0 here: all 1), a6 = 0 unless a special case
        // (the constructor's defaults are a0 = a1 = 1, a2 = 0 and would be wrong). LARECOMP_WILDBATTLE_RAWCTOR=1 keeps them.
        if (!getenv("LARECOMP_WILDBATTLE_RAWCTOR")) {
            R8(self, 0xa0) = 0;
            R8(self, 0xa1) = 0;
            R8(self, 0xa2) = 1;
            R8(self, 0xa3) = 1;
            R8(self, 0xa4) = 1;
            R8(self, 0xa5) = 1;
            R8(self, 0xa6) = 0;
        }
        if (g_a6) R8(self, 0xa6) = 1;
        LOG("[wild] class A object %llx: hash %llx, flags a0..a5 %02x%02x%02x%02x%02x%02x a6 %02x, state %u\n", (unsigned long long)self,
            (unsigned long long)R64(self, 0x98), R8(self, 0xa0), R8(self, 0xa1), R8(self, 0xa2), R8(self, 0xa3), R8(self, 0xa4),
            R8(self, 0xa5), R8(self, 0xa6), R32(self, 0x68));
    }
    c->x[30] = lr;
    return 1;
}

// the parsed record (f_70002bab70): +0 hash, +8 species, +0xc form, +0xd level, +0x10 shiny, +0x14 gender, +0x18 nature,
// +0x20/+0x28 text references, +0x30 ability, +0x34..+0x40 moves (u32), +0x44/+0x46 V1/V2, +0x48 IVs, +0x4e EVs,
// +0x54..+0x58 stat boosts
static void log_record(const char *what, const uint8_t *r) {
    uint32_t sp = *(const uint32_t *)(r + 8);
    LOG("[wild] %s: hash %llx species %u form %u level %u shiny %u gender %u nature %u ability %u moves %u,%u,%u,%u\n", what,
        (unsigned long long)*(const uint64_t *)r, sp, r[0xc], r[0xd], *(const uint32_t *)(r + 0x10), *(const uint32_t *)(r + 0x14),
        *(const uint32_t *)(r + 0x18), *(const uint32_t *)(r + 0x30), *(const uint32_t *)(r + 0x34), *(const uint32_t *)(r + 0x38),
        *(const uint32_t *)(r + 0x3c), *(const uint32_t *)(r + 0x40));
}

// Level-up moves from the game's own table: bin/archive/waza_oboe.gfpak (a GFLXPACK, docs/MODO-BATALHA.md) holds one file per
// species (the file's index is the species number): (move u16, level u16) pairs in level order, ended by 0xFFFFFFFF. A wild
// Pokémon knows the last four it learns up to its level. Read from the romfs image, the pack parsed once (header: u32 files at
// +0x10, i64 file-table offset at +0x18; 0x18-byte entries: type u8 at +2 (2 = LZ4 block), u32 sizes at +4 / +8, u32 offset at +0x10).
bool romfs_image_file(const char *path, int *fd, uint64_t *off, uint64_t *size);  // runtime/services/fs.c

static bool lz4_block(const uint8_t *in, size_t n, uint8_t *out, size_t outsz) {
    size_t i = 0, o = 0;
    while (i < n) {
        uint8_t t = in[i++];
        size_t lit = t >> 4;
        if (lit == 15) { uint8_t b; do { if (i >= n) return false; b = in[i++]; lit += b; } while (b == 255); }
        if (i + lit > n || o + lit > outsz) return false;
        memcpy(out + o, in + i, lit);
        i += lit, o += lit;
        if (i >= n) break;
        if (i + 2 > n) return false;
        size_t off = in[i] | ((size_t)in[i + 1] << 8), ml = t & 15;
        i += 2;
        if (ml == 15) { uint8_t b; do { if (i >= n) return false; b = in[i++]; ml += b; } while (b == 255); }
        ml += 4;
        if (!off || off > o || o + ml > outsz) return false;
        for (size_t k = 0; k < ml; k++, o++) out[o] = out[o - off];
    }
    return o == outsz;
}

static uint8_t *g_pack;
static size_t g_pack_size;
static bool g_pack_tried;

static bool learnset_pack(void) {
    if (g_pack_tried) return g_pack != NULL;
    g_pack_tried = true;
    int fd;
    uint64_t off, size;
    if (!romfs_image_file("bin/archive/waza_oboe.gfpak", &fd, &off, &size) || size < 0x40 || size > (64u << 20)) return false;
    uint8_t *b = malloc((size_t)size);
    if (!b || pread(fd, b, (size_t)size, (off_t)off) != (ssize_t)size) { free(b); return false; }
    g_pack = b, g_pack_size = (size_t)size;
    return true;
}

// The moves a Pokémon of this species and level knows (moves[4], 0 = empty). False: the table wasn't readable.
static bool learnset_moves(uint32_t species, uint32_t level, int moves[4]) {
    if (!learnset_pack()) return false;
    uint32_t nfiles = *(const uint32_t *)(g_pack + 0x10);
    uint64_t tab = *(const uint64_t *)(g_pack + 0x18);
    if (species >= nfiles || tab + (uint64_t)0x18 * nfiles > g_pack_size) return false;
    const uint8_t *e = g_pack + tab + (uint64_t)0x18 * species;
    uint32_t szd = *(const uint32_t *)(e + 4), szc = *(const uint32_t *)(e + 8), poff = *(const uint32_t *)(e + 0x10);
    if (e[2] != 2 || szd > 4096 || (uint64_t)poff + szc > g_pack_size) return false;
    uint8_t buf[4096];
    if (!lz4_block(g_pack + poff, szc, buf, szd)) return false;
    int n = 0, learned[64];
    for (uint32_t i = 0; i + 4 <= szd && n < 64; i += 4) {
        uint16_t mv = *(const uint16_t *)(buf + i), lv = *(const uint16_t *)(buf + i + 2);
        if (mv == 0xffff && lv == 0xffff) break;
        if (lv > level) continue;
        for (int k = 0; k < n; k++) if (learned[k] == mv) goto have;  // (already known: it keeps its place)
        learned[n++] = mv;
    have:;
    }
    int first = n > 4 ? n - 4 : 0;
    for (int k = 0; k < 4; k++) moves[k] = first + k < n ? learned[first + k] : 0;
    return n > 0;
}

static int lookup_hook(Cpu *c, uint64_t addr) {
    uint64_t key = R64(c->x[1], 0);
    if (key != WILD_HASH) return 0;  // (a real lookup)
    uint64_t lr = c->x[30], sk = SNORLAX_HASH;
    c->x[1] = (uint64_t)(uintptr_t)&sk;
    rt_call_original(c, addr);  // the real Snorlax record: the mould
    uint64_t rec = c->x[0];
    c->x[30] = lr;
    memcpy(g_rec, (const void *)(uintptr_t)rec, sizeof g_rec);
    log_record("mould (Snorlax)", g_rec);
    *(uint64_t *)g_rec = WILD_HASH;
    if (g_wild_valid && !g_explicit) {  // the touched Pokémon's own data
        *(uint32_t *)(g_rec + 8) = g_wild_species;
        g_rec[0xc] = (uint8_t)g_wild_form;
        g_rec[0xd] = (uint8_t)g_wild_level;
        *(uint32_t *)(g_rec + 0x14) = g_wild_gender;
        for (int i = 0; i < 6; i++) g_rec[0x48 + i] = (uint8_t)g_wild_iv[i];
        int mv[4];
        if (!g_moves_given && learnset_moves(g_wild_species, g_wild_level, mv)) memcpy(g_moves, mv, sizeof mv);
    } else {
        *(uint32_t *)(g_rec + 8) = (uint32_t)g_species;
        g_rec[0xc] = 0;
        g_rec[0xd] = (uint8_t)g_level;
    }
    for (int i = 0; i < 4; i++) *(uint32_t *)(g_rec + 0x34 + 4 * i) = (uint32_t)g_moves[i];
    memset(g_rec + 0x54, 0, 5);  // no stat boosts
    log_record("answering with", g_rec);
    c->x[0] = (uint64_t)(uintptr_t)g_rec;
    return 1;
}

// ---- Catching during the battle (docs/MODO-BATALHA.md, stage 6) ----
// The player asks to catch; the battle ends as a run away (result 3), which the battle event turns into a win (1) when it
// gets to its state 5: the after-battle process then starts the game's own capture (f_7000319bc0, state 0: a win of a
// battle of kind 2 goes to f_700031a0e0). The wild Pokémon's HP and status come from the battle's last write-back of its
// Pokémon (f_70009e4280, below), and the capture's catch value (f_70007de080, below) is raised by them:
// x (3 max HP - 2 HP) / max HP (full HP 1, nearly fainted 3), x2.5 asleep or frozen, x1.5 paralysed, burnt or poisoned.
// A wild Pokémon that fainted is lost: its win is turned into a run away (no capture).

static double catch_factor(void) {
    double f = 1;
    if (g_catch.have && g_catch.max_hp) f = (3.0 * g_catch.max_hp - 2.0 * g_catch.hp) / g_catch.max_hp;
    if (g_catch.status == 2 || g_catch.status == 3) f *= 2.5;
    else if (g_catch.status) f *= 1.5;
    return f;
}

// The capture's catch value (f_70007de080, x0 = its inputs, a float 0..255 back in s0; the ring's colour and the shake
// checks of f_70007dcb00 come from it): the species' rate enters it as rate^0.54 (x the level, the ball, the throw...),
// so the HP / status factor goes on the result, as the classic formula's (a rate raised before that power gave +17% at
// most for a Pikachu: 190 -> 255).
#define CATCH_VALUE GUEST_ADDRESS(0x70007de080ull)
static int catch_value_hook(Cpu *c, uint64_t addr) {
    if (!g_catch.catching) return 0;
    uint64_t lr = c->x[30], sp = c->sp;
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    float v;
    uint32_t bits = (uint32_t)c->v[0];
    memcpy(&v, &bits, 4);
    double f = catch_factor(), r = v * f;
    if (r > 255 || g_catch.sure) r = 255;  // (Traditional Catching Mode: decided in the battle - 255 passes every shake check)
    float out = (float)r;
    memcpy(&bits, &out, 4);
    c->v[0] = bits;
    static int last = -1;
    if ((int)r != last) {
        last = (int)r;
        LOG("[wild] f%llu catch value %.1f x %.2f -> %.1f\n", (unsigned long long)renderer_game_frame(), v, f, r);
    }
    return 1;
}

// After the battle (the process f_7000319bc0, state word [+0x68]): its state 0 writes the battle's party back and marks
// who went up a level ([+0xd8 + slot]); a trainer battle (kind 1) then goes to state 1, the loop that starts the
// evolution event for each of them (f_7000728300 checks, f_700083cef0 starts it: the evolution scene), a static one
// (kind 2) to the capture (3) or the end (4). Ours, when the wild Pokémon was knocked out: from state 0 to the loop too,
// so a party Pokémon that reached its level evolves after the battle, as after a trainer's.
#define AFTER_BATTLE GUEST_ADDRESS(0x7000319bc0ull)
static bool g_evolve_check;  // the battle that just ended was ours, knocked out: its after-battle goes by the evolutions
static int after_battle_hook(Cpu *c, uint64_t addr) {
    uint64_t self = c->x[0], lr = c->x[30], sp = c->sp;
    uint32_t before = R32(self, 0x68);
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    if (g_evolve_check && before == 0 && R32(self, 0x68) == 4) {
        g_evolve_check = false;
        R32(self, 0x68) = 1;
        LOG("[wild] f%llu after the battle: the evolutions' check\n", (unsigned long long)renderer_game_frame());
    } else if (before == 0)
        g_evolve_check = false;
    return 1;
}

// The battle event (f_700028be80: state word [+0x68], the battle [+0x720], its result [[+0x720]+0x68]+0x508: 1 a win,
// 3 a run away). LARECOMP_WILDBATTLE_STATE_LOG=1 also logs its states and those of the static battle's process
// (f_7000289b40, same state word).
#define BATTLE_EVENT_UPDATE GUEST_ADDRESS(0x700028be80ull)
#define STATIC_UPDATE GUEST_ADDRESS(0x7000289b40ull)
static bool g_state_log;
// (a test setting: its environment variable, or on Android `setprop debug.lgpe.<prop> <value>`; NULL: neither)
static const char *test_value(const char *env, const char *prop) {
    if (getenv(env)) return getenv(env);
#ifdef __ANDROID__
    static __thread char v[92];
    char name[64];
    snprintf(name, sizeof name, "debug.lgpe.%s", prop);
    v[0] = 0;
    __system_property_get(name, v);
    return v[0] ? v : NULL;
#else
    (void)prop;
    return NULL;
#endif
}
// (a test switch: set, and not "0" on Android)
static bool test_switch(const char *env, const char *prop) {
    if (getenv(env)) return true;
    const char *v = test_value(env, prop);
    return v && v[0] != '0';
}
static int battle_event_hook(Cpu *c, uint64_t addr) {
    int k = addr == rt_addr(BATTLE_EVENT_UPDATE);
    // (60 fps: a battle, 30 fps without in-between images. start_battle says so, but the battle again starts from inside
    // a world update - field_hook - whose end took it back as the world's: that battle ran as a menu, at 60 with
    // in-between images, and its menus flickered. Said again on each of its updates.)
    if (k && g_active) {
        extern void fps60_scene_begin(void);
        fps60_scene_begin();
    }
    if (g_hidden && g_menu_up && g_catch.their_turn) {  // (A every 8 frames: the menu may not take it while it opens)
        extern void input_press_a_at(uint64_t frame);
        static uint64_t last;
        uint64_t f = renderer_game_frame();
        if (f >= last + 8 || f < last) last = f, input_press_a_at(f + 1);
    }
    if (g_hidden && renderer_game_frame() > g_hidden_since + HIDDEN_MAX) hidden_end(c, "too long");
    uint32_t st = R32(c->x[0], 0x68);
    // With the mode on, no battle has a time limit (setup_limit_hook; Cerulean's sidebar). The static battles' setup is
    // hooked there; this covers any other battle event that carries one, before its battle starts (state 4: the battle
    // runs). Not after: whether a running battle reads [+0x562] as its clock is unknown, and a 0 there might end it.
    // A battle event starts with 0xFFFF there (seen at state 0 on the RP6): the game's "no limit", left alone.
    uint16_t limit = k ? *(volatile uint16_t *)(uintptr_t)(c->x[0] + 0x562) : 0;
    if (k && g_enabled && st < 4 && limit && limit != 0xffff) {
        LOG("[wild] f%llu battle event %llx (state %u): its time limit (%u s) removed\n", (unsigned long long)renderer_game_frame(),
            (unsigned long long)c->x[0], st, limit);
        *(volatile uint16_t *)(uintptr_t)(c->x[0] + 0x562) = 0;
    }
    if (k && g_active && st == 4 && g_menu_seen && (R32(c->x[0], 0x574) & 0x80)) {  // (the legendaries' rule off: setup_limit_hook)
        R32(c->x[0], 0x574) &= ~0x80u;
        LOG("[wild] f%llu the battle's menu is up: a knocked out Pokémon faints\n", (unsigned long long)renderer_game_frame());
    }
    uint64_t bt = k && st >= 4 ? R64(c->x[0], 0x720) : 0, bd = bt ? R64(bt, 0x68) : 0;
    if (k && st == 5 && g_active && bd) {
        if (!g_catch.ended) {  // (state 5 runs once, but the hook may see it twice)
            g_catch.ended = true;
            uint32_t res = R32(bd, 0x508);
            LOG("[wild] f%llu the battle's result: %u\n", (unsigned long long)renderer_game_frame(), res);
            if ((res == 3 || g_catch.sure) && g_catch.requested) {
                R32(bd, 0x508) = 1;
                g_catch.catching = true;
                LOG("[wild] f%llu catch: the battle ended for the capture (HP %u/%u, status %u)\n", (unsigned long long)renderer_game_frame(),
                    g_catch.hp, g_catch.max_hp, g_catch.status);
            } else if (res == 1 && g_catch.have && g_catch.hp == 0) {
                R32(bd, 0x508) = 3;
                g_evolve_check = true;
                LOG("[wild] f%llu catch: the wild Pokémon fainted, no capture\n", (unsigned long long)renderer_game_frame());
            } else if (res == 1)
                g_catch.catching = true;
            else if (res == 0) {
                g_lost = true;
                LOG("[wild] f%llu the party fainted: the battle is lost\n", (unsigned long long)renderer_game_frame());
            }
        }
    }
    if (g_state_log) {
        static uint32_t last[2] = {0xffffffff, 0xffffffff};
        if (st != last[k]) {
            last[k] = st;
            LOG("[wild] f%llu %s %llx state %u", (unsigned long long)renderer_game_frame(), k ? "battle event" : "process",
                (unsigned long long)c->x[0], st);
            if (bd) LOG(" battle %llx data %llx result %d", (unsigned long long)bt, (unsigned long long)bd, (int)R32(bd, 0x508));
            LOG("\n");
        }
    }
    return 0;
}

// The static battle's setup (f_700028c770: x0 = the battle event, x1 -> {mode, configuration}) makes every static
// battle the legendaries' kind: a time limit of 300 seconds at [+0x562] (the "MATCH TIME" at the top left), and in the
// battle setup at [+0xe0] the flag 0x80 of [+0x574] and the byte [+0x584] - a knocked out Pokémon ends the battle on the
// spot (no fainting: the capture follows) and no Exp. Points. Ours: no time limit (0 hides it). The flag stays for the
// opening (cleared from the start, the game stopped: docs/HISTORICO.md), and goes once the command menu
// is up (battle_event_hook): a knocked out wild Pokémon then faints as in the trainer battles ("Rattata fainted!", it
// falls and is called back; model_joint_hook).
// With the mode on (Cerulean's "Traditional Wild Battle Mode"), the game's own static battles - Snorlax, the legendary
// birds, Mewtwo - lose their time limit too (PLAN.md L9 item 2); the rest of their kind (no fainting, the capture after
// a knock out) stays the game's.
#define STATIC_SETUP GUEST_ADDRESS(0x700028c770ull)
static int setup_limit_hook(Cpu *c, uint64_t addr) {
    if (!g_active && !g_enabled) return 0;
    uint64_t ev = c->x[0], lr = c->x[30];
    rt_call_original(c, addr);
    c->x[30] = lr;
    uint16_t was = *(volatile uint16_t *)(uintptr_t)(ev + 0x562);
    *(volatile uint16_t *)(uintptr_t)(ev + 0x562) = 0;
    if (!g_active && was)
        LOG("[wild] f%llu a static battle of the game's: its time limit (%u s) removed\n", (unsigned long long)renderer_game_frame(), was);
    return 1;
}

// Exp. Points (the battle main module's "exp on", f_70009d8ae0: competitor <= 1, setup byte +0x4a4 == 0 and flags +0x494
// without 0x80 / 0x800): in ours, on, as the trainer battles - the knock out gives the party its points, levels and moves
// ("<Pokémon> got N Exp. Points!", the party in waiting too) before the battle ends.
#define EXP_ENABLED GUEST_ADDRESS(0x70009d8ae0ull)
static int exp_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_active) return 0;
    // (a Pokémon caught by the engine's ball still has HP: the capture's result gives the points, not the battle)
    c->x[0] = !g_wild_bpp || *(volatile uint16_t *)(uintptr_t)(g_wild_bpp + 0x7e) == 0 || !wildbattle_traditional_catch();
    return 1;
}

// The server's run away roll (f_70009f7300, from the run away of f_70009f3ed0: true = got away; false = "You couldn't
// get away!" and the turn goes on): the player's turn that was the throw (decide_hook) doesn't get away.
#define ESCAPE_ROLL GUEST_ADDRESS(0x70009f7300ull)
static bool g_pass;  // the player's next run away is the throw's turn: it fails, its line unseen
static bool g_pass_line;  // its "You couldn't get away!": not shown (msg_hook, msgwin_hook)
static int g_broke = -1;  // Traditional Catching Mode: the throw that broke (its shake checks passed, 0..3) - the failed
                          // run's "You couldn't get away!" says so instead (msg_hook); -1 none
static int escape_roll_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_pass || !g_active) return 0;
    g_pass = false, g_pass_line = true;
    c->x[0] = 0;
    return 1;
}

// The client's "can it run away?" (f_7000a5c350: 5 yes; else "You can't escape!" - a trapping move such as Wrap, or
// an ability): CATCH goes out as a run away, but a ball can be thrown at a Pokémon that holds yours, so it answers yes.
#define CAN_ESCAPE GUEST_ADDRESS(0x7000a5c350ull)
static int escape_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_active || (!g_catch.requested && !g_pass)) return 0;
    c->x[0] = 5;
    return 1;
}

// The species data's accessor (pml's GetPersonalParam: x0 = the personal data, [x0+0x10] its personal_total.bin record,
// x1 = the parameter; 8 = the catch rate, the record's byte +8). During our capture the only one asking for the catch rate
// is the capture's formula (f_70007de080, every frame: the ring's colour follows it too). Test runs:
// LARECOMP_WILDBATTLE_FORCE_RATE=<n> answers n; LARECOMP_WILDBATTLE_CATCHLOG=1 logs who asks for it (each caller once).
#define PERSONAL_PARAM GUEST_ADDRESS(0x700071dfd0ull)
static bool g_catch_log;
static int personal_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (c->x[1] != 8) return 0;
    unsigned base = R8(R64(c->x[0], 0x10), 8);
    if (g_catch_log) {
        static uint64_t seen[16];
        static int n;
        bool known = false;
        for (int i = 0; i < n; i++) known |= seen[i] == c->x[30];
        if (!known && n < 16) {
            seen[n++] = c->x[30];
            LOG("[wild] f%llu catch rate asked: %u, lr %llx\n", (unsigned long long)renderer_game_frame(), base, (unsigned long long)c->x[30]);
        }
    }
    if (g_active && wildbattle_traditional_catch()) {
        // The battle engine's own ball asks here too: the rate with the fed berry's bonus (Razz 1.5, Silver 2.25,
        // Golden 4). Test runs: setprop debug.lgpe.wildshakes 4 answers 255, 0 answers 1.
        unsigned r = (unsigned)(base * berry_factor());
        char v[92] = "";
#ifdef __ANDROID__
        __system_property_get("debug.lgpe.wildshakes", v);
#endif
        if (v[0] == '4') r = 255;
        else if (v[0] == '0') r = 1;
        if (r > 255) r = 255;
        static unsigned last_r = 0xffff;
        static uint64_t last_lr;
        if (r != last_r || c->x[30] != last_lr) {
            last_r = r, last_lr = c->x[30];
            LOG("[wild] f%llu catch rate asked in the battle (lr %llx): %u -> %u (berry %u)\n", (unsigned long long)renderer_game_frame(),
                (unsigned long long)c->x[30], base, r, g_berry);
        }
        c->x[0] = r;
        return 1;
    }
    if (!g_catch.catching) return 0;
    static int forced = -2;  // (test runs: LARECOMP_WILDBATTLE_FORCE_RATE=<n> answers n, to make throws fail or succeed)
    if (forced == -2) forced = getenv("LARECOMP_WILDBATTLE_FORCE_RATE") ? atoi(getenv("LARECOMP_WILDBATTLE_FORCE_RATE")) : -1;
    if (forced < 0) return 0;
    unsigned r = (unsigned)forced;
    static unsigned last = 0xffff;
    if (r != last) {
        last = r;
        LOG("[wild] f%llu catch rate %u -> %u\n", (unsigned long long)renderer_game_frame(), base, r);
    }
    c->x[0] = r;
    return 1;
}

// A Pokémon's battle state from the game's own object (pml's CoreParam): [param+0x98] is its accessor, [acc+0x10] the
// core block (u32 encryption key, 4 bytes, 0xE0 encrypted), [acc+8] the party block (0x1C bytes: status u32 +0, level +4,
// HP +8, max HP +0xA, as PB7 +0xE8..), encrypted with the same key while [acc+0x18] is set (f_7000739640: the LCG
// 0x41C64E6D / 0x6073, each u16 xored with the high half).
typedef struct { uint32_t status; unsigned level, hp, max_hp; } PokeState;
static bool poke_state(uint64_t param, PokeState *st) {
    uint64_t acc = param ? R64(param, 0x98) : 0, calc = acc ? R64(acc, 8) : 0, core = acc ? R64(acc, 0x10) : 0;
    if (!calc || !core) return false;
    uint8_t d[0x1c];
    memcpy(d, (const void *)(uintptr_t)calc, sizeof d);
    if (R8(acc, 0x18)) {
        uint32_t seed = R32(core, 0);
        for (int i = 0; i < 0x1c / 2; i++) {
            seed = seed * 0x41C64E6Du + 0x6073u;
            ((uint16_t *)d)[i] ^= (uint16_t)(seed >> 16);
        }
    }
    st->status = *(const uint32_t *)d;
    st->level = d[4];
    st->hp = *(const uint16_t *)(d + 8);
    st->max_hp = *(const uint16_t *)(d + 0xa);
    return true;
}

// Research (LARECOMP_WILDBATTLE_HPSCAN=<A>:<B>, frames from the battle's start): where the battle keeps the wild Pokémon's
// HP. At A (full HP) every u16 of the heaps equal to its max HP is kept; at B (after a hit) those that dropped are logged.
static unsigned g_scan_max_hp;
#ifdef _WIN32
static DWORD WINAPI hpscan_thread(LPVOID unused) {
    (void)unused;
    long fa = 0, fb = 0, fc = 0;
    sscanf(getenv("LARECOMP_WILDBATTLE_HPSCAN"), "%ld:%ld:%ld", &fa, &fb, &fc);
    extern long input_mark_frame(void);
    while (input_mark_frame() < 0 || (long)renderer_game_frame() < input_mark_frame() + fa) Sleep(20);
    // (a bitmap per committed region: the heap is one region of gigabytes, and the value is common)
    struct { uint64_t base, size; uint8_t *bits; } reg[64];
    int nreg = 0;
    size_t n = 0;
    for (uint64_t a = GUEST_ADDRESS(0x7200000000ull); a < GUEST_ADDRESS(0x7800000000ull) && nreg < 64;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)(uintptr_t)a, &mbi, sizeof mbi)) break;
        uint64_t base = (uint64_t)(uintptr_t)mbi.BaseAddress, size = mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE) {
            uint8_t *bits = calloc(size / 16 + 1, 1);
            if (bits) {
                const uint16_t *w = (const uint16_t *)(uintptr_t)base;
                for (uint64_t i = 0; i < size / 2; i++)
                    if (w[i] == g_scan_max_hp) bits[i >> 3] |= (uint8_t)(1 << (i & 7)), n++;
                reg[nreg].base = base, reg[nreg].size = size, reg[nreg++].bits = bits;
            }
        }
        a = base + size;
    }
    LOG("[wild] f%llu HP scan: %zu words hold %u\n", (unsigned long long)renderer_game_frame(), n, g_scan_max_hp);
    while ((long)renderer_game_frame() < input_mark_frame() + fb) Sleep(20);
    // (B: those that dropped; with a C, only those that dropped again)
    size_t nc = 0, capc = 1 << 16;
    uint64_t *cand = malloc(capc * sizeof *cand);
    uint16_t *was = malloc(capc * sizeof *was);
    for (int r = 0; r < nreg; r++) {
        const uint16_t *w0 = (const uint16_t *)(uintptr_t)reg[r].base;
        for (uint64_t i = 0; i < reg[r].size / 2 && nc < capc; i++)
            if ((reg[r].bits[i >> 3] & (1 << (i & 7))) && w0[i] < g_scan_max_hp && w0[i]) cand[nc] = reg[r].base + 2 * i, was[nc++] = w0[i];
        free(reg[r].bits);
    }
    LOG("[wild] f%llu HP scan: %zu dropped\n", (unsigned long long)renderer_game_frame(), nc);
    if (fc) while ((long)renderer_game_frame() < input_mark_frame() + fc) Sleep(20);
    int shown = 0;
    for (size_t i = 0; i < nc && shown < 80; i++) {
        uint16_t v = *(const uint16_t *)(uintptr_t)cand[i];
        if (fc && v >= was[i]) continue;
        shown++;
        const uint16_t *w = (const uint16_t *)(uintptr_t)(cand[i] - 8);
        LOG("[wild]   %llx %u -> %u: around %04x %04x %04x %04x [%04x] %04x %04x %04x %04x\n", (unsigned long long)cand[i], was[i], v, w[0],
            w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8]);
    }
    free(cand), free(was);
    LOG("[wild] f%llu HP scan done (%d shown)\n", (unsigned long long)renderer_game_frame(), shown);
    return 0;
}
#endif

// The battle's own Pokémon (BTL_POKEPARAM): f_70009e4280 (x0 = it) writes it back to its pml object ([+0x60]) when the
// battle ends, won or run from: species u16 at +0x78, max HP +0x7c, HP +0x7e, the status conditions in the low 3 bits of
// +0xa0 (paralysis), +0xa8 (sleep), +0xb0 (freeze), +0xb8 (burn), +0xc0 (poison) (pml's order 1..5), the Pokémon's id
// in the battle at +0x87 (0..5 the player's, the wild one 12). LARECOMP_WILDBATTLE_HPLOG=1 logs each.
#define BPP_REFLECT GUEST_ADDRESS(0x70009e4280ull)
#define R16(p, o) (*(volatile uint16_t *)((uintptr_t)(p) + (o)))
static bool g_hp_log;
static int reflect_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    uint64_t b = c->x[0];
    unsigned status = 0;
    for (int i = 0; i < 5 && !status; i++) if (R8(b, 0xa0 + 8 * i) & 7) status = (unsigned)i + 1;
    if (g_hp_log)
        LOG("[wild] f%llu battle Pokémon %llx: species %u HP %u/%u status %u\n", (unsigned long long)renderer_game_frame(), (unsigned long long)b,
            R16(b, 0x78), R16(b, 0x7e), R16(b, 0x7c), status);
    if (g_active && R8(b, 0x87) >= 6) {  // (+0x87: the Pokémon's id in the battle, 0..5 the player's)
        g_catch.have = true;
        g_catch.hp = R16(b, 0x7e), g_catch.max_hp = R16(b, 0x7c), g_catch.status = status;
        memcpy(g_catch.status_raw, (const void *)(uintptr_t)(b + 0xa0), sizeof g_catch.status_raw);
    }
    return 0;
}

// One ball at a time: the capture's "no Poké Ball left" check (f_7000919970: the bag has none of items 4, 12, 5, 3, 2, 1)
// answers yes once a throw of our capture didn't hold. The scene then withdraws by itself (its own way out, poke_get
// message 7) and the battle starts again (dtor_hook).
#define NO_BALLS_LEFT GUEST_ADDRESS(0x7000919970ull)
static int noballs_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_catch.catching || g_catch.throws < 1 || g_catch.caught) return 0;
    c->x[0] = 1;
    return 1;
}

// The lines the catch changes, in the game's language (runtime/mods.c: game_language). A message file's line is decrypted
// by f_70006786b0 (x0 = its data: [+0x90] -> u16 line count at +2, [+0x98] the lines' table, 8 bytes each from +4: u32
// offset, u16 length; x1 = the line, w2 = its length, w3 = its index, x4 = the string buffer: u16 *text at +0x58,
// capacity +0x78, length +0x7a). The files are told apart by their line count (the same in every language), only while
// one of our battles or captures runs: btl_std.dat (392 lines) line 82 "You got away safely!" when the battle ends for
// the capture (line 4 "A wild X appeared!", when the battle comes back after one, isn't shown: msgwin_hook);
// poke_get.dat (70 lines) line 1 "Oh! You encountered a wild X!" -> its own line 2 "Now's your chance! Catch the wild X!"
// (the legendaries' one), line 7 "You don't have a single Poké Ball left!..." when one ball didn't hold (noballs_hook), and the menu's way out - it brings the battle back - line 24 "Run away", line 4 "Do you want to
// give up catching this Pokémon?" and line 14 "You got away safely!".
#define MSG_DECRYPT GUEST_ADDRESS(0x70006786b0ull)
#define BTL_STD_LINES 392
#define POKE_GET_LINES 70
#include <uchar.h>
enum { TXT_CATCHING, TXT_AGAIN, TXT_RUN, TXT_RUN_ASK, TXT_RUN_DONE, TXT_GOTCHA, TXT_N };
// The language of our own lines: the one the game's text is in. That is the save's - the game asks for a language when
// a new game starts and keeps it, whatever the console's is - so the launcher's choice (game_language: what the game is
// told the console's language is) can differ from what is on the screen (RP6, 2026-11-20: larecomp.ini game_lang = ja
// with an English save - the game in English, our lines in Japanese). The game keeps its text's language as a number
// in a global (the word at main +0x1614b34 in both 1.0.0 builds, set by f_70001b3280 / Pikachu f_70001b3250), which f_70001b3290 turns into the
// message files' folder, bin/message/<folder>/: 1 JPN_KANJI, 2 English, 3 French, 4 Italian, 5 German, 6 Spanish,
// 7 Korean, 8 Simp_Chinese, 9 Trad_Chinese, anything else JPN. (The files themselves are opened by a path without the
// folder - "common/btl_std.dat" - so their loads don't tell.) Unknown build, or no number yet: game_language.
#define TEXT_LANGUAGE GUEST_ADDRESS(0x7001614b34ull)
static const char *text_language(void) {
    extern const char *game_language(void);
    extern bool rt_game_build_full(void);
    static const char *const k[] = {NULL, "ja", "en", "fr", "it", "de", "es", "ko", "zh-CN", "zh-TW"};
    static uint32_t last;
    if (!rt_game_build_full()) return game_language();
    uint32_t id = R32(TEXT_LANGUAGE, 0);
    if (id != last) {
        last = id;
        LOG("[wild] f%llu the game's text is in language %u (%s; the launcher's: %s)\n", (unsigned long long)renderer_game_frame(), id,
            id >= 1 && id <= 9 ? k[id] : "not one of ours: the launcher's", game_language());
    }
    return id >= 1 && id <= 9 ? k[id] : game_language();
}
static const struct { const char *lang; const char16_t *t[TXT_N]; } k_catch_text[] = {
    {"en", {u"Time to catch it!", u"It’s still raring to go!\nBack to the battle!", u"Back to battle",
            u"Do you want to go back to the battle?", u"Back to the battle!", u"Gotcha! The wild Pokémon was caught!"}},
    {"es", {u"¡Es hora de atraparlo!", u"¡Todavía tiene ganas de pelear!\n¡De vuelta al combate!", u"Volver al combate",
            u"¿Quieres volver al combate?", u"¡De vuelta al combate!", u"¡Ya está! ¡Has atrapado al Pokémon salvaje!"}},
    {"fr", {u"C’est le moment de le capturer !", u"Il est encore en forme !\nRetour au combat !", u"Retour au combat",
            u"Voulez-vous retourner au combat ?", u"Retour au combat !", u"Et hop ! Le Pokémon sauvage est attrapé !"}},
    {"de", {u"Zeit, es zu fangen!", u"Es ist noch kampfbereit!\nZurück in den Kampf!", u"Zurück zum Kampf",
            u"Möchtest du zum Kampf zurückkehren?", u"Zurück in den Kampf!", u"Toll! Das wilde Pokémon wurde gefangen!"}},
    {"it", {u"È il momento di catturarlo!", u"È ancora pronto a lottare!\nSi torna alla lotta!", u"Torna alla lotta",
            u"Vuoi tornare alla lotta?", u"Si torna alla lotta!", u"Preso! Il Pokémon selvatico è stato catturato!"}},
    {"ja", {u"いまだ！ つかまえよう！", u"まだ たたかう きだ！\nバトルに もどろう！", u"バトルに もどる", u"バトルに もどりますか？",
            u"バトルに もどった！", u"やったー！ やせいの ポケモンを つかまえたぞ！"}},
    {"ko", {u"지금이다! 잡아 보자!", u"아직 싸울 생각인 것 같다!\n다시 배틀이다!", u"배틀로 돌아간다", u"배틀로 돌아가겠습니까?",
            u"배틀로 돌아왔다!", u"신난다-! 야생 포켓몬을 잡았다!"}},
    {"zh-CN", {u"现在就来捕捉吧！", u"它还想继续战斗！\n回到对战吧！", u"回到对战", u"要回到对战吗？", u"回到对战了！", u"太好了！收服了野生的宝可梦！"}},
    {"zh-TW", {u"現在就來捕捉吧！", u"牠還想繼續戰鬥！\n回到對戰吧！", u"回到對戰", u"要回到對戰嗎？", u"回到對戰了！", u"太好了！收服了野生的寶可夢！"}},
};
static const char16_t *catch_text(int which) {
    const char *l = text_language();
    size_t best = 0;
    for (size_t i = 0; i < sizeof k_catch_text / sizeof *k_catch_text; i++)
        if (!strncmp(l, k_catch_text[i].lang, strlen(k_catch_text[i].lang))) best = i;
    return k_catch_text[best].t[which];
}
// Traditional Catching Mode: a throw that broke, by the shake checks it passed (the mainline games' four lines)
static const struct { const char *lang; const char16_t *t[4]; } k_broke_text[] = {
    {"en", {u"Oh no! The Pokémon broke free!", u"Aww! It appeared to be caught!", u"Aargh! Almost had it!", u"Gah! It was so close, too!"}},
    {"es", {u"¡Oh, no! ¡El Pokémon se ha escapado!", u"¡Vaya! ¡Parecía que lo habías atrapado!", u"¡Argh! ¡Casi lo consigues!",
            u"¡Rayos! ¡Ha faltado muy poco!"}},
    {"fr", {u"Oh non ! Le Pokémon s’est libéré !", u"Mince ! Ça y était presque !", u"Raaah ! Presque !", u"Zut ! C’était pas loin !"}},
    {"de", {u"Oh nein! Das Pokémon hat sich befreit!", u"Mist! Es sah so aus, als hätte es geklappt!", u"Argh! Beinahe!",
            u"Verflixt! Das war knapp!"}},
    {"it", {u"Oh, no! Il Pokémon si è liberato!", u"Uffa! Sembrava catturato!", u"Argh! C’eri quasi!", u"Accidenti! Mancava pochissimo!"}},
    {"ja", {u"ああ！ ポケモンが ボールから でてしまった！", u"あーん！ つかまえたと おもったのに！", u"あぁ！ おしい！ もうすこしで つかまえられたのに！",
            u"うーん！ あと すこしだったのに！"}},
    {"ko", {u"앗! 포켓몬이 볼에서 나와 버렸다!", u"아앗! 잡았다고 생각했는데!", u"아! 아깝다! 조금만 더 하면 잡을 수 있었는데!", u"으윽! 조금만 더였는데!"}},
    {"zh-CN", {u"啊！宝可梦从球里出来了！", u"唉！还以为抓到了！", u"啊！好可惜！差一点就抓到了！", u"呜！就差一点点！"}},
    {"zh-TW", {u"啊！寶可夢從球裡出來了！", u"唉！還以為抓到了！", u"啊！好可惜！差一點就抓到了！", u"嗚！就差一點點！"}},
};
static const char16_t *broke_text(int shakes) {
    const char *l = text_language();
    size_t best = 0;
    for (size_t i = 0; i < sizeof k_broke_text / sizeof *k_broke_text; i++)
        if (!strncmp(l, k_broke_text[i].lang, strlen(k_broke_text[i].lang))) best = i;
    return k_broke_text[best].t[shakes < 0 ? 0 : shakes > 3 ? 3 : shakes];
}
static void put_text(uint64_t sb, const char16_t *t) {
    uint16_t *buf = (uint16_t *)(uintptr_t)R64(sb, 0x58);
    unsigned cap = R16(sb, 0x78), n = 0;
    if (!buf || !cap) return;
    for (; t[n] && n + 1 < cap; n++) buf[n] = t[n];
    buf[n] = 0;
    R16(sb, 0x7a) = (uint16_t)n;
}
static bool g_msg_log;
bool wildbattle_quick_intro(void);
// A throw's sequence armed for the line being made (throw_wait_hook plays it before the line's window opens):
// cr_throw_<shakes>.bseq / cr_catch.bseq (tools/cerulean_seq.py, served from cerulean/romfs by runtime/services/fs.c);
// LARECOMP_WILDBATTLE_THROWSEQ=<name> plays another (research). setprop debug.lgpe.throwseq 0: no sequence.
static bool throw_arm(const char *name, bool no_line) {
    const char *e = getenv("LARECOMP_WILDBATTLE_THROWSEQ");
    char path[160], host[200];
    snprintf(path, sizeof path, "bin/battle/waza/sequence/%s.bseq", e && *e ? e : name);
    snprintf(host, sizeof host, "cerulean/romfs/%s", path);
    bool on = (e && *e) || !access(host, R_OK);
#ifdef __ANDROID__
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.lgpe.throwseq", v);
    if (v[0] == '0') on = false;
#endif
    if (!on) {
        LOG("[wild] f%llu the throw's sequence not played (%s)\n", (unsigned long long)renderer_game_frame(), host);
        return false;
    }
    snprintf(g_throw.path, sizeof g_throw.path, "%s", path);
    g_throw.state = THROW_PENDING, g_throw.have_win = false, g_throw.no_line = no_line;
    return true;
}
static bool g_skip_window;  // the next message window isn't opened (msgwin_hook)
static const char16_t *nick_question(void);
static int msg_hook(Cpu *c, uint64_t addr) {
    if (!g_active && !g_catch.catching) return 0;
    uint64_t md = c->x[0], sb = c->x[4], lr = c->x[30], sp = c->sp;
    unsigned lines = R16(R64(md, 0x90), 2), idx = (unsigned)c->x[3] & 0xffff;
    if (g_msg_log) LOG("[wild] f%llu line %u of %llx (%u lines)\n", (unsigned long long)renderer_game_frame(), idx, (unsigned long long)md, lines);
    const char16_t *mine = NULL;
    // (the line after "Back to battle", "Back to the battle!", doesn't wait for A: runtime/hle/input.c presses it)
    if (lines == POKE_GET_LINES && g_catch.catching && idx == 14 && R32(md, 0x54)) {
        extern void input_press_a_at(uint64_t frame);
        static uint64_t last;
        uint64_t f = renderer_game_frame();
        if (f > last + 30) last = f, input_press_a_at(f + 6), input_press_a_at(f + 16);
    }
    if (lines == BTL_STD_LINES && idx == 82 && g_catch.requested) {
        mine = catch_text(TXT_CATCHING);
        // (Traditional Catching Mode, the throw that held: the ball's three shakes and its click play here, in the
        // battle, and the run away's line says so after them. The capture's own "Gotcha!" belongs to its judge, which
        // capture_sm_hook skips.)
        if (g_catch.sure && throw_arm("cr_catch", false)) mine = catch_text(TXT_GOTCHA);
    }
    else if (lines == BTL_STD_LINES && idx == 77 && g_active && g_catch_bag && wildbattle_traditional_catch()) {
        // (a berry from CATCH's Bag screen: the engine took it and says "You used a Razz Berry." "But it had no effect!" -
        // the second line isn't shown, and the berry counts for the throws that follow)
        berry_fed(c);
        g_skip_window = true;
    }
    else if (lines == BTL_STD_LINES && idx == 87 && g_nick_line) mine = nick_question();
    else if (lines == BTL_STD_LINES && idx == 4 && wildbattle_quick_intro()) g_skip_window = true;
    else if (lines == BTL_STD_LINES && idx == 83 && g_pass_line && g_broke >= 0) {  // (the throw that broke: shown, ours)
        // The turn waits for the throw (throw_wait_hook): this line's window isn't opened now (msgwin_hook keeps its
        // call) but when the sequence has ended. (Started here and left alone it ran alongside the turn - the wild
        // Pokémon moved from inside the ball and its move's sequence cut ours short. RP6, 2026-11-16.)
        char name[32];
        snprintf(name, sizeof name, "cr_throw_%d", g_broke < 0 ? 0 : g_broke > 3 ? 3 : g_broke);
        g_pass_line = false, mine = broke_text(g_broke), g_broke = -1;
        throw_arm(name, false);
    }
    else if (lines == BTL_STD_LINES && idx == 83 && g_pass_line) g_pass_line = false, g_skip_window = true;
    else if (lines == POKE_GET_LINES && idx == 7 && g_catch.catching && g_catch.throws >= 1 && !g_catch.caught) mine = catch_text(TXT_AGAIN);
    else if (lines == POKE_GET_LINES && g_catch.catching && (idx == 24 || idx == 4 || idx == 14))  // (its way out: the battle again)
        mine = catch_text(idx == 24 ? TXT_RUN : idx == 4 ? TXT_RUN_ASK : TXT_RUN_DONE);
    else if (lines == POKE_GET_LINES && idx == 1 && g_catch.catching && R32(md, 0x54) && R64(md, 0x98)) {  // (+0x54: in memory)
        uint64_t info = R64(md, 0x98) + 4 + 2 * 8;  // (line 2, decrypted with its own index)
        c->x[1] = R64(md, 0x98) + R32(info, 0), c->x[2] = R16(info, 4), c->x[3] = 2;
        return 0;
    }
    if (!mine) return 0;
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    put_text(sb, mine);
    c->x[0] = sb;
    return 1;
}

// The battle's message window opening a text (f_7000aaf230: x0 = the window, x1 = the string): in the battle again the
// opening's "A wild X appeared!" isn't shown.
#define MSG_WINDOW_SHOW GUEST_ADDRESS(0x7000aaf230ull)
static int msgwin_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_throw.state == THROW_PENDING && !g_throw.have_win) {  // (the broke-free line: opened after the throw)
        g_throw.have_win = true;
        g_throw.win = c->x[0], g_throw.str = c->x[1], g_throw.flag = c->x[2];
        return 1;
    }
    if (!g_skip_window) return 0;
    g_skip_window = false;
    LOG("[wild] f%llu the battle again: the opening's message not shown\n", (unsigned long long)renderer_game_frame());
    return 1;
}

// The capture's way out (its menu's "Run away", ours "Back to battle": f_70007d2380 makes the dialog at [scene+0x760],
// a state machine at +0x10: [+0x10] state, [+0x14] the next, [+0x1c] a flag): state 0 (f_70007de440) asks "Do you want
// to give up catching this Pokémon?" and its answer "yes" leads to state 1 (f_70007de7d0, the way out). In our capture
// there's no question: state 0 goes straight to 1.
#define RUN_ASK GUEST_ADDRESS(0x70007de440ull)
static int run_ask_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_catch.catching) return 0;
    R32(c->x[0], 0x14) = 1;
    R8(c->x[0], 0x1c) = 0;
    return 1;
}

// Research (LARECOMP_WILDBATTLE_MSGLOG=1): message files as they are loaded (f_70001afc00: x0 = the object, x1 -> {u64
// hash, char *path, ...}; the path has no language folder: "common/btl_std.dat"); msg_hook logs the lines decrypted
// during our battles and captures
#define MSG_LOAD GUEST_ADDRESS(0x70001afc00ull)
static int msgload_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    uint64_t desc = c->x[1], path = desc ? R64(desc, 8) : 0;
    LOG("[wild] f%llu message file %s -> %llx\n", (unsigned long long)renderer_game_frame(), path ? (const char *)(uintptr_t)path : "?",
        (unsigned long long)c->x[0]);
    return 0;
}
// The capture's judgement of a throw (f_70007dcb00, x0 = the judge): the four shake checks of the classic formula
// (b = 65536 / (255 / a)^(3/16), the scene's xorshift at [[+8]+0x720]), the number that passed at +0x128: 4 holds.
#define CAPTURE_JUDGE GUEST_ADDRESS(0x70007dcb00ull)
static int judge_hook(Cpu *c, uint64_t addr) {
    uint64_t judge = c->x[0], lr = c->x[30], sp = c->sp;
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    if (g_catch.catching) {
        unsigned shakes = R32(judge, 0x128);
        g_catch.throws++;
        if (shakes >= 4) g_catch.caught = true;
        LOG("[wild] f%llu catch: throw %d, %u shake check(s) passed%s\n", (unsigned long long)renderer_game_frame(), g_catch.throws, shakes,
            shakes >= 4 ? ": caught" : "");
    }
    return 1;
}

// BTL_POKEPARAM::Setup (f_70009e2490: x0 = the battle's Pokémon, x1 -> its pml object): species +0x78, HP +0x7e, max HP
// +0x7c from the pml object. LARECOMP_WILDBATTLE_HPLOG=1 logs each one set up.
#define BPP_SETUP GUEST_ADDRESS(0x70009e2490ull)
static int setup_hook(Cpu *c, uint64_t addr) {
    uint64_t b = c->x[0], src = c->x[1], lr = c->x[30], sp = c->sp;
    uint8_t id = R8(src, 0x30);
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    extern uint64_t g_wild_bpp;
    if (g_active && id >= 6) g_wild_bpp = b;  // (Traditional Catching Mode reads its HP and status live: traditional_throw)
    // the battle again after a capture that didn't hold: the wild Pokémon (id >= 6) as it was when the last one ended
    if (g_active && g_catch.rebattle && g_catch.have && id >= 6) {
        R16(b, 0x7e) = (uint16_t)(g_catch.hp < R16(b, 0x7c) ? g_catch.hp : R16(b, 0x7c));
        memcpy((void *)(uintptr_t)(b + 0xa0), g_catch.status_raw, sizeof g_catch.status_raw);
    }
    // (test runs: LARECOMP_WILDBATTLE_HP=<n> starts the wild Pokémon with n HP - a knock out in one move)
    static int hp = -2;
    if (hp == -2) hp = getenv("LARECOMP_WILDBATTLE_HP") ? atoi(getenv("LARECOMP_WILDBATTLE_HP")) : -1;
    if (g_active && hp > 0 && id >= 6 && !g_catch.rebattle) R16(b, 0x7e) = (uint16_t)(hp < R16(b, 0x7c) ? hp : R16(b, 0x7c));
    // (test runs: debug.lgpe.wildweak 1 starts it with 1 HP - with debug.lgpe.wildshakes 4, a ball that all but always holds)
    if (g_active && id >= 6 && !g_catch.rebattle && test_switch("LARECOMP_WILDBATTLE_WEAK", "wildweak")) R16(b, 0x7e) = 1;
    // (test runs: LARECOMP_WILDBATTLE_LOSE=1 starts the player's first Pokémon with 1 HP and the others fainted - a loss)
    if (g_active && id < 6 && test_switch("LARECOMP_WILDBATTLE_LOSE", "wildlose")) R16(b, 0x7e) = id == 0 ? 1 : 0;
    if (g_hp_log)
        LOG("[wild] f%llu battle Pokémon %llx set up: species %u HP %u/%u, id %u\n", (unsigned long long)renderer_game_frame(),
            (unsigned long long)b, R16(b, 0x78), R16(b, 0x7e), R16(b, 0x7c), id);
    return 1;
}

// The battle's command menu (docs/MODO-BATALHA.md, stage 6). With the menu's files of runtime/hle/catch_button.c it has a
// fifth button, CATCH (uikit hash g_catch_button_hash, shown before RUN), that the game doesn't know: f_7000ab2730 sets up the
// four buttons' views (each f_7000ab2e60: the button found by hash, its pattern frame, and its decide callback written at
// [button+0x150]: f_7000ab49f0 / ab4a20 / ab4a30 / ab4a50 with {view, event} stored at +0x170; on a decision it writes
// {1, id} to the event, id = the table at 0x7000f98258 indexed by the view's pattern frame [view+8]: 1..4 fight, Pokémon,
// bag, run, 7 back). Our hook gives CATCH the same callback with a view of frame 5: id 0, which the game's own handling
// (f_7000ab1e80, ids 1..7) leaves alone, and decide_hook turns into the catch: the action RUN (4, the battle ends as a run
// away: battle_event_hook) with the catch asked for.
#define CMD_VIEWS GUEST_ADDRESS(0x7000ab2730ull)
#define CMD_DECIDE GUEST_ADDRESS(0x7000ab1e80ull)
#define CMD_OWNER GUEST_ADDRESS(0x7000ab1670ull)
#define BUTTON_FIND GUEST_ADDRESS(0x7000368330ull)     // (layout, -> u64 hash) -> the uikit button
#define BUTTON_INVOKE GUEST_ADDRESS(0x7000ab49f0ull)   // the decide callback's four functions
#define BUTTON_DESTROY GUEST_ADDRESS(0x7000ab4a20ull)
#define BUTTON_CLONE GUEST_ADDRESS(0x7000ab4a30ull)
#define BUTTON_MOVE GUEST_ADDRESS(0x7000ab4a50ull)
static uint64_t g_menu_event;           // the menu's event: {u32 type (1 decided), u32 id}, the callback writes it
static int32_t g_catch_view[4] __attribute__((aligned(16))) = {0, 0, 5, 0};  // (a view of pattern frame 5: id 0)
extern uint64_t g_catch_button_hash;    // (runtime/hle/catch_button.c, when it made the menu's files)
static int views_hook(Cpu *c, uint64_t addr) {
    uint64_t views = c->x[0], lr = c->x[30], sp = c->sp;
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    g_menu_event = views + 0x270;
    g_menu_seen = true;
    if (g_hidden && g_catch.their_turn)  // (the menu answered unseen, decide_hook: A pressed until it takes - battle_event_hook)
        g_menu_up = true;
    else
        hidden_end(c, "its menu");
    uint64_t list = R64(views, 0x158), holder = list ? R64(list, 0) : 0, layout = holder ? R64(holder, 0x58) : 0;
    if (!layout) return 1;
    uint64_t hash = g_catch_button_hash, keep[32];
    if (!hash) return 1;
    memcpy(keep, c->x, sizeof keep);
    c->x[0] = layout, c->x[1] = (uint64_t)(uintptr_t)&hash;
    rt_call_original(c, BUTTON_FIND);
    uint64_t button = c->x[0];
    memcpy(c->x, keep, sizeof keep);
    c->x[30] = lr, c->sp = sp;
    if (!button) return 1;  // (the game's own menu: four buttons)
    R64(button, 0x170) = (uint64_t)(uintptr_t)g_catch_view, R64(button, 0x178) = g_menu_event;
    R64(button, 0x168) = rt_addr(BUTTON_MOVE), R64(button, 0x160) = rt_addr(BUTTON_CLONE);
    R64(button, 0x158) = rt_addr(BUTTON_DESTROY), R64(button, 0x150) = rt_addr(BUTTON_INVOKE);
    if (getenv("LARECOMP_WILDBATTLE_MENULOG"))
        LOG("[wild] f%llu CATCH button %llx wired (event %llx)\n", (unsigned long long)renderer_game_frame(), (unsigned long long)button,
            (unsigned long long)g_menu_event);
    return 1;
}

// the decide callback (x0 -> its stored {view, event}): CATCH's is ours (the event is read by the menu before
// f_7000ab1e80 runs, so the press is noted here)
static bool g_catch_pressed;
static int invoke_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (R64(c->x[0], 0) == (uint64_t)(uintptr_t)g_catch_view) g_catch_pressed = true;
    return 0;
}

// ---- Traditional Catching Mode (L9-WILD-BATTLE-PLAN.md stage E, first version) ----
// CATCH judges the throw in the battle: the mainline formula on the game's own catch rate (bin/pokelib/personal/
// personal_total.bin: 0x54-byte records by species, the rate at +8; a form's record from the u16 at +0x1c, the form count
// at +0x20), the wild Pokémon's live HP and status (its BTL_POKEPARAM, kept by setup_hook), then the four shake checks
// (b = 65536 / (255 / a)^(3/16)). Broke: the player's turn is a run away that fails (escape_roll_hook) and its line says
// how close it was; the wild Pokémon then moves, the menu comes back - no scene change. Held: the battle ends into the
// capture as before, which can't fail now (catch_value_hook: 255). The ball is a Poké Ball until the menu has the bag's
// balls and berries (stage C); none is taken from the bag yet.
uint64_t g_wild_bpp;  // the wild Pokémon in the battle running (setup_hook)
bool wildbattle_traditional_catch(void);
static uint8_t *g_personal;
static size_t g_personal_n;
static int catch_rate(uint32_t species, uint32_t form) {
    static bool tried;
    if (!tried) {
        tried = true;
        int fd;
        uint64_t off, size;
        if (romfs_image_file("bin/pokelib/personal/personal_total.bin", &fd, &off, &size) && size >= 0x54 && size < (1u << 20)) {
            g_personal = malloc((size_t)size);
            if (g_personal && pread(fd, g_personal, (size_t)size, (off_t)off) == (ssize_t)size) g_personal_n = (size_t)size / 0x54;
            else free(g_personal), g_personal = NULL;
        }
        if (!g_personal) LOG("[wild] personal_total.bin not readable: catch rate 45 for every species\n");
    }
    if (!g_personal || species >= g_personal_n) return 45;
    const uint8_t *r = g_personal + 0x54 * (size_t)species;
    uint32_t first = r[0x1c] | (uint32_t)r[0x1d] << 8, count = r[0x20], i = species;
    if (form && form < count && first) i = first + form - 1;
    return i < g_personal_n ? g_personal[0x54 * (size_t)i + 8] : r[8];
}
static uint32_t throw_rng(void) {
    static uint64_t s;
    if (!s) s = (uint64_t)time(NULL) * 0x9E3779B97F4A7C15ull ^ renderer_game_frame() ^ (uint64_t)(uintptr_t)&s;
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return (uint32_t)(s >> 16) & 0xffff;
}
// The shake checks passed (4: caught)
static int traditional_throw(void) {
    uint64_t b = g_wild_bpp;
    unsigned hp = b ? R16(b, 0x7e) : 1, max = b ? R16(b, 0x7c) : 1, status = 0;
    for (int i = 0; b && i < 5 && !status; i++) if (R8(b, 0xa0 + 8 * i) & 7) status = (unsigned)i + 1;
    if (!max) max = 1;
    if (hp > max) hp = max;
    uint32_t species = g_wild_valid && !g_explicit ? g_wild_species : b ? R16(b, 0x78) : (uint32_t)g_species;
    uint32_t form = g_wild_valid && !g_explicit ? g_wild_form : 0;
    int rate = catch_rate(species, form);
    const double ball = 1.0;  // (a Poké Ball; stage C: the one picked from the bag)
    double a = (3.0 * max - 2.0 * hp) * rate * ball / (3.0 * max);
    a *= status == 2 || status == 3 ? 2.5 : status ? 1.5 : 1.0;
    int shakes = 0;
    if (a >= 255) shakes = 4;
    else {
        double bb = 65536.0 / pow(255.0 / (a > 1 ? a : 1), 3.0 / 16.0);
        while (shakes < 4 && throw_rng() < bb) shakes++;
    }
#ifdef __ANDROID__
    {   // (test runs: setprop debug.lgpe.wildshakes 0..3 forces a throw that breaks after that many shakes, 4 a catch;
        // unset or -1: the roll)
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.wildshakes", v);
        if (v[0] && atoi(v) >= 0 && atoi(v) <= 4) shakes = atoi(v), LOG("[wild] (debug.lgpe.wildshakes: %d)\n", shakes);
    }
#endif
    LOG("[wild] f%llu traditional throw: species %u form %u rate %d, HP %u/%u, status %u -> a %.1f, %d shake check(s) passed%s\n",
        (unsigned long long)renderer_game_frame(), species, form, rate, hp, max, status, a, shakes, shakes >= 4 ? ": caught" : "");
    return shakes;
}

static int decide_hook(Cpu *c, uint64_t addr) {
    uint64_t frame = c->x[0], lr = c->x[30], sp = c->sp;
    bool pressed = g_catch_pressed;
    g_catch_pressed = false;
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    uint64_t keep[32];
    memcpy(keep, c->x, sizeof keep);
    c->x[0] = frame;
    rt_call_original(c, CMD_OWNER);
    uint64_t owner = c->x[0];
    memcpy(c->x, keep, sizeof keep);
    c->x[30] = lr, c->sp = sp;
    uint64_t act = owner ? R64(owner, 0x78) : 0;
    if (act) {
        char line[3 * 0x40 + 8];
        size_t n = 0;
        for (unsigned i = 0; i < 0x40; i++) n += (size_t)snprintf(line + n, sizeof line - n, "%02x%s", R8(act, i), (i & 3) == 3 ? " " : "");
        LOG("[wild] f%llu menu choice: %s, action %u (%s)\n", (unsigned long long)renderer_game_frame(), pressed ? "CATCH" : "the game's",
            R32(act, 0x10), line);
    }
    if (!g_active || !act) return 1;
    g_catch.chose = true;
    // the battle again after a ball that broke: the player's first turn was the throw. The menu is answered unseen with
    // a run away that doesn't get away (escape_roll_hook) and whose line isn't shown, so the wild Pokémon moves alone,
    // then the menu comes back. (A "skip" action, 7 / 5 / 0, left the turn waiting for a move.)
    if (g_catch.their_turn) {
        g_catch.their_turn = false;
        g_pass = true;
        LOG("[wild] f%llu the battle again: the player's turn was the throw\n", (unsigned long long)renderer_game_frame());
        R32(act, 0x10) = 4;
        R32(frame, 0x184) = 0;
        hidden_end(c, "their turn");
        return 1;
    }
    // (test runs: LARECOMP_WILDBATTLE_AUTOCATCH=<n> turns the n-th choice in each battle into a catch)
    static int autocatch = -1;
    if (autocatch < 0) autocatch = getenv("LARECOMP_WILDBATTLE_AUTOCATCH") ? atoi(getenv("LARECOMP_WILDBATTLE_AUTOCATCH")) : 0;
    bool test = autocatch > 0 && ++g_catch.choices == autocatch;
    extern bool rt_game_build_full(void);
    if (rt_game_build_full() && wildbattle_traditional_catch()) {
        // CATCH is the Bag button with the catch items in its lists; the game's own Bag gets its own back
        if (catch_bag_open(c, pressed || test) && (pressed || test)) {
            R32(act, 0x10) = 3;
            R32(frame, 0x184) = 0;
            LOG("[wild] f%llu CATCH: the Bag screen on the balls and berries\n", (unsigned long long)renderer_game_frame());
        }
        return 1;
    }
    if (pressed || test) {
        R32(act, 0x10) = 4;
        R32(frame, 0x184) = 0;
        bool traditional = wildbattle_traditional_catch();
        if (traditional) g_catch.balls++;
        int shakes = traditional ? traditional_throw() : 4;
        if (shakes >= 4) {
            g_catch.requested = true;
            g_catch.sure = traditional;
            LOG("[wild] f%llu catch asked for%s\n", (unsigned long long)renderer_game_frame(), traditional ? " (held: to the capture)" : "");
        } else {
            g_pass = true;  // (the turn is the throw: a run away that fails, then the wild Pokémon moves)
            g_broke = shakes;
        }
    }
    return 1;
}

// Research (LARECOMP_WILDBATTLE_MENULOG=1): the menu's events (f_7000ab1af0: w1 = 1 a button decided, 2..4 others)
#define CMD_EVENT GUEST_ADDRESS(0x7000ab1af0ull)
static int cmdevent_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    LOG("[wild] f%llu menu event %u\n", (unsigned long long)renderer_game_frame(), (unsigned)c->x[1]);
    return 0;
}

// Research (LARECOMP_WILDBATTLE_MENULOG=1): the battle's command menu frame (f_7000aaac10 builds it: x8 -> the handle) and
// its methods, read from the relocated vtable
#define CMD_FRAME_NEW GUEST_ADDRESS(0x7000aaac10ull)
static int cmdframe_hook(Cpu *c, uint64_t addr) {
    uint64_t out = c->x[8], lr = c->x[30];
    rt_call_original(c, addr);
    c->x[30] = lr;
    uint64_t obj = R64(out, 0), vt = R64(GUEST_ADDRESS(0x7001608ed8ull), 0) + 0x10;  // (the class' vtable, from the constructor f_7000aab290)
    LOG("[wild] f%llu command frame %llx vtable %llx:", (unsigned long long)renderer_game_frame(), (unsigned long long)obj, (unsigned long long)vt);
    for (int i = 0; vt && i < 64; i++) LOG(" %llx", (unsigned long long)R64(vt, 8 * i));
    LOG("\n");
    return 1;
}

// The capture after a battle (f_700031a0e0, x0 = the after-battle process: [+0xc0] the wild Pokémon's object)
#define CAPTURE_AFTER_BATTLE GUEST_ADDRESS(0x700031a0e0ull)
static int capture_hook(Cpu *c, uint64_t addr) {
    extern void input_mark_capture(void);  // (runtime/hle/input.c: test scripts time the capture from here)
    input_mark_capture();
    if (!g_catch_log) return 0;
    PokeState st;
    if (poke_state(R64(c->x[0], 0xc0), &st))
        LOG("[wild] f%llu capture after the battle: status %x level %u HP %u/%u\n", (unsigned long long)renderer_game_frame(),
            st.status, st.level, st.hp, st.max_hp);
    (void)addr;
    return 0;
}

// Before each boot (runtime/main.c): the launcher's "Wild battles (experimental)" (larecomp.ini wild_battle = 1) turns the
// mode on when LARECOMP_WILDBATTLE doesn't say otherwise. The research variables (docs/DEPURACAO.md) tune it.
// While the game runs, Cerulean's sidebar (runtime/cerulean.c) switches it on and off (wildbattle_set_enabled): the hooks
// are registered the first time it is on (runtime/fnhook.c takes hooks while the game runs) and stay; off, they let the
// game be (the touch goes to the capture, no time limit is touched). A battle of ours already running ends as one.
static bool g_available;  // this build has the mode's addresses (runtime/fnhook.c), known from the first boot's configure
static bool g_boot_on;    // on when the RomFS was indexed: the battle menu's files with CATCH were made (runtime/services/fs.c)
// runtime/services/fs.c: whether the battle menu's files are made with the CATCH button (the mode is on; asked when the
// RomFS is indexed at boot), and whether one of our battles runs now (its files are served then; the game's own otherwise)
bool wildbattle_enabled(void) { return g_enabled; }
bool wildbattle_available(void) { return g_available; }
bool wildbattle_battle_running(void) { return g_active || g_catch.catching || g_hidden; }
// Whether the CATCH button can be shown in this boot: its files are made only when the RomFS is indexed (11 files of
// ~1.4 MB, kept twice), so a mode switched on later has its battles with the game's four buttons until the next boot.
bool wildbattle_catch_button_ready(void) { return g_boot_on; }
// Cerulean's "Traditional Catching Mode" (larecomp.ini traditional_catch): catching from the battle menu - a ball or a
// berry, no aiming mini-game - only with the wild battles on. L9-WILD-BATTLE-PLAN.md stages C-E build it; until then
// the CATCH button keeps upstream's way (the capture scene).
bool wildbattle_traditional_catch(void) { return g_enabled && g_settings.traditional_catch; }
// The battle again after a capture: runtime/services/fs.c serves the wild Pokémon's entrance (bin/battle/waza/sequence/
// ee330.bseq, the camera on it) one frame long, and its "A wild X appeared!" isn't shown (msgwin_hook): the battle comes
// back with the send-out alone, which runs hidden (hidden_begin). (The send-out itself, ee420.bseq, stays: cut or sped
// up, the player's Pokémon wasn't put on the field until its first move.)
bool wildbattle_quick_intro(void) { return g_active && g_catch.rebattle && !g_catch.chose; }
// (LARECOMP_WILDBATTLE_CATCH_MENU=0: the game's menu in our battles too - the padded original files, as other battles get)
bool wildbattle_menu_active(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_WILDBATTLE_CATCH_MENU") ? atoi(getenv("LARECOMP_WILDBATTLE_CATCH_MENU")) != 0 : 1;
    return g_active && on;
}

// Research (stage E4): the battle client's effect loader (f_7000a81370; Pikachu f_7000a81380:
// x0 = the client, w1 = the effect id 0..0x7d) looks the id up in a data table ("g_table", column "fileName") and loads
// bin/battle/waza/sequence/<fileName>.bseq (formatted on its stack, sp+0x30 inside it), or ee000.bseq without one.
// Logged with the mode on: which effect ids the battle plays, and their sequences - the throw needs one of its own.
#define EFFECT_LOAD GUEST_ADDRESS(0x7000a81370ull)
static int effect_load_hook(Cpu *c, uint64_t addr) {
    if (!g_enabled && !g_active) return 0;
    uint64_t lr = c->x[30], sp = c->sp, client = c->x[0];
    unsigned id = (unsigned)c->x[1];
    char *path = (char *)(uintptr_t)(sp - 0x1b0 + 0x30);
    path[0] = 0;
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    char name[96];
    snprintf(name, sizeof name, "%.95s", path);
    LOG("[wild] f%llu effect %u (client %llx, lr %llx): %s\n", (unsigned long long)renderer_game_frame(), id,
        (unsigned long long)client, (unsigned long long)lr, name[0] ? name : "(no path: cached or skipped)");
    return 1;
}

// The battle client's sequence player (research, stage E4, Pikachu 1.0.0): the send-out (f_7000a88790) builds a request
// from a path, f_7000a81ea0(x0 = "bin/battle/waza/sequence/ee420.bseq", x8 -> request: 0x34 bytes, reference-counted
// handles at +0 and +0x20 - released through [[h+0x48]+0x18] with x0 = h+0x48), then starts it with f_7000a816a0(x0 =
// the client, x1 -> request, w2 = 0). seq_play_hook keeps the client and logs every sequence started; play_sequence starts
// one of ours. LARECOMP-free: on with the mode, logged only.
#define SEQ_REQUEST GUEST_ADDRESS(0x7000a81e90ull)
#define SEQ_PLAY GUEST_ADDRESS(0x7000a81690ull)
static int seq_play_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_enabled && !g_active) return 0;
    g_client = c->x[0];
    LOG("[wild] f%llu sequence started (client %llx, request %llx, w2 %u, lr %llx)\n", (unsigned long long)renderer_game_frame(),
        (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned)c->x[2], (unsigned long long)c->x[30]);
    return 0;
}
// A wild Pokémon that faints shrinks away (the user's request): the battle's faint is the trainer battles' ee620 - the
// Pokémon taken back into a ball, with its beam, lights and sound - asked for by path through f_7000a81ea0. While the
// wild Pokémon of a battle of ours has no HP left, that request gets cr_faint.bseq (tools/cerulean_seq.py: ee620
// without the ball's records; served from cerulean/romfs). The player's own Pokémon keep the game's.
static bool g_seq_log;  // (research: setprop debug.lgpe.seqlog 1)
static int seq_request_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_active || !c->x[0]) return 0;
    static const char faint[] = "ee620.bseq";
    static char mine[] = "bin/battle/waza/sequence/cr_faint.bseq";
    const char *p = (const char *)(uintptr_t)c->x[0];
    size_t n = strnlen(p, 200);
    if (g_seq_log) LOG("[wild] f%llu sequence asked for by path (lr %llx): %.100s\n", (unsigned long long)renderer_game_frame(), (unsigned long long)c->x[30], p);
    if (n < sizeof faint - 1 || strcmp(p + n - (sizeof faint - 1), faint)) return 0;
    bool wild = g_wild_bpp && R16(g_wild_bpp, 0x7e) == 0, have = !access("cerulean/romfs/bin/battle/waza/sequence/cr_faint.bseq", R_OK);
    LOG("[wild] f%llu a faint's sequence asked for (lr %llx): %s\n", (unsigned long long)renderer_game_frame(), (unsigned long long)c->x[30],
        !wild ? "the player's Pokémon, the game's" : have ? "the wild Pokémon shrinks away" : "the wild Pokémon, but cr_faint.bseq isn't there");
    if (wild && have) c->x[0] = (uint64_t)(uintptr_t)mine;
    return 0;
}
static void seq_release(Cpu *c, uint64_t h) {
    if (!h) return;
    c->x[0] = h + 0x48;
    rt_call_running(c, R64(R64(h, 0x48), 0x18));
}
static bool play_sequence(Cpu *c, const char *path) {
    extern bool rt_game_build_full(void);
    if (!rt_game_build_full() || !g_client) return false;
    static char p[256];
    snprintf(p, sizeof p, "%s", path);
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->sp = (sp - 0x100) & ~0xfull;
    uint64_t req = c->sp + 0x40;
    memset((void *)(uintptr_t)req, 0, 0x40);
    c->x[0] = (uint64_t)(uintptr_t)p, c->x[8] = req;
    rt_call_original(c, SEQ_REQUEST);
    c->x[0] = g_client, c->x[1] = req, c->x[2] = 0;
    rt_call_original(c, SEQ_PLAY);
    seq_release(c, R64(req, 0x20));
    seq_release(c, R64(req, 0));
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
    LOG("[wild] f%llu our sequence %s started on client %llx\n", (unsigned long long)renderer_game_frame(), path, (unsigned long long)g_client);
    return true;
}

// The turn waits for the throw (Pikachu 1.0.0). The battle's steps show a line with the client's "start message"
// (f_7000a8a270: x0 = the client, w1 = the btl_std line; it clears [client+0x774], formats the line into [client+0x4d0]
// and opens the window [client+0x4a8] with f_7000aaf240) and then poll its "message done?" (f_7000a8a370: 0 while the
// window is busy, 1 once it closed it). A sequence is over when [client+0x7c] is 0 (f_7000a81520; f_7000a816a0 sets 1,
// the client's update f_7000a7d200 walks it 1 -> 2 -> 3 -> 0). So for the throw that broke: its line's window isn't
// opened (msgwin_hook keeps the call), the first poll starts our sequence, the polls answer "not done" while it plays,
// and when it has ended the kept window call is made - the line shows, and the game's own wait goes on from there.
// THROW_MAX: shown anyway after that many frames.
#define MSG_WAIT GUEST_ADDRESS(0x7000a8a360ull)
#define THROW_MAX 900
static int throw_wait_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_throw.state == THROW_NONE) return 0;
    uint64_t client = c->x[0], f = renderer_game_frame();
    if (!g_active || !g_throw.have_win) {  // (the battle ended, or the line was shown another way: nothing held)
        g_throw.state = THROW_NONE;
        return 0;
    }
    if (g_throw.state == THROW_PENDING) {
        g_client = client;
        if (play_sequence(c, g_throw.path)) {
            g_throw.state = THROW_PLAYING, g_throw.since = f;
            c->x[0] = 0;
            return 1;
        }
    } else if (R32(client, 0x7c) && f < g_throw.since + THROW_MAX) {
        c->x[0] = 0;
        return 1;
    }
    LOG("[wild] f%llu the throw's sequence %s after %llu frames: its line\n", (unsigned long long)f,
        g_throw.state == THROW_PENDING ? "didn't start" : R32(client, 0x7c) ? "still runs" : "ended",
        (unsigned long long)(g_throw.state == THROW_PLAYING ? f - g_throw.since : 0));
    g_throw.state = THROW_NONE;
    if (g_throw.no_line) return 0;  // (the game's poll: no window was opened, the step goes on)
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->x[0] = g_throw.win, c->x[1] = g_throw.str, c->x[2] = g_throw.flag;
    rt_call_original(c, MSG_WINDOW_SHOW);
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
    c->x[0] = 0;  // (not done: the window just opened)
    return 1;
}

// The ball's motions in a battle (Pikachu 1.0.0). A sequence's ball object (record 0x4e) is made with the animation set
// bin/chara/data/ob/ob0204_00_monsterball/anm/ob0204_00_ee400.gfbanmcfg (the path's request: f_7000aa2220, x0 = the
// path, from the record's handler at 0x7000aa2020), which knows one motion, to_ee400_ball - the ball opening. The capture
// scene's set in the same pack, ob0204_00_capture01.gfbanmcfg, has the throw's: absorb, close, fall, yure01-03, failure,
// success. With the battle's set our sequence's motions were unknown names: the ball lay still, half in the ground (it
// is modelled around its centre). While our throw's sequence runs, its ball gets the capture set.
#define BALL_ANMCFG GUEST_ADDRESS(0x7000aa2210ull)
static int ball_anmcfg_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_active || !c->x[0]) return 0;
    static const char battle[] = "ob0204_00_ee400.gfbanmcfg";
    static char capture[] = "bin/chara/data/ob/ob0204_00_monsterball/anm/ob0204_00_capture01.gfbanmcfg";
    const char *p = (const char *)(uintptr_t)c->x[0];
    size_t n = strnlen(p, 200);
    if (n < sizeof battle - 1 || strcmp(p + n - (sizeof battle - 1), battle)) return 0;
    bool swap = g_throw.state == THROW_PLAYING || g_ball_playing;
    LOG("[wild] f%llu the ball's animation set asked for (lr %llx): %s\n", (unsigned long long)renderer_game_frame(),
        (unsigned long long)c->x[30], swap ? "the capture scene's" : "the battle's own");
    if (swap) c->x[0] = (uint64_t)(uintptr_t)capture;
    return 0;  // (the game's function runs, with that path)
}

// Research (setprop debug.lgpe.capstates 1; Pikachu 1.0.0): the capture scene's states. Each is an object the scene
// keeps at [scene+0x760], made by one of 13 "enter state" functions (x0 = the scene) whose pointers sit together at
// main+0x1606220: logged as they are entered.
// (Eevee 1.0.0 addresses, in the order of Pikachu's 0x70007d22c0, 20e0, 21d0, 23b0, 2700, 2520, 2610, 2830, 29b0, 2aa0,
// 2be0, 2d30, 2e20)
static const uint64_t k_cap_states[] = {0x70007d2290, 0x70007d20b0, 0x70007d21a0, 0x70007d2380, 0x70007d26d0, 0x70007d24f0, 0x70007d25e0,
                                        0x70007d2800, 0x70007d2980, 0x70007d2a70, 0x70007d2bb0, 0x70007d2d00, 0x70007d2df0};
static int capstate_hook(Cpu *c, uint64_t addr) {
    LOG("[wild] f%llu capture state %llx entered (scene %llx, lr %llx, was %llx)\n", (unsigned long long)renderer_game_frame(),
        (unsigned long long)(addr & 0xfffffffull), (unsigned long long)c->x[0],
        (unsigned long long)c->x[30], (unsigned long long)(c->x[0] ? R64(c->x[0], 0x760) : 0));
    return 0;
}

// Traditional Catching Mode, the throw that held (Pikachu 1.0.0): the capture scene without its throw. The scene runs a
// generic state machine (f_70007e5b40: x0 = the machine, x1 = its owner; [+0] the state, [+4] the next one or -1, [+8]
// the last, [+0x10] frames in the state; the states' enter functions at +0x18 + 16 * state and their updates at +0xf8 +
// 16 * state, as pointers to members). The capture's updates, seen on the RP6: f_70007d20e0 the opening ("Now's your
// chance!", ~6 s), f_70007d21d0 the menu and the throw, f_70007d22c0 the judge and the shakes (~10 s), f_70007d2520 the
// result ("Gotcha!", the bonus list, the Pokédex, the nickname). The throw and its shakes were shown in the battle, so
// the opening hands over to the result after CAP_SKIP_AT frames (its fade in is asked for in its first frames).
#define SM_UPDATE GUEST_ADDRESS(0x70007e5b10ull)
// (the state pointers are read from the machine: compared with the running build's, rt_addr)
#define CAP_OPENING GUEST_ADDRESS(0x70007d20b0ull)
#define CAP_RESULT GUEST_ADDRESS(0x70007d24f0ull)
#define CAP_SKIP_AT 5  // (1: no fade in, the result unseen on black; 10: the Pokémon and its ring seen for a moment)
static int g_cap_734 = 1, g_cap_748 = 0, g_cap_skip_at = CAP_SKIP_AT;  // (research: setprop debug.lgpe.cap734 1..4, cap748 0..5, capskip 0..99)
// The result's "Technique Bonus" (Pikachu 1.0.0): f_70007ebdf0 (x0 -> the handle at [scene+0x718]) answers a byte of
// the first player's throw data ([f_70007e97b0(handle, 0) + 0x151f8] != 0), and the result gives the bonus when it is 0.
// A plain throw leaves it 1; without a throw it is 0 and every skipped capture got the bonus. In ours it answers 1.
#define CAP_TECHNIQUE GUEST_ADDRESS(0x70007ebdc0ull)
static int cap_technique_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (!g_catch.catching || !g_catch.sure || !g_catch.skipped) return 0;
    c->x[0] = 1;
    return 1;
}
static void cap_dump(const char *what, uint64_t scene) {
    char line[3 * 0xc0 + 8];
    size_t n = 0;
    for (unsigned i = 0x6a0; i < 0x760; i++) n += (size_t)snprintf(line + n, sizeof line - n, "%02x%s", R8(scene, i), (i & 3) == 3 ? " " : "");
    LOG("[wild] the capture's scene +0x6a0..+0x760 %s: %s\n", what, line);
}
static int capture_sm_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    // (research: setprop debug.lgpe.capdump 1 - no skip; the scene's throw data logged when the result begins by itself)
    static int dump = -1;
    if (dump < 0) dump = test_switch("LARECOMP_WILDBATTLE_CAPDUMP", "capdump");
    if (dump && g_catch.catching) {
        uint64_t m = c->x[0];
        uint32_t t = R32(m, 0);
        if (t <= 13 && R64(m, 0xf8 + 16 * t) == rt_addr(CAP_RESULT) && !g_catch.skipped) g_catch.skipped = true, cap_dump("at the game's own result", c->x[1]);
        return 0;
    }
    if (!g_catch.catching || !g_catch.sure || g_catch.skipped) return 0;
    uint64_t sm = c->x[0];
#ifdef __ANDROID__
    {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.lgpe.cap734", v);
        if (v[0] >= '1' && v[0] <= '4') g_cap_734 = v[0] - '0';
        v[0] = 0, __system_property_get("debug.lgpe.cap748", v);
        if (v[0] >= '0' && v[0] <= '5') g_cap_748 = v[0] - '0';
        v[0] = 0, __system_property_get("debug.lgpe.capskip", v);
        if (v[0]) g_cap_skip_at = atoi(v);
    }
#endif
    uint32_t st = R32(sm, 0);
    if (st > 13 || R64(sm, 0xf8 + 16 * st) != rt_addr(CAP_OPENING) || R32(sm, 4) != 0xffffffffu || R32(sm, 0x10) < (uint32_t)g_cap_skip_at) return 0;
    for (uint32_t i = 0; i <= 13; i++)
        if (R64(sm, 0xf8 + 16 * i) == rt_addr(CAP_RESULT)) {
            // The result reads what the throw left in the scene, and asserts two of them: [+0x748] below 6 (an index into a
            // table of main +0xf85000; -1 without a throw: the game stopped there) and [+0x734] in 1..4 (1 a plain throw,
            // 4 gave "Excellent Throw"). Set as a first, plain throw from the handheld leaves them (compared on the RP6,
            // 2026-11-17, cap_dump): byte +0x731 = 1 ("First Throw"), +0x734 = 1, +0x748 = 0, +0x750 = 0xe and +0x75c = 1
            // (as the plain throw's; the "Technique Bonus" is cap_technique_hook's). The two objects at +0x738 / +0x740 stay null.
            uint64_t scene = c->x[1];
            cap_dump("at the skip", scene);
            R8(scene, 0x731) = g_catch.balls <= 1;
            if (R32(scene, 0x734) - 1 >= 4) R32(scene, 0x734) = (uint32_t)g_cap_734;
            if (R32(scene, 0x748) >= 6) R32(scene, 0x748) = (uint32_t)g_cap_748;
            R32(scene, 0x750) = 0xe;
            R32(scene, 0x75c) = 1;
            // The berry the Pokémon ate is kept by its capture object (f_7000800110([scene+0x710]) -> W: [W+0xac] the
            // berry's family - 0 Razz, 1 Nanab, 2 Pinap, -1 none - and [W+0xb0] its grade, 1 plain, 2 Silver, 3 Golden;
            // [W+0x1d8 + 4 * grade] the Razz family's catch multipliers). The result reads the pair (f_70007fa760) and a
            // Pinap family's grade goes to its rewards (f_70007dfe70): the berry fed in the battle is written there.
            if (R64(scene, 0x710)) {
                uint64_t save[32], lr = c->x[30], sp = c->sp;
                memcpy(save, c->x, sizeof save);
                c->sp = (sp - 0x40) & ~0xfull;
                c->x[0] = R64(scene, 0x710), c->x[1] = c->sp + 0x10;
                rt_call_original(c, GUEST_ADDRESS(0x70008000e0ull));  // (Pikachu 0x7000800110)
                uint64_t w = c->x[0];
                memcpy(c->x, save, sizeof save);
                c->x[30] = lr, c->sp = sp;
                if (w) nickname_set(c, w);
                if (w) {
                    int grade = g_berry == 168 ? 1 : g_berry == 865 ? 2 : g_berry == 866 ? 3 : 0;
                    LOG("[wild] the capture's Pokémon: berry family %d grade %d, Razz multipliers %.2f %.2f %.2f %.2f%s\n", (int)R32(w, 0xac),
                        (int)R32(w, 0xb0), *(volatile float *)(uintptr_t)(w + 0x1d8), *(volatile float *)(uintptr_t)(w + 0x1dc),
                        *(volatile float *)(uintptr_t)(w + 0x1e0), *(volatile float *)(uintptr_t)(w + 0x1e4), grade ? ": the battle's Pinap berry set" : "");
                    if (grade) R32(w, 0xac) = 2, R32(w, 0xb0) = (uint32_t)grade;
                }
            }
            R32(sm, 4) = i;
            g_catch.skipped = true;
            g_catch.caught = true;  // (judge_hook's part: without it the capture's end started the battle again)
            LOG("[wild] f%llu the capture: from its opening (state %u) to its result (state %u), the throw was the battle's\n",
                (unsigned long long)renderer_game_frame(), st, i);
            break;
        }
    return 0;
}

// Stage C research (Pikachu 1.0.0; setprop debug.lgpe.catchbag 1): the battle's Bag screen. Its two lists are made by
// f_7000ac11f0 from the bag's 7 pockets with f_7000d2d870 (w0 = the list 0 / 1, w1 = the item) -> whether the item's
// byte in bin/pokelib/item/battle_pocket.dat has the list's bit (1 medicine, 2 battle items). With the switch on the
// lists are the balls and the catch berries. f_700075ee30 makes a bag screen (w1: 0 field, 1 battle, 2 capture, 3 shop).
#define BATTLE_POCKET GUEST_ADDRESS(0x7000d2d860ull)
#define BAG_FRAME_NEW GUEST_ADDRESS(0x700075ee90ull)
#define BAG_LISTS GUEST_ADDRESS(0x7000ac11e0ull)
static int g_catchbag = -1;            // (research: the catch items in every Bag screen of our battles)
static int battle_pocket_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    if (g_catchbag < 0) g_catchbag = test_switch("LARECOMP_WILDBATTLE_CATCHBAG", "catchbag");
    if (!g_active || (!g_catch_bag && !g_catchbag)) return 0;
    uint32_t list = (uint32_t)c->x[0], item = (uint32_t)c->x[1];
    // (the screen's "use" asks too - f_700076bbxx, its calls return to 0x700076bccc / bcf0 (Pikachu 0x700076bc6c / bc90): an item of either list is
    // used on a party Pokémon, "Which Pokémon will you use it on?"; any other goes straight to the battle. A ball or a
    // berry isn't used on one of ours.)
    if (c->x[30] == rt_addr(GUEST_ADDRESS(0x700076bcccull)) || c->x[30] == rt_addr(GUEST_ADDRESS(0x700076bcf0ull))) {
        c->x[0] = 0;
        return 1;
    }
    bool ball = item == 1 || item == 2 || item == 3 || item == 4 || item == 12;
    bool berry = item == 164 || item == 861 || item == 862 || item == 168 || item == 865 || item == 866;  // (Razz and Pinap, their Silver and Golden)
    c->x[0] = list == 0 ? ball : list == 1 ? berry : 0;
    return 1;
}
static uint32_t g_berries[6][2];  // the berry list as the screen last had it: {item, entry}
static void berry_snapshot(uint32_t out[6][2]) {  // (both of the screen's lists are one array: [out+8], its length at +0x10)
    memset(out, 0, 6 * sizeof *out);
    uint64_t list = g_bag_out ? R64(g_bag_out, 8) : 0;
    uint32_t n = g_bag_out ? R32(g_bag_out, 0x10) & 0xfff : 0, k = 0;
    for (uint32_t i = 0; list && i < n && i < 36 && k < 6; i++) {
        uint32_t item = R32(list, 4 * i) & 0x7fff;
        if (item == 164 || item == 168 || item == 861 || item == 862 || item == 865 || item == 866) out[k][0] = item, out[k][1] = R32(list, 4 * i), k++;
    }
}
static int bag_lists_hook(Cpu *c, uint64_t addr) {
    if (!g_active) return 0;
    uint64_t lr = c->x[30], sp = c->sp;
    g_bag_ui = c->x[0], g_bag_out = c->x[1];
    rt_call_original(c, addr);
    c->x[30] = lr, c->sp = sp;
    berry_snapshot(g_berries);
    LOG("[wild] f%llu the Bag screen's lists are made (%s): %u + %u item(s), berries %x %x %x\n", (unsigned long long)renderer_game_frame(),
        g_catch_bag ? "the catch items" : "the game's", R32(g_bag_out, 0x10) & 0xfff, 0,
        g_berries[0][1], g_berries[1][1], g_berries[2][1]);
    return 1;
}
// A berry was used: the one whose entry in the list changed
static void berry_fed(Cpu *c) {
    uint32_t was[6][2], now[6][2];
    memcpy(was, g_berries, sizeof was);
    if (!g_bag_ui || !g_bag_out) return;
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->x[0] = g_bag_ui, c->x[1] = g_bag_out;
    rt_call_original(c, BAG_LISTS);
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
    berry_snapshot(now);
    for (int i = 0; i < 6; i++) {
        if (!was[i][0]) continue;
        bool same = false;
        for (int k = 0; k < 6; k++) same |= now[k][1] == was[i][1];
        if (!same) g_berry = was[i][0];
    }
    memcpy(g_berries, now, sizeof now);
    LOG("[wild] f%llu a berry was fed: item %u (catch rate x %.1f until a ball breaks)\n", (unsigned long long)renderer_game_frame(), g_berry, berry_factor());
}
// The lists made again for the screen about to open: true when they are as asked
static bool catch_bag_open(Cpu *c, bool on) {
    if (on == g_catch_bag) return true;
    g_catch_bag = on;
    if (!g_bag_ui || !g_bag_out) return true;  // (the lists are made when the screen opens, after the menu's choice)
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->x[0] = g_bag_ui, c->x[1] = g_bag_out;
    rt_call_original(c, BAG_LISTS);
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
    return true;
}
// The engine's ball (Pikachu 1.0.0). A ball used from the Bag screen is the battle's own item action: the server takes
// it from the bag, makes the mainline shake checks and sends the client a "ball thrown" act, played by f_7000a61ed0
// (x0 = the client, x1 -> its step, x2 -> {u32 position, shake checks passed, caught, ?, critical, the ball's item}):
// step 0 asks the view for the throw's effect (nothing is seen: the battle has no such sequence), then "Gotcha! X was
// caught!" (btl_std line 74, after the jingle) or lines 70..73 "Oh no! The Pokémon broke free!" .. "Gah! It was so
// close, too!". Our throw's sequence plays before step 0 is let through. Caught: the battle ends with result 5, which
// goes to the capture's result (battle_event_hook, capture_sm_hook).
#define BALL_ACT GUEST_ADDRESS(0x7000a61ec0ull)

// A nickname for the caught Pokemon (Pikachu 1.0.0). The game never offers one after a catch - no message file has the
// question; a name is changed from the party's menu ("Change name"), which shows the system's keyboard
// (f_7000123570) and calls f_7000727e00(x0 = the Pokemon's parameters, x1 = a string buffer: u16 *text at +0x58,
// length at +0x7a): the text into the Pokemon's data through its accessor [+0x98] (f_7000735180), the "has a
// nickname" flag (f_7000734510), which it takes back if the text is the species' own name. Here the question is asked
// in the battle, with the battle's own message window and Yes / No, when "Gotcha!" has closed and the ball still lies
// there (nickname_prompt, below); "Yes" shows the port's keyboard (runtime/ui/menu.mm menu_keyboard_ask). The name is
// given to the capture's own Pokemon - its parameters are [W+0x80], W the capture object (capture_sm_hook), of the
// party's class (vtable main +0x159c808) - before the capture's result registers it, so the result, the party and the
// Box have it.
#define SET_NICKNAME GUEST_ADDRESS(0x7000727e60ull)
#define POKE_PARAM_VTABLE GUEST_ADDRESS(0x700159c808ull)  // (data: the same in both 1.0.0 builds)
static const struct { const char *lang; const char16_t *ask; const char *title; } k_nick_text[] = {
    {"en", u"Give a nickname to the caught Pokémon?", "Nickname"},
    {"es", u"¿Quieres ponerle un mote\nal Pokémon atrapado?", "Mote"},
    {"fr", u"Donner un surnom au Pokémon capturé ?", "Surnom"},
    {"de", u"Möchtest du dem gefangenen Pokémon\neinen Spitznamen geben?", "Spitzname"},
    {"it", u"Vuoi dare un soprannome\nal Pokémon catturato?", "Soprannome"},
    {"ja", u"つかまえた ポケモンに\nニックネームを つけますか？", "ニックネーム"},
    {"ko", u"잡은 포켓몬에게\n닉네임을 붙이겠습니까?", "닉네임"},
    {"zh-CN", u"要给捉到的宝可梦取昵称吗？", "昵称"},
    {"zh-TW", u"要給捉到的寶可夢取暱稱嗎？", "暱稱"},
};
static size_t nick_lang(void) {
    const char *l = text_language();
    size_t best = 0;
    for (size_t i = 0; i < sizeof k_nick_text / sizeof *k_nick_text; i++)
        if (!strncmp(l, k_nick_text[i].lang, strlen(k_nick_text[i].lang))) best = i;
    return best;
}
static const char16_t *nick_question(void) { return k_nick_text[nick_lang()].ask; }
static uint16_t g_nick[16];  // the name asked for in the battle, UTF-16 (12 characters at most, as the game's own)
static void nickname_ask(void) {
    extern int menu_keyboard_ask(const char *title, const char *no_label, const char *initial, int max_len, char *out, int cap);
    memset(g_nick, 0, sizeof g_nick);
    char text[96] = "";
    if (!menu_keyboard_ask(k_nick_text[nick_lang()].title, NULL, "", 12, text, sizeof text)) text[0] = 0;
    size_t k = 0;
    for (const unsigned char *s = (const unsigned char *)text; *s && k < 12;) {
        uint32_t cp = *s++;
        int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
        if (more) cp &= 0x3F >> more;
        while (more-- && (*s & 0xC0) == 0x80) cp = (cp << 6) | (*s++ & 0x3F);
        if (cp >= 0x20 && cp < 0x10000 && (cp < 0xD800 || cp > 0xDFFF)) g_nick[k++] = (uint16_t)cp;  // (the game's font: the BMP)
    }
    while (k && g_nick[k - 1] == ' ') g_nick[--k] = 0;
    LOG("[wild] f%llu a nickname for the caught Pokémon: %s (%u character(s))\n", (unsigned long long)renderer_game_frame(),
        k ? "asked for" : "none", (unsigned)k);
}
static void nickname_set(Cpu *c, uint64_t w) {
    if (!g_nick[0]) return;
    uint64_t pp = R64(w, 0x80);
    size_t n = 0;
    while (g_nick[n]) n++;
    if (!pp || (pp >> 32) < 0x20 || R64(pp, 0) != POKE_PARAM_VTABLE || !R64(pp, 0x98)) {
        LOG("[wild] the capture's Pokémon isn't where it was (%llx): no nickname\n", (unsigned long long)pp);
        memset(g_nick, 0, sizeof g_nick);
        return;
    }
    static uint8_t buf[0x80] __attribute__((aligned(16)));
    static uint16_t text[16];
    memset(buf, 0, sizeof buf);
    memcpy(text, g_nick, sizeof text);
    *(uint64_t *)(buf + 0x58) = (uint64_t)(uintptr_t)text;
    *(uint16_t *)(buf + 0x78) = 13, *(uint16_t *)(buf + 0x7a) = (uint16_t)n, buf[0x7c] = 1;
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->sp = (sp - 0x40) & ~0xfull;
    c->x[0] = pp, c->x[1] = (uint64_t)(uintptr_t)buf;
    rt_call_original(c, SET_NICKNAME);
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
    LOG("[wild] the caught Pokémon's nickname is set (%u character(s))\n", (unsigned)n);
    memset(g_nick, 0, sizeof g_nick);
}
#define CATCH_TAIL 420  // (tools/cerulean_seq.py TAIL: cr_catch keeps the caught ball this long after its click)
// The caught ball lies there under the game's own step (the jingle, "Gotcha! X was caught!", about 270 frames): the
// sequence's tail plays on while the step runs. It has to be over before the step is: a battle that ends with a
// sequence still playing waits for its memory pool for ever (seen on the RP6, 2026-11-17: with a long tail, and with one
// that ended 30 frames into the battle's fade-out - sequences stop once the battle ends), and a sequence can't be cut
// short (its objects, 0x4e, live their own frames whatever its frame is set to). So that the ball doesn't vanish from a
// lit field, the screen is faded out here when the sequence has CATCH_TAIL_FADE frames left - the game's own call, as
// the battle's end makes it 50 frames after the step: f_700011ee50(the manager, 0, type 1, -> 0 0 0 0, -> 0 0 0 255, 2)
// - and the step is held until the sequence is over. The battle's own fade-out then finds the screen dark.
// The client's sequence player is [client+0x3e0], the sequence it plays [player+0x10] (0 once over: f_7000aa0f20), its
// frame [that+0x180] (f_7000aa0f30) and its length [that+0x184] (its frame's update: f_7000210640).
#define CATCH_TAIL_FADE 12  // (the fade-out is dark in about 8 frames)
static uint32_t g_tail_frames;  // cr_catch's length while its tail plays, 0 otherwise
static bool catch_tail_left(uint32_t *left) {
    if (!g_tail_frames || !g_client || !R32(g_client, 0x7c)) return false;
    uint64_t player = R64(g_client, 0x3e0), seq = player ? R64(player, 0x10) : 0;
    if (!seq || R32(seq, 0x184) != g_tail_frames) return false;
    *left = R32(seq, 0x180) < g_tail_frames ? g_tail_frames - R32(seq, 0x180) : 0;
    return true;
}
static void catch_fade_out(Cpu *c) {
    uint64_t save[32], lr = c->x[30], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    c->sp = (sp - 0x100) & ~0xfull;
    float *from = (float *)(uintptr_t)(c->sp + 0x40), *to = (float *)(uintptr_t)(c->sp + 0x50);
    from[0] = from[1] = from[2] = from[3] = 0, to[0] = to[1] = to[2] = 0, to[3] = 255;
    c->x[0] = R64(R64(GOT_FADE, 0), 0);
    c->x[1] = 0, c->x[2] = 1, c->x[3] = c->sp + 0x40, c->x[4] = c->sp + 0x50, c->x[5] = 2;
    rt_call_original(c, FADE_OUT_FN);
    memcpy(c->x, save, sizeof save);
    c->x[30] = lr, c->sp = sp;
    g_catch_dark = true;
}
// The question, with the battle's own windows - as the client asks "Would you like to give up on this battle and quit
// now?" (btl_std line 87) in f_7000a5b870: the line's parameters are made at [client+0x3cc] (f_7000a6f010(it, 1 = the
// file, the line), f_7000a6f060(it, 0)) and given to the view [client+0x280]: vtable +0x1b0 shows the line, +0x1f0
// says when it is all there, +0x3f8 (view, 1 = B answers No, 0) shows Yes / No, +0x400 (view, -> u32) says when it is
// answered (0 = Yes), +0x1f8 closes the line. The line's text is ours (msg_hook, g_nick_line).
// The caught ball lies there while the question comes up and goes in a burst of stars a moment later (cr_catch's tail,
// tools/cerulean_seq.py GONE); the step is done when the sequence is over, as before. The sequence can be neither held
// nor ended early for a question that takes as long as the player likes (RP6, 2026-11-17): with its frame's update
// (f_7000210640, x0 = the sequence: it runs the records whose frame has come and counts [+0x180] up to [+0x184]) not
// run, or its frame put back before each one, the ball stayed but the battle's windows stood still with it - the line
// never came up, or Yes / No took no input; and its seek to the end (f_70002109b0(it, -1, 0)) under a faded screen
// left it playing, so the battle's end hung on its memory pool.
// One frame of the question; true when it is over (answered, the name asked for if "Yes").
static bool nickname_prompt(Cpu *c, uint64_t client) {
    extern bool rt_game_build_full(void);
    static int step;
    static uint64_t since;
    static uint32_t answer;
    uint64_t f = renderer_game_frame(), view = R64(client, 0x280), vt = view ? R64(view, 0) : 0;
    if (!rt_game_build_full() || !wildbattle_traditional_catch() || !vt || (!step && test_switch("LARECOMP_WILDBATTLE_NONICK", "nonick"))) {
        step = 0;
        return true;
    }
    if (step && f > since + 36000) step = 0;  // (a question left behind by a battle that ended some other way)
    if (step == 0) {
        memset(g_nick, 0, sizeof g_nick);
        g_nick_line = true, since = f;
        call3(c, rt_addr(GUEST_ADDRESS(0x7000a6f000ull)), client + 0x3cc, 1, 87);  // (Pikachu 0x7000a6f010, a6f060)
        call3(c, rt_addr(GUEST_ADDRESS(0x7000a6f050ull)), client + 0x3cc, 0, 0);
        call3(c, R64(vt, 0x1b0), view, client + 0x3cc, 0);
        R8(client, 0x273) = 1;  // (as the client does with its own lines)
        step = 1;
        return false;
    }
    if (step == 1) {
        if (!(call3(c, R64(vt, 0x1f0), view, 0, 0) & 1)) return false;
        g_nick_line = false;
        call3(c, R64(vt, 0x3f8), view, 1, 0);
        step = 2;
        return false;
    }
    answer = 1;
    if (!(call3(c, R64(vt, 0x400), view, (uint64_t)(uintptr_t)&answer, 0) & 1)) return false;
    call3(c, R64(vt, 0x1f8), view, 0, 0);
    LOG("[wild] f%llu a nickname for the caught Pokémon? %s (asked for %llu frames)\n", (unsigned long long)f, answer ? "No" : "Yes",
        (unsigned long long)(f - since));
    if (!answer) nickname_ask();
    step = 0;
    return true;
}
static int ball_act_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    static int phase, tail;
    static bool faded;
    uint32_t left = 0;
    static uint64_t since, mark, held;
    if (!g_active || !c->x[1] || !c->x[2]) return 0;
    uint64_t f = renderer_game_frame();
    if (tail == 1) {  // (the game's step under the caught ball's tail)
        uint64_t lr = c->x[30], sp = c->sp, client = c->x[0];
        rt_call_original(c, addr);
        c->x[30] = lr, c->sp = sp;
        if (!(c->x[0] & 1)) return 1;
        c->x[0] = client;
        tail = 3;
    }
    if (tail == 3) {  // (the line is closed, the ball lies there: the nickname's question)
        if (!nickname_prompt(c, c->x[0])) {
            c->x[0] = 0;
            return 1;
        }
        tail = 2, held = f, faded = false;
    }
    if (tail == 2) {
        if (catch_tail_left(&left) && f < held + CATCH_TAIL) {
            // (off since 2026-11-20: the tail ends in the ball's burst of stars, which reads well on the lit field, and
            // the fade made the black before the result 2.4 s instead of 1.4 when the question was skipped or answered
            // at once. LARECOMP_WILDBATTLE_TAILFADE / debug.lgpe.tailfade 1: as before)
            if (!faded && left <= CATCH_TAIL_FADE && test_switch("LARECOMP_WILDBATTLE_TAILFADE", "tailfade")) {
                faded = true;
                LOG("[wild] f%llu the caught ball's sequence has %u frames left: the screen fades out\n", (unsigned long long)f, left);
                catch_fade_out(c);
            }
            c->x[0] = 0;
            return 1;
        }
        LOG("[wild] f%llu the catch's step is done (held %llu frames for the caught ball's sequence%s)\n", (unsigned long long)f,
            (unsigned long long)(f - held), g_client && R32(g_client, 0x7c) ? "" : ", which is over");
        tail = 0, phase = 0, g_tail_frames = 0;
        c->x[0] = 1;
        return 1;
    }
    if (R32(c->x[1], 0) != 0) {
        phase = 0;
        return 0;
    }
    if (phase == 0) {
        uint32_t shakes = R32(c->x[2], 4), caught = R32(c->x[2], 8), item = R32(c->x[2], 0x14);
        char name[32], path[96], host[160];
        snprintf(name, sizeof name, caught ? "cr_catch" : "cr_throw_%u", shakes > 3 ? 3 : shakes);
        snprintf(path, sizeof path, "bin/battle/waza/sequence/%s.bseq", name);
        snprintf(host, sizeof host, "cerulean/romfs/%s", path);
        g_catch.balls++;
        if (caught) g_catch.requested = g_catch.sure = true;
        else g_berry = 0;  // (as in the capture: the berry lasts until the Pokémon breaks out)
        LOG("[wild] f%llu the engine's ball (item %u): %u shake check(s) passed%s\n", (unsigned long long)f, item, shakes, caught ? ", caught" : "");
        phase = 2;
        g_ball_playing = true;
        // The thrown ball's own model and light. A sequence's ball object (record 0x4e, f_7000aa1e30) takes its pack and
        // model from the ball number at [C+0x9d4 + 4 x the record's first word], C the sequences' client (g_client: the object
        // f_7000a816a0 plays on, made by f_7000a77ce0 with 4 there - not this act's x0) (f_7000a7fc70 / f_7000a7fb60:
        // 1 Master, 2 Ultra, 3 Great, 5 Safari, 12 Premier, 16 Cherish, anything else the Poke Ball - the item's own
        // numbers) and its motions from the Poke Ball's pack, whichever ball it is (the other packs hold a model and
        // textures only); the ball-out light of a sequence (eb004_ballout by name) is swapped the same way
        // (f_7000a7fa48: eb001 / 002 / 003 / 012...). The client writes that number before each send-out (the
        // Pokemon's ball, f_7000724cc0); for our throw it is the item used. Ours ask for slot 0.
        {
            uint32_t ball = item;
#ifdef __ANDROID__
            char v[92] = "";  // (test runs: setprop debug.lgpe.wildball 1 / 2 / 3 / 12 shows that ball whatever was thrown)
            __system_property_get("debug.lgpe.wildball", v);
            if (atoi(v) > 0) ball = (uint32_t)atoi(v);
#endif
            if (ball >= 1 && ball <= 16 && g_client) {
                LOG("[wild] f%llu the thrown ball's model: %u (the client had %u)\n", (unsigned long long)f, ball, R32(g_client, 0x9d4));
                R32(g_client, 0x9d4) = ball;
            }
        }
        // (a catch: the game's step - the jingle, "Gotcha!", the battle's end - goes on under the sequence's tail, so
        // the ball lies there until the screen fades instead of vanishing before the line; the battle's end takes the
        // sequence down)
        mark = 900, g_tail_frames = 0, tail = 0;
        if (caught) {
            FILE *fp = fopen(host, "rb");
            uint32_t head[4] = {0};
            if (fp) {
                if (fread(head, 4, 4, fp) == 4 && head[3] > CATCH_TAIL) mark = head[3] - CATCH_TAIL, g_tail_frames = head[3];
                fclose(fp);
            }
        }
        if (!access(host, R_OK) && play_sequence(c, path)) {
            phase = 1, since = f;
            c->x[0] = 0;
            return 1;
        }
        g_ball_playing = false;
        return 0;
    }
    if (phase == 1) {
        if (g_client && R32(g_client, 0x7c) && f < since + mark) {
            c->x[0] = 0;
            return 1;
        }
        LOG("[wild] f%llu the throw's sequence %s after %llu frames\n", (unsigned long long)f,
            g_client && R32(g_client, 0x7c) ? "goes on under the game's step" : "ended", (unsigned long long)(f - since));
        phase = 2, g_ball_playing = false;
        if (g_tail_frames && g_client && R32(g_client, 0x7c)) tail = 1;
        else g_tail_frames = 0;
    }
    return 0;
}
static int bag_frame_hook(Cpu *c, uint64_t addr) {
    (void)addr;
    LOG("[wild] f%llu a bag screen is made: kind %u (lr %llx)\n", (unsigned long long)renderer_game_frame(), (unsigned)c->x[1],
        (unsigned long long)c->x[30]);
    return 0;
}

static void hook_all(void);

void wildbattle_configure(void) {
    extern void settings_load(void);
    settings_load();  // (read once; without the launcher it would come later, in boot)
    const char *e = getenv("LARECOMP_WILDBATTLE");
    bool on = e && *e ? atoi(e) != 0 : g_settings.wild_battle;
    g_available = rt_addr(ENCOUNTER_TRIGGER) != 0;
    if (!g_available) on = false;  // (a build runtime/fnhook.c doesn't know: these functions are elsewhere)
    g_boot_on = on;
    if (g_available) {  // (the starter's send-out guard: every battle, with or without the mode)
        rt_register_fnhook(BATTLE_IS_STARTER, battle_starter_hook);
        rt_register_fnhook(BATTLE_MODEL_POKE, battle_model_hook);
        rt_register_fnhook(WORLD_TICK, field_hook);  // (the ride look; and the mode's own work after its battles)
    }
    if (on) hook_all();
    g_enabled = on;
    LOG("[wild] %s at boot; catching: %s\n", on ? "on" : g_available ? "off" : "unavailable in this build",
        g_settings.traditional_catch ? "from the battle menu (traditional)" : "the capture scene");
}

// Cerulean's switch (runtime/cerulean.c, any thread). Before the first boot's configure nothing is known about the build:
// the setting alone is kept (the caller saved it), and configure applies it.
void wildbattle_set_enabled(bool on) {
    if (!g_available) return;
    if (on) hook_all();
    g_enabled = on;
    LOG("[wild] f%llu switched %s (Cerulean)%s\n", (unsigned long long)renderer_game_frame(), on ? "on" : "off",
        on && !g_boot_on ? ": the CATCH button from the next boot" : g_active ? ": the battle running ends as one of ours" : "");
}

static void hook_all(void) {
    static int hooked;
    if (__atomic_exchange_n(&hooked, 1, __ATOMIC_ACQ_REL)) return;
    g_max = 1 << 30;  // every touch (the test runs set LARECOMP_WILDBATTLE_MAX)
    if (getenv("LARECOMP_WILDBATTLE_SPECIES")) { g_species = atoi(getenv("LARECOMP_WILDBATTLE_SPECIES")); g_explicit = true; }
    if (getenv("LARECOMP_WILDBATTLE_LEVEL")) g_level = atoi(getenv("LARECOMP_WILDBATTLE_LEVEL"));
    if (getenv("LARECOMP_WILDBATTLE_MAX")) g_max = atoi(getenv("LARECOMP_WILDBATTLE_MAX"));
    if (getenv("LARECOMP_WILDBATTLE_A6")) g_a6 = atoi(getenv("LARECOMP_WILDBATTLE_A6"));
    if (getenv("LARECOMP_WILDBATTLE_MOVES")) {
        g_moves_given = true;
        char buf[64];
        snprintf(buf, sizeof buf, "%s", getenv("LARECOMP_WILDBATTLE_MOVES"));
        int n = 0;
        for (char *t = strtok(buf, ","); t && n < 4; t = strtok(NULL, ",")) g_moves[n++] = atoi(t);
        for (; n < 4; n++) g_moves[n] = 0;
    }
    if (getenv("LARECOMP_WILDBATTLE_FADEIN")) g_fadein_on = atoi(getenv("LARECOMP_WILDBATTLE_FADEIN")) != 0;
    if (getenv("LARECOMP_WILDBATTLE_FADE_TYPE")) { g_fade_type = atoi(getenv("LARECOMP_WILDBATTLE_FADE_TYPE")); g_fade_seen = 1; }
    if (getenv("LARECOMP_WILDBATTLE_FADE_DELAY")) g_fadein_delay = atoi(getenv("LARECOMP_WILDBATTLE_FADE_DELAY"));
    if (getenv("LARECOMP_WILDBATTLE_FADE_FRAMES")) g_fadein_frames = atoi(getenv("LARECOMP_WILDBATTLE_FADE_FRAMES"));
    if (getenv("LARECOMP_WILDBATTLE_CAPFADE")) g_capfade_type = atoi(getenv("LARECOMP_WILDBATTLE_CAPFADE"));
    if (getenv("LARECOMP_WILDBATTLE_CAPFADE_FRAMES")) g_capfade_frames = atoi(getenv("LARECOMP_WILDBATTLE_CAPFADE_FRAMES"));
    if (getenv("LARECOMP_WILDBATTLE_FADE")) g_wild_fade = atoi(getenv("LARECOMP_WILDBATTLE_FADE"));
    g_wild_fade_green = getenv("LARECOMP_WILDBATTLE_FADE_GREEN") != NULL;
    if (getenv("LARECOMP_WILDBATTLE_USECFG")) g_usecfg = atoi(getenv("LARECOMP_WILDBATTLE_USECFG")) != 0;
    rt_register_fnhook(ENCOUNTER_TRIGGER, trigger_hook);
    rt_register_fnhook(CLASS_A_DTOR0, dtor_hook);
    rt_register_fnhook(CLASS_A_DTOR1, dtor_hook);
    rt_register_fnhook(FADE_IN_FN, fade_log_hook);
    rt_register_fnhook(FADE_OUT_FN, fade_log_hook);
    rt_register_fnhook(STATIC_CTOR, ctor_hook);
    rt_register_fnhook(TABLE_LOOKUP, lookup_hook);
    rt_register_fnhook(CONFIG_FROM_RECORD, config_hook);  // (the touched Pokémon's shininess and size, and LARECOMP_WILDBATTLE_USECFG)
    g_test_shiny = test_switch("LARECOMP_WILDBATTLE_SHINY", "wildshiny");
    {
        const char *v = test_value("LARECOMP_WILDBATTLE_SIZE", "wildsize");
        if (v && *v) g_test_size = atoi(v) < 0 ? -1 : atoi(v) > 255 ? 255 : atoi(v);
    }
    if (g_usecfg || g_test_shiny || g_test_size >= 0) rt_register_fnhook(CONFIG_BUILD, build_hook);
    if (g_test_shiny || g_test_size >= 0)
        LOG("[wild] test: wild Pokémon built from now on: shiny %s, size scalars %d (-1 = the game's)\n", g_test_shiny ? "forced" : "the game's", g_test_size);
    rt_register_fnhook(WILD_BUILDER, logpoke_hook);
#ifdef _WIN32
    if (getenv("LARECOMP_WILDBATTLE_HPSCAN")) {
        g_scan_max_hp = getenv("LARECOMP_WILDBATTLE_HPSCAN_HP") ? (unsigned)atoi(getenv("LARECOMP_WILDBATTLE_HPSCAN_HP")) : 15;
        CreateThread(NULL, 0, hpscan_thread, NULL, 0, NULL);
    }
#endif
    g_hp_log = getenv("LARECOMP_WILDBATTLE_HPLOG") != NULL;
    g_catch_log = getenv("LARECOMP_WILDBATTLE_CATCHLOG") != NULL;
    g_state_log = test_switch("LARECOMP_WILDBATTLE_STATE_LOG", "wildstate");
    g_seq_log = test_switch("LARECOMP_WILDBATTLE_SEQ_LOG", "seqlog");
    rt_register_fnhook(BPP_REFLECT, reflect_hook);
    rt_register_fnhook(BPP_SETUP, setup_hook);
    rt_register_fnhook(PERSONAL_PARAM, personal_hook);
    rt_register_fnhook(BATTLE_EVENT_UPDATE, battle_event_hook);
    rt_register_fnhook(STATIC_SETUP, setup_limit_hook);
    rt_register_fnhook(EXP_ENABLED, exp_hook);
    rt_register_fnhook(CATCH_VALUE, catch_value_hook);
    rt_register_fnhook(CAN_ESCAPE, escape_hook);
    rt_register_fnhook(ESCAPE_ROLL, escape_roll_hook);
    rt_register_fnhook(MSG_WINDOW_SHOW, msgwin_hook);
    rt_register_fnhook(AFTER_BATTLE, after_battle_hook);
    rt_register_fnhook(MODEL_JOINT, model_joint_hook);
    rt_register_fnhook(BGM_EVENT, bgm_hook);
    rt_register_fnhook(RUN_ASK, run_ask_hook);
    rt_register_fnhook(CMD_DECIDE, decide_hook);
    rt_register_fnhook(CMD_VIEWS, views_hook);
    rt_register_fnhook(BUTTON_INVOKE, invoke_hook);
    rt_register_fnhook(CAPTURE_JUDGE, judge_hook);
    rt_register_fnhook(NO_BALLS_LEFT, noballs_hook);
    g_msg_log = getenv("LARECOMP_WILDBATTLE_MSGLOG") != NULL;
    rt_register_fnhook(MSG_DECRYPT, msg_hook);
    if (g_msg_log) rt_register_fnhook(MSG_LOAD, msgload_hook);
    if (g_state_log) rt_register_fnhook(STATIC_UPDATE, battle_event_hook);
    rt_register_fnhook(CAPTURE_AFTER_BATTLE, capture_hook);
    {   // (catching in the battle: the throw's sequences, the capture skip, the catch Bag, the engine's ball - the hooks
        // first written for Pikachu 1.0.0, both 1.0.0 builds since 2026-11-27)
        extern bool rt_game_build_full(void);
        if (rt_game_build_full() && !test_switch("LARECOMP_WILDBATTLE_NOCAPSKIP", "nocapskip")) rt_register_fnhook(SM_UPDATE, capture_sm_hook), rt_register_fnhook(CAP_TECHNIQUE, cap_technique_hook);
        if (rt_game_build_full() && test_switch("LARECOMP_WILDBATTLE_CAPSTATES", "capstates"))
            for (size_t i = 0; i < sizeof k_cap_states / sizeof *k_cap_states; i++) rt_register_fnhook(GUEST_ADDRESS(k_cap_states[i]), capstate_hook);
        if (rt_game_build_full()) rt_register_fnhook(EFFECT_LOAD, effect_load_hook), rt_register_fnhook(SEQ_PLAY, seq_play_hook), rt_register_fnhook(SEQ_REQUEST, seq_request_hook), rt_register_fnhook(MSG_WAIT, throw_wait_hook), rt_register_fnhook(BALL_ANMCFG, ball_anmcfg_hook);
        if (rt_game_build_full()) rt_register_fnhook(BATTLE_POCKET, battle_pocket_hook), rt_register_fnhook(BAG_FRAME_NEW, bag_frame_hook), rt_register_fnhook(BAG_LISTS, bag_lists_hook), rt_register_fnhook(BALL_ACT, ball_act_hook);
    }
    if (getenv("LARECOMP_WILDBATTLE_MENULOG")) { rt_register_fnhook(CMD_FRAME_NEW, cmdframe_hook); rt_register_fnhook(CMD_EVENT, cmdevent_hook); }
#ifdef _WIN32
    if (getenv("LARECOMP_WILDBATTLE_DEBUG")) CreateThread(NULL, 0, debug_thread, NULL, 0, NULL);
#endif
    LOG("[wild] hooks in: the touched Pokémon's own species and level%s (max %d battle(s))\n", g_explicit ? " (a fixed one: LARECOMP_WILDBATTLE_SPECIES)" : "", g_max);
}
