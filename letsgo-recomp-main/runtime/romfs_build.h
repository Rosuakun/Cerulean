// RomFS image from a folder of game files (runtime/romfs_build.c). The game reads its data through one raw RomFS
// image (romfs.bin, runtime/services/fs.c); players bring their own game files, and the start screen builds the image
// from their romfs/ folder.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Now and then while data is written: bytes so far and the total. false stops the work (it then fails).
typedef bool (*RomfsProgress)(uint64_t done, uint64_t total);

// Where the player's game files are read from: a folder on disk (romfs_dir_source), or one the platform gives access to
// another way (Android: a folder picked through the system's document picker, runtime/platform/android_setup.c).
// Paths are relative to its top ("" is the top itself) and '/'-separated.
typedef struct { const char *name; bool dir; uint64_t size; } FileEntry;
typedef struct FileSource {
    void *ctx;
    // each() for every entry of the folder rel (until it returns false). false: the folder can't be read
    bool (*list)(void *ctx, const char *rel, bool (*each)(void *arg, const FileEntry *e), void *arg);
    int (*open)(void *ctx, const char *rel);  // the file rel, read-only: a descriptor the caller closes; -1 = can't
    // the file's path on disk, when it has one (for a hard link instead of a copy), else NULL
    const char *(*path)(void *ctx, const char *rel, char *buf, size_t n);
} FileSource;
// The folder `root` on disk (the string is kept, not copied).
FileSource romfs_dir_source(const char *root);

// Writes the RomFS image of the folder `dir` of src to `out`. progress may be NULL. false = failed (why: a short
// message).
bool romfs_build(const FileSource *src, const char *dir, const char *out, RomfsProgress progress, char *why,
                 size_t why_size);

// Whether the file at path is a raw RomFS image the game can read (its 0x50-byte header, and the tables and data it
// points at inside the file). false: why says what's wrong (an IVFC image - a dump tool's other format -, a cut file...).
bool romfs_image_ok(const char *path, char *why, size_t why_size);

// Bytes of file data under dir (the image is about this plus its tables).
uint64_t romfs_dir_bytes(const char *dir);

// Copies the folder tree (dir) or the file rel of src to dst (hard links where the file system allows: no second copy
// of 6 GB). progress as above. false = failed.
bool romfs_copy(const FileSource *src, const char *rel, bool dir, const char *dst, RomfsProgress progress);
// The same from paths on disk.
bool romfs_copy_tree(const char *src, const char *dst, RomfsProgress progress);
bool romfs_copy_file(const char *src, const char *dst, RomfsProgress progress);

#ifdef __cplusplus
}
#endif
