// Cerulean: the project's in-game sidebar (Android: android/app/src/main/java/dev/lgpe/port/CeruleanSidebar.java, opened
// with Back). It is drawn by Android's own views over the game's surface, so the renderer does nothing for it; this file
// is its side of the bridge: the switches' state, a change of one (applied now and saved to larecomp.ini), and the
// game's controls held at rest while the sidebar is open (runtime/ui/menu.mm menu_input_captured: the pad and touches
// still reach SDL, so nothing is left pressed when it closes, but the game sees none of them).
//
// Switches:
//  - Traditional Wild Battle Mode (wild_battle): touching a wild Pokémon starts a battle (runtime/hle/wildbattle.c);
//    with it on, no battle has a time limit.
//  - Traditional Catching Mode (traditional_catch): catching from the battle menu, no aiming mini-game; only with the
//    first one on (L9-WILD-BATTLE-PLAN.md stages C-E).
//  - Better Chaining (better_chaining): a catch combo's extra shiny rolls on every spawn of the chained species, not
//    only the next one (runtime/hle/chaining.c); with or without the wild battles.
//  - Frame rate 30 / 60 (fps; runtime/hle/fps60.c follows it live), the Docked / Handheld profile (profile: the game
//    is told its operation mode, runtime/services/am.c; the render base is 720 lines handheld, runtime/nvn/
//    output_scale.c), dynamic resolution (resolution = dynamic | match).
//  - Mods: the importer is Java (ModImporter.java: files/mods/<id>/romfs); the active list is g_settings.mod, made
//    into the game's RomFS at boot, so a change offers a restart in place (rt_request_reboot).
#include <stdbool.h>
#include <stdint.h>

volatile int g_cerulean_open;  // the sidebar is open (runtime/ui/menu.mm: the game's controls held at rest)

#ifdef __ANDROID__
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>

#include "nvn/output_scale.h"
#include "rt.h"
#include "hle.h"
#include "settings.h"
#include "input_bind.h"
#include "mods.h"

bool wildbattle_available(void);  // runtime/hle/wildbattle.c
bool wildbattle_catch_button_ready(void);
void wildbattle_set_enabled(bool on);
bool wildbattle_battle_running(void);
bool chaining_available(void);  // runtime/hle/chaining.c
void am_set_handheld(bool on);  // runtime/services/am.c

// The state as bits, read each time the sidebar opens or changes something (CeruleanSidebar.java has the same names)
enum {
    CER_WILD = 1 << 0,          // Traditional Wild Battle Mode on (the setting)
    CER_CATCH = 1 << 1,         // Traditional Catching Mode on (the setting; in effect only with CER_WILD)
    CER_AVAILABLE = 1 << 2,     // this game build has the mode's addresses (unknown before the game has booted once)
    CER_BOOTED = 1 << 3,        // the game has booted: CER_AVAILABLE is known
    CER_CATCH_READY = 1 << 4,   // the CATCH button's files were made in this boot (made only at boot)
    CER_IN_BATTLE = 1 << 5,     // one of the mode's battles runs now (a switch takes effect after it)
    CER_XBOX = 1 << 6,          // the controller layout is Xbox (A bottom): the sidebar confirms with the same button
    CER_FPS60 = 1 << 7,         // the frame rate is 60 (the setting; runtime/hle/fps60.c follows it live)
    CER_HANDHELD = 1 << 8,      // the Handheld profile (else Docked)
    CER_DYNRES = 1 << 9,        // dynamic resolution on (runtime/nvn/output_scale.c)
    CER_MODS_CHANGED = 1 << 10, // the active mods differ from the ones this boot loaded: a restart applies them
    CER_FPS_FORCED = 1 << 11,   // debug.lgpe.fps (an adb test switch) overrides the frame rate
    CER_MOD_SAVE = 1 << 12,     // this boot plays a mod's own save (runtime/mods.h mods_save_tag)
    CER_SHOW_FPS = 1 << 13,     // the frame-rate counter is on (runtime/ui/menu.mm)
    CER_CHAIN = 1 << 14,        // Better Chaining on (the setting)
    CER_CHAIN_AVAILABLE = 1 << 15,  // this game build has Better Chaining's address (known once the game has booted)
};

static volatile bool g_cerulean_booted;  // runtime/main.c, after the wild battles' configure: the build is known
void cerulean_booted(void) {
    g_cerulean_booted = true;
    mods_booted();  // (the mods this boot's RomFS and save are made with: runtime/mods.h)
}

JNIEXPORT jint JNICALL Java_dev_lgpe_port_GameActivity_nativeCeruleanState(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    int s = 0;
    if (g_settings.wild_battle) s |= CER_WILD;
    if (g_settings.traditional_catch) s |= CER_CATCH;
    if (g_cerulean_booted) s |= CER_BOOTED;
    if (g_cerulean_booted && wildbattle_available()) s |= CER_AVAILABLE;
    if (wildbattle_catch_button_ready()) s |= CER_CATCH_READY;
    if (wildbattle_battle_running()) s |= CER_IN_BATTLE;
    if (bind_layout() == BIND_LAYOUT_XBOX) s |= CER_XBOX;
    if (g_settings.fps >= 60) s |= CER_FPS60;
    if (g_settings.handheld) s |= CER_HANDHELD;
    if (g_settings.res_mode == RES_DYNAMIC) s |= CER_DYNRES;
    if (g_settings.show_fps) s |= CER_SHOW_FPS;
    if (g_settings.better_chaining) s |= CER_CHAIN;
    if (g_cerulean_booted && chaining_available()) s |= CER_CHAIN_AVAILABLE;
    if (g_cerulean_booted && strcmp(mods_booted(), g_settings.mod)) s |= CER_MODS_CHANGED;
    char tag[128];
    if (g_cerulean_booted && mods_save_tag(tag, sizeof tag)) s |= CER_MOD_SAVE;
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.lgpe.fps", v);
    if (atoi(v) == 30 || atoi(v) == 60 || atoi(v) == 120) s |= CER_FPS_FORCED;
    return s;
}

// The render resolution now, for the sidebar: "1920 × 1080" (the last presented frame's), with dynamic resolution's
// share of the full one
JNIEXPORT jstring JNICALL Java_dev_lgpe_port_GameActivity_nativeCeruleanResolution(JNIEnv *env, jclass cls) {
    (void)cls;
    double sx, sy;
    output_scale_last(&sx, &sy);
    char t[96];
    if (sx <= 0) snprintf(t, sizeof t, "-");
    else if (g_settings.res_mode == RES_DYNAMIC)
        snprintf(t, sizeof t, "%d \xC3\x97 %d (%d%%)", (int)(1920 * sx + 0.5), (int)(1080 * sy + 0.5), (int)(output_scale_dynamic_factor() * 100 + 0.5));
    else snprintf(t, sizeof t, "%d \xC3\x97 %d", (int)(1920 * sx + 0.5), (int)(1080 * sy + 0.5));
    return (*env)->NewStringUTF(env, t);
}

// The active mods (g_settings.mod: folder names under mods/, '|' between them)
JNIEXPORT jstring JNICALL Java_dev_lgpe_port_GameActivity_nativeCeruleanMods(JNIEnv *env, jclass cls) {
    (void)cls;
    return (*env)->NewStringUTF(env, g_settings.mod);
}

// Saved at once; the game's files are made at boot, so they apply after a restart (CER_MODS_CHANGED)
JNIEXPORT void JNICALL Java_dev_lgpe_port_GameActivity_nativeCeruleanSetMods(JNIEnv *env, jclass cls, jstring list) {
    (void)cls;
    const char *s = (*env)->GetStringUTFChars(env, list, NULL);
    if (!s) return;
    snprintf(g_settings.mod, sizeof g_settings.mod, "%s", s);
    (*env)->ReleaseStringUTFChars(env, list, s);
    settings_store("mod", g_settings.mod);
    LOG("[cerulean] mods: \"%s\" (from the next boot)\n", g_settings.mod);
}

// Restart the game in place (runtime/main.c: guest threads stopped, memory wiped, booted again - the RomFS made again
// with the active mods). Unsaved progress is lost.
JNIEXPORT void JNICALL Java_dev_lgpe_port_GameActivity_nativeCeruleanRestart(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    LOG("[cerulean] restart requested\n");
    rt_request_reboot(RT_REBOOT_GAME);
}

// which: 0 Traditional Wild Battle Mode, 1 Traditional Catching Mode, 2..5 below, 6 Better Chaining. Saved at once (one line of larecomp.ini).
JNIEXPORT void JNICALL Java_dev_lgpe_port_GameActivity_nativeCeruleanSet(JNIEnv *env, jclass cls, jint which, jboolean on) {
    (void)env, (void)cls;
    bool v = on != JNI_FALSE;
    if (which == 0) {
        g_settings.wild_battle = v;
        settings_store("wild_battle", v ? "1" : "0");
        wildbattle_set_enabled(v);
    } else if (which == 1) {
        g_settings.traditional_catch = v;
        settings_store("traditional_catch", v ? "1" : "0");
        LOG("[cerulean] Traditional Catching Mode %s%s\n", v ? "on" : "off", g_settings.wild_battle ? "" : " (in effect with the wild battles)");
    } else if (which == 2) {  // 60 fps (runtime/hle/fps60.c follows g_settings.fps at the next present)
        g_settings.fps = v ? 60 : 30;
        settings_store("fps", v ? "60" : "30");
        LOG("[cerulean] frame rate %d\n", g_settings.fps);
    } else if (which == 3) {  // Handheld profile: the game is told (runtime/services/am.c), the resolution follows
        am_set_handheld(v);
        settings_store("profile", v ? "handheld" : "docked");
    } else if (which == 4) {  // dynamic resolution, else the profile's full resolution (runtime/nvn/output_scale.c)
        g_settings.res_mode = v ? RES_DYNAMIC : RES_MATCH;
        settings_store("resolution", v ? "dynamic" : "match");
        LOG("[cerulean] dynamic resolution %s\n", v ? "on" : "off");
    } else if (which == 5) {  // the frame-rate counter (runtime/ui/menu.mm draws it while on)
        g_settings.show_fps = v;
        settings_store("show_fps", v ? "1" : "0");
    } else if (which == 6) {  // Better Chaining (runtime/hle/chaining.c reads it at each spawn of the chained species)
        g_settings.better_chaining = v;
        settings_store("better_chaining", v ? "1" : "0");
        LOG("[cerulean] Better Chaining %s\n", v ? "on" : "off");
    }
}

JNIEXPORT void JNICALL Java_dev_lgpe_port_GameActivity_nativeCeruleanOpen(JNIEnv *env, jclass cls, jboolean open) {
    (void)env, (void)cls;
    g_cerulean_open = open != JNI_FALSE;
}
#else
void cerulean_booted(void) {}
#endif
