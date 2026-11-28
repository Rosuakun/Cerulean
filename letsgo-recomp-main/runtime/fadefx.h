// The trainer battle's opening transition (the screen fade of type 6: bin/app/fade/fade_front.arc, pane N_trainer_00),
// two changes made to its textures as they are uploaded (runtime/hle/fadefx.c, runtime/nvn/vulkan/textures.c):
//  - its Poké Ball rings are a flipbook of 39 images, one a frame at 30 frames a second: at 60 the presents in
//    between show the image blended with the next one;
//  - Cerulean's wild battles (runtime/hle/wildbattle.c) open with the same transition in red: the one coloured picture
//    of it (trainer_bg_00, which also shows through the rings - they are a mask) has its hues turned.
// Nothing of the game's is in the app: the textures are known by their content keys, read from the game's archive at boot.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void fadefx_boot(const uint8_t *arc, size_t size);  // runtime/services/fs.c: the game's fade_front.arc
void fadefx_configure(void);                        // runtime/main.c: the game's build is known
bool fadefx_available(void);                        // the hook is in and the archive's textures were found

// ---- game thread
void fadefx_set_red(bool on);  // the transition that starts now is a wild battle's (every fade-out says which)
uint32_t fadefx_stamp(void);   // the state the command lists submitted now are drawn with (renderthread.c)

// ---- render thread
void fadefx_exec(uint32_t state);  // the state of the list about to run
bool fadefx_candidate(uint32_t w, uint32_t h, uint32_t bytes_per_block);  // could be one of the textures (cheap)
int fadefx_role(uint64_t key);     // 0: not one; else a role for the calls below (key: ui2x_key of level 0's block rows)
uint32_t fadefx_want(int role);    // the variant to draw that texture with now (0: the game's own)
// The variant of a texture's block rows (BC1 or BC4, as the game's): changed in place. False: left as they were.
bool fadefx_apply(int role, uint32_t variant, uint8_t *rows, uint64_t size);

#ifdef __cplusplus
}
#endif
