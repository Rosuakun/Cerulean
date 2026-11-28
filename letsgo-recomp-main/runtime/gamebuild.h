// Builds the game code library (runtime/gamelib.h) on the player's machine, from their own game files: the generator
// (tools/gen.py; shipped frozen as lasgen/) turns exefs/main and exefs/sdk into C, the bundled compiler (zig/) builds
// that into <game_dir>/lasgame.*. The C and the objects are deleted afterwards.
// Android: the generator runs on the APK's Python and the C is compiled by its clang (tools/android_kit.py); the
// library is built as tools/build_android_gamelib.py builds it on a PC, with the same id.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // now and then, from the calling thread: how far the whole build is (0..1) and what it's doing
    void (*progress)(double fraction, const char *step);
    int jobs;  // compiler processes at once (>= 1)
    // Android: the unpacked setup kit (the generator's sources, the compiler's headers and libraries); else NULL
    const char *kit;
    // polled while it builds (may be NULL): true stops it (the build then fails, why = "stopped")
    bool (*cancelled)(void);
} GameBuildOpts;

// Builds it (a few minutes). false: why says what went wrong (details in the log).
bool gamebuild_run(const char *game_dir, const GameBuildOpts *opts, char *why, size_t why_size);
// The generator and the compiler are there (shipped builds; a source checkout with tools/venv and clang; Android: the
// programs in the APK and the kit).
bool gamebuild_available(const char *kit);

#ifdef __cplusplus
}
#endif
