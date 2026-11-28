// Game file setup on the start screen (runtime/gamesetup.c): the player picks the folder with their own extracted
// Pokémon: Let's Go, Eevee! or Pikachu!, any version (exefs/ and romfs/, or a romfs.bin image), it is checked, set up in
// <data root>/extracted (exefs copied, the RomFS image built) and the game code is recompiled there from it
// (runtime/gamebuild.c). Runs on a background thread; the launcher polls its state.
//
// Android (runtime/platform/android_setup.c, SetupService.java) runs the same setup with setup_run: from a folder the
// system's document picker gave (a FileSource), a package made by the PC tool (exefs/, romfs.bin and a prebuilt
// lasgame.so with its id), or the player's .xci / .nsp and keys (unpacked with hactool), into a staging folder the
// app then puts in place of the installed game only once the setup is complete.
#pragma once
#include <stdbool.h>

#include "romfs_build.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SETUP_IDLE,         // nothing running
    SETUP_LOOKING,      // looking for the game files in the picked folder
    SETUP_COPYING,      // copying exefs / the RomFS image
    SETUP_IMAGE,        // building the RomFS image from romfs/
    SETUP_READING,      // generator: translating the game code
    SETUP_COMPILING,    // compiler
    SETUP_FINISHING,    // linking
    SETUP_UNPACKING,    // taking exefs and the RomFS image out of an .xci / .nsp (Android)
    SETUP_SHADERS,      // precompiling the game's shaders into the cache (SetupJob.shaders; nvn/vulkan/shprecomp.h)
    SETUP_DONE,         // ready to play
    // failures (setup_state)
    SETUP_FAIL_NOT_FOUND,   // no exefs/main + romfs in that folder
    SETUP_FAIL_PACKAGE,     // .xci / .nsp found instead of extracted files (or, Android, one that can't be unpacked)
    SETUP_FAIL_VERSION,     // not Let's Go, Eevee! / Pikachu! (main.npdm's program id)
    SETUP_FAIL_COPY,        // disk full / unreadable files
    SETUP_FAIL_BUILD,       // the game code didn't build
    SETUP_FAIL_TOOLS,       // the generator / compiler are missing from this copy
    SETUP_FAIL_IMAGE,       // the game data image (romfs.bin, the picked one or ours) isn't a RomFS the game can read
    // (Android only: the desktop launcher's messages end at SETUP_FAIL_IMAGE)
    SETUP_FAIL_KEYS,        // the .xci / .nsp can't be decrypted with the keys given
    SETUP_FAIL_STOPPED,     // setup_cancel
};

// The game files in <data root>/extracted: ready to play (exefs, romfs.bin and game code built for this version).
bool setup_ready(void);
// The game files set up, but no game code built for this version (a new version unzipped over the folder, or the
// other CPU level): the launcher rebuilds it by itself (setup_start(NULL)).
bool setup_needs_build(void);
// The game in that exefs/ folder: "Eevee", "Pikachu" or NULL.
const char *game_name(const char *exefs);
// The build of that exefs/main: one with address tables (runtime/fnhook.c, tools/patches.py) - the 60 fps and wild
// battles options and the generator's patches - or GAME_BUILD_OTHER (an update, say: those stay off).
enum { GAME_BUILD_OTHER, GAME_BUILD_EEVEE_100, GAME_BUILD_PIKACHU_100, GAME_BUILD_EEVEE_102 };
int game_build(const char *exefs);
// Its version ("1.0.0", "1.0.2"...: the builds known by their build id; "1.0.0" otherwise), told to the game (am).
const char *game_version(const char *exefs);
// Starts a setup from the picked folder (NULL: only rebuild the game code from files set up already).
void setup_start(const char *folder);
int setup_state(void);         // SETUP_*
float setup_progress(void);    // 0..1 while running
bool setup_running(void);

// One setup, run on the calling thread (setup_start runs one on a thread of its own). Exactly one of folder,
// package_fd and installed says where the game comes from.
typedef struct {
    const FileSource *folder;  // the picked folder (extracted files, or the PC tool's package), or NULL
    int package_fd;            // an .xci or .nsp, read-only, -1 = none
    int keys_fd, title_keys_fd;  // with package_fd: prod.keys and (optional, -1) title.keys, read from their start
    const char *installed;     // a folder set up already, brought up to date (its game code built again when it
                               // isn't this version's; the shaders), or NULL
    const char *dir;           // the folder the game is set up in (emptied first; NULL = <data root>/extracted)
    const char *kit;           // Android: the unpacked setup kit (runtime/gamebuild.h), else NULL
    int jobs;                  // compiler processes at once (0: from the CPU count and the memory)
    // the last step: precompile the game's shaders when shprecomp_needed says so (settings_load must have run). Its
    // failure doesn't fail the setup (setup_message says so); stopping it keeps the finished game.
    bool shaders;
} SetupJob;
// SETUP_DONE (setup_message may still have a note), or the SETUP_FAIL_* that stopped it (setup_message says more).
int setup_run(const SetupJob *job);
// Stops a setup that runs (from any thread): it ends with SETUP_FAIL_STOPPED.
void setup_cancel(void);
// What went wrong, in a sentence for the player ("" when nothing did). Valid until the next setup.
const char *setup_message(void);

#ifdef __cplusplus
}
#endif
