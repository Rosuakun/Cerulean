// The game's shader stages, found in its own files (shscan.c), and the shader keys a precompile builds them with
// (shprecomp.c). No Vulkan here: tools/host tests use it as is (runtime/nvn/tests/shprecomp_test.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../maxwell/shader.h"

// One stage's bytes as the renderer gets them from nvnProgramSetShaders: the 0x30-byte NVN header (word 0x12345678),
// the 0x50-byte SPH, the instructions to the program's end (maxwell_code_len). Distinct by content.
typedef struct {
    uint8_t *bytes;
    uint32_t len;
    uint8_t stage;   // STAGE_VERTEX / STAGE_FRAGMENT
    uint8_t origin;  // SHSRC_*: where it was first found
    uint32_t files;  // files it was found in (an archive entry met again is not read again: counted once)
    uint32_t last_file;
} ShStage;
enum { SHSRC_ARCHIVE, SHSRC_EFFECT, SHSRC_LOOSE, SHSRC_MAIN, SHSRC_COUNT };  // .gfpak entries, .ptcl, other files, main

typedef struct {
    ShStage *v;
    int n, cap;
    uint64_t *idx;  // content hashes seen, stages' and archive entries' (open addressing, 0: empty)
    int32_t *ival;  // ... and the stage of each (-1: an archive entry)
    uint32_t cap_idx, n_idx;
    uint8_t origin;  // (while scanning: the SHSRC_ and the number of the file being read)
    uint32_t file_no;
    // what the scan saw (for the log and the host test)
    uint64_t files, bytes_read, containers, blocks, packs, pack_entries, entries_skipped, bad;
} ShStageSet;

// Every BNSH container in d[0..n): its vertex and fragment stages added to the set (duplicates dropped)
void shscan_buffer(ShStageSet *s, const uint8_t *d, size_t n);
// A raw RomFS image (romfs.bin, runtime/services/fs.c): every file read once (media skipped: shscan.c), GFLXPACK
// archives unpacked entry by entry. progress (may be NULL): image bytes passed, and the image's file-data total.
// *cancel (may be NULL) is polled between files. false: the image could not be read (why says what), or cancelled.
bool shscan_romfs(ShStageSet *s, const char *image, void (*progress)(void *ctx, uint64_t done, uint64_t total),
                  void *ctx, const _Atomic int *cancel, char *why, size_t why_size);
// An NSO (exefs/main): its segments unpacked and scanned. false: not an NSO, or unreadable.
bool shscan_nso(ShStageSet *s, const char *path);
void shscan_free(ShStageSet *s);

// Whether a stage is built ahead at all: all but most of the effects' vertex shaders (.ptcl). Pikachu 1.0.0 has 3,080
// of those, 4,588 texts with their keys: ~190 MB of GLSL and ~770 MB of SPIR-V, 85% of what the whole set would put in
// the cache, for 31 of the 75 vertex shaders of the warm list's route. Most are one emitter's own; the ones shared by
// SHSCAN_EFFECT_VS_FILES files or more (walking dust, the Poke Ball's opening, the title's) are kept: 465 texts, ~18 MB
// of GLSL, 16 of those 31 (host test, 2026-11-27). The rest are compiled when first drawn, and the warm list keeps the
// ones a player meets.
#define SHSCAN_EFFECT_VS_FILES 3
bool shscan_ahead(const ShStage *g);

// The keys a stage is built with ahead of time, given its translation with the base key (shscan_base_key):
//   vertex: attribute kinds the renderer takes from the bound vertex formats. Every attribute the shader reads is a
//     float, except 7 and 11 (the game's bone indices: 8-bit unsigned in its skinned meshes) which may be either:
//     each combination of the two that the shader reads (1, 2 or 4 keys). With jitter, each again with
//     ShaderKey.jitter (TAA / FSR 3: the scene pass's draws).
//   fragment: one key; every varying taken as provided by the vertex shader (vs_out_mask all ones) and every colour
//     target a float.
// out has room for SHSCAN_MAX_KEYS. Returns how many.
#define SHSCAN_MAX_KEYS 8
ShaderKey shscan_base_key(int stage);
int shscan_keys(int stage, const ShaderInfo *base, bool jitter, ShaderKey *out);
