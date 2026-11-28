// Shader precompile at setup (shprecomp.c): the game's own shader stages, found in its files (shscan.c), translated
// and compiled to SPIR-V into the renderer's disk cache (cache/spirv/, shaders.c) before the first boot, so the
// first sight of most shaders costs a file read instead of a compile. A background pass the setup flow starts and
// polls, like setup_start / setup_state (runtime/gamesetup.h). Needs no GPU or Vulkan device: it can run before
// the game, or beside it (both sides share the cache safely; they compete for the CPU).
//
// What it can't do (docs/native-vulkan-plan.md, Stage 1): shaders the game makes at run time or keeps in no file,
// most effects' vertex shaders (shscan.h shscan_ahead), the velocity variants (per-object motion vectors), the
// improved blur's patched shaders (blur_quality), and the pipelines - those need the draw state, which only playing
// shows (the warm list, shwarm.c, records them). The GLSL translation cache (cache/glsl.pak) is not filled: its key
// holds draw state the files don't give, so those records would never be found.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SHP_IDLE,       // nothing running, none run since launch
    SHP_SCANNING,   // reading the game files for shaders
    SHP_COMPILING,  // translating and compiling
    SHP_DONE,       // finished: the cache holds what could be made (shprecomp_needed() is now false)
    SHP_CANCELLED,  // stopped by shprecomp_cancel; what was compiled stays in the cache (a new start resumes)
    SHP_FAILED,     // the game files could not be read, no shader was found in them, or cache/spirv not written
};

// No finished pass for these game files (game_dir: the setup's folder, "extracted": romfs.bin and exefs/main) with
// this translator and these settings: a pass would add to the cache. Cheap (two stats and a small file).
bool shprecomp_needed(const char *game_dir);
// Starts the pass on its own threads. false: one is running, or game_dir has no romfs.bin. The working directory
// must be the data root (cache/ is relative to it; rt_paths_init made it so).
bool shprecomp_start(const char *game_dir);
int shprecomp_state(void);     // SHP_*
float shprecomp_progress(void);  // 0..1 over the whole pass, while scanning or compiling
bool shprecomp_running(void);
// Asks the pass to stop (returns at once; the state turns SHP_CANCELLED when its threads are done, within one shader
// per thread). Nothing is lost: the next start skips what is in the cache by reading it.
void shprecomp_cancel(void);
// A status line into out: "1234 of 2735 shaders" while compiling, the result once it ended ("" before any pass)
void shprecomp_status(char *out, size_t n);
// Development switch, at the renderer's start (shaders.c vk_shaders_init): debug.lgpe.shprecomp (LARECOMP_SHPRECOMP on
// the desktop) 1 starts a pass on "extracted" in the background when shprecomp_needed says so, 2 starts one in any
// case; unset or 0 nothing. The "[shprecomp]" log lines follow it.
void shprecomp_debug_start(void);

#ifdef __cplusplus
}
#endif
