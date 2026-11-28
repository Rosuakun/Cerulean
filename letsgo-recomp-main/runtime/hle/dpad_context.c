// When the touch controls' d-pad stands in for their stick (Android: android/app/src/main/java/dev/lgpe/port/
// TouchControls.java asks nativeDpadWanted a few times a second): while the game wants picks from a list rather than
// walking - a battle (not a capture: its aim), a menu scene (the X menu and what opens from it, the bag, the shop, the
// save screen: a scene on a stack other than the field's, runtime/hle/fps60.c), or a choice the event script opened in
// a conversation (Yes / No, a list).
//
// Only while the world is stopped: its update (fps60.c FIELD_UPDATE) runs on every frame of walking, and stops for
// battles, menus and conversations. A choice counts until the world runs again (how each choice native ends is logged,
// "[dpad]", to narrow that down later).
//
// The choices and the shop: the event scripts' (AMX) natives, found by name in the image's table of natives (name,
// function pairs; Pikachu's main and Eevee's). Eevee 1.0.0 addresses; Pikachu's in runtime/fnhook.c's table.
#include <stdbool.h>
#include <stdint.h>

#include "../hle.h"

void rt_register_fnhook(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));  // runtime/fnhook.c
void rt_call_original(Cpu *c, uint64_t addr);
uint64_t rt_addr(uint64_t eevee);
uint64_t renderer_game_frame(void);
bool fps60_battle(void);  // runtime/hle/fps60.c
bool fps60_menu_scene(void);
uint64_t fps60_world_frame(void);

#define YES_NO_WIN GUEST_ADDRESS(0x70001a8d40ull)        // native YesNoWin_ (Pikachu 1.0.0: 0x70001a8d10)
#define LIST_MENU_START GUEST_ADDRESS(0x70001a86e0ull)   // native ListMenuStart_Seq (Pikachu: 0x70001a86b0)
#define SCROLL_LIST_START GUEST_ADDRESS(0x70001a8c00ull) // native ScrollListStart_ (Pikachu: 0x70001a8bd0)
#define BUY_SHOP GUEST_ADDRESS(0x700019dc20ull)          // native ExecuteBuyShopEvent_ (Pikachu: 0x700019dbf0)
#define SELL_SHOP GUEST_ADDRESS(0x700019dc60ull)         // native ExecuteSellShopEvent_ (Pikachu: 0x700019dc30)

// The world's last update (fps60_world_frame) when a choice or the shop opened, + 1 (0: none since the world ran)
static volatile uint64_t g_choice_world;
RT_ON_RESET(dpad_context_reset) { g_choice_world = 0; }

static const char *native_name(uint64_t addr) {
    if (addr == rt_addr(YES_NO_WIN)) return "YesNoWin_";
    if (addr == rt_addr(LIST_MENU_START)) return "ListMenuStart_Seq";
    if (addr == rt_addr(SCROLL_LIST_START)) return "ScrollListStart_";
    if (addr == rt_addr(BUY_SHOP)) return "ExecuteBuyShopEvent_";
    return "ExecuteSellShopEvent_";
}

static int choice_hook(Cpu *c, uint64_t addr) {
    uint64_t f = renderer_game_frame();
    g_choice_world = fps60_world_frame() + 1;
    rt_call_original(c, addr);
    LOG("[dpad] %s at present %llu, returned %llu presents later (world last ran at %llu)\n", native_name(addr),
        (unsigned long long)f, (unsigned long long)(renderer_game_frame() - f), (unsigned long long)fps60_world_frame());
    return 1;  // (run above: the call is timed)
}

// The world counts as stopped once it missed a few presents (at 30 fps it updates on every one)
#define WORLD_IDLE_PRESENTS 3

bool dpad_context_wanted(void) {
    uint64_t w = fps60_world_frame();
    if (!w || renderer_game_frame() - w < WORLD_IDLE_PRESENTS) return false;  // (the title, or walking)
    return fps60_battle() || fps60_menu_scene() || g_choice_world == w + 1;
}

// Before each boot (runtime/main.c)
void dpad_context_configure(void) {
    static bool hooked;
    g_choice_world = 0;
    if (hooked || !rt_addr(YES_NO_WIN)) return;
    hooked = true;
    rt_register_fnhook(YES_NO_WIN, choice_hook);
    rt_register_fnhook(LIST_MENU_START, choice_hook);
    rt_register_fnhook(SCROLL_LIST_START, choice_hook);
    rt_register_fnhook(BUY_SHOP, choice_hook);
    rt_register_fnhook(SELL_SHOP, choice_hook);
}

#ifdef __ANDROID__
#include <jni.h>
JNIEXPORT jboolean JNICALL Java_dev_lgpe_port_TouchControls_nativeDpadWanted(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    static bool last;
    bool w = dpad_context_wanted();
    if (w != last) {
        LOG("[dpad] %s at present %llu (battle %d, menu scene %d, choice %d)\n", w ? "d-pad" : "stick",
            (unsigned long long)renderer_game_frame(), (int)fps60_battle(), (int)fps60_menu_scene(),
            (int)(g_choice_world && g_choice_world == fps60_world_frame() + 1));
        last = w;
    }
    return w ? JNI_TRUE : JNI_FALSE;
}
#endif
