// Game file setup (runtime/gamesetup.h). The picked folder is searched a few levels deep (dump tools nest the files):
// exefs/ is the folder with main and main.npdm, the RomFS either a romfs.bin image or the folder with bin/message.
// exefs/ is copied into the game folder (<data root>/extracted, or the one setup_run is given; hard links where the
// file system allows), the RomFS image is copied or built (runtime/romfs_build.c), then the game code is recompiled
// from exefs/ (runtime/gamebuild.c) - or, from the PC tool's package, its prebuilt library is taken when its id is
// this build's. An .xci / .nsp is unpacked with hactool instead (third_party/hactool): the program NCA is read in
// place inside the package, its ExeFS and RomFS image written to the game folder.
#define _GNU_SOURCE  // (memfd_create)
#include "gamesetup.h"

#include <SDL3/SDL.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__ANDROID__)
#include <sys/mman.h>
#endif

#include "gamebuild.h"
#include "gamelib.h"
#include "hle.h"
#include "paths.h"
#include "platform.h"
#include "romfs_build.h"
#include "nvn/vulkan/shprecomp.h"

#define ROOT "extracted"  // (in the data root, the working directory)
// The two games (program ids, main.npdm's ACI0), any version. The 60 fps and wild battles options and the generator's
// instruction patches are addresses in the main: only the builds with address tables get them (game_build).
#define TITLE_EEVEE 0x0100187003A36000ull
#define TITLE_PIKACHU 0x010003F003A34000ull
static const uint8_t EEVEE_100[8] = {0x0a, 0x3f, 0x0d, 0x21, 0xe6, 0x7d, 0xad, 0x80};    // Let's Go, Eevee! v1.0.0 main
static const uint8_t PIKACHU_100[8] = {0x1c, 0x37, 0x56, 0x92, 0xde, 0x4f, 0x4b, 0x87};  // Let's Go, Pikachu! v1.0.0
static const uint8_t EEVEE_102[8] = {0x58, 0x31, 0xec, 0x64, 0xd6, 0xb6, 0x96, 0xfd};    // Let's Go, Eevee! v1.0.2 main

static _Atomic int g_state;
static _Atomic float g_progress;
static _Atomic bool g_running, g_cancel;
static char g_folder[1024];
static char g_message[512];

static bool image_ok(const char *dir);
static bool is_file(const char *p);
int setup_state(void) {  // (idle with a romfs.bin set up before that can't be read: say so, the setup is to be done again)
    if (g_state == SETUP_IDLE && !g_running && is_file(ROOT "/romfs.bin") && !image_ok(ROOT)) return SETUP_FAIL_IMAGE;
    return g_state;
}
float setup_progress(void) { return g_progress; }
bool setup_running(void) { return g_running; }
void setup_cancel(void) { g_cancel = true; }
const char *setup_message(void) { return g_message; }

// Ends the setup with a failure: the state, and the sentence for the player (also into the log).
static int fail(int state, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_message, sizeof g_message, fmt, ap);
    va_end(ap);
    LOG("[setup] failed: %s\n", g_message);
    g_state = state;
    return state;
}

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
static bool is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

// main.npdm's program id (its ACI0, offset at META+0x70: the id at +0x10), from a descriptor; 0 = none
#ifndef O_BINARY
#define O_BINARY 0
#endif
static bool read_fd_at(int fd, void *buf, size_t n, long off) {  // (no pread on Windows)
    return lseek(fd, off, SEEK_SET) == off && read(fd, buf, (unsigned)n) == (ssize_t)n;
}
static uint64_t npdm_program_id(int fd) {
    uint8_t meta[0x80], aci[0x18];
    uint32_t at;
    if (fd < 0 || !read_fd_at(fd, meta, sizeof meta, 0) || memcmp(meta, "META", 4)) return 0;
    memcpy(&at, meta + 0x70, 4);
    if (!read_fd_at(fd, aci, sizeof aci, (long)at) || memcmp(aci, "ACI0", 4)) return 0;
    uint64_t id;
    memcpy(&id, aci + 0x10, 8);
    return id;
}

static uint64_t program_id(const char *exefs) {
    char p[1100];
    snprintf(p, sizeof p, "%s/main.npdm", exefs);
    int fd = open(p, O_RDONLY | O_BINARY);
    uint64_t id = npdm_program_id(fd);
    if (fd >= 0) close(fd);
    return id;
}

static bool title_ok(uint64_t id) { return id == TITLE_EEVEE || id == TITLE_PIKACHU; }
static bool game_ok(const char *exefs) { return title_ok(program_id(exefs)); }

int game_build(const char *exefs) {
    char p[1100];
    snprintf(p, sizeof p, "%s/main", exefs);
    FILE *f = fopen(p, "rb");
    if (!f) return GAME_BUILD_OTHER;
    uint8_t id[8] = {0};
    fseek(f, 0x40, SEEK_SET);  // (NSO header: the module id)
    size_t n = fread(id, 1, 8, f);
    fclose(f);
    uint64_t pid = program_id(exefs);
    if (n == 8 && !memcmp(id, EEVEE_100, 8) && pid == TITLE_EEVEE) return GAME_BUILD_EEVEE_100;
    if (n == 8 && !memcmp(id, PIKACHU_100, 8) && pid == TITLE_PIKACHU) return GAME_BUILD_PIKACHU_100;
    if (n == 8 && !memcmp(id, EEVEE_102, 8) && pid == TITLE_EEVEE) return GAME_BUILD_EEVEE_102;
    return GAME_BUILD_OTHER;
}

const char *game_version(const char *exefs) {
    static const struct { uint8_t id[8]; const char *v; } k[] = {
        {{0x0a, 0x3f, 0x0d, 0x21, 0xe6, 0x7d, 0xad, 0x80}, "1.0.0"},  // Eevee
        {{0x1c, 0x37, 0x56, 0x92, 0xde, 0x4f, 0x4b, 0x87}, "1.0.0"},  // Pikachu
        {{0x58, 0x31, 0xec, 0x64, 0xd6, 0xb6, 0x96, 0xfd}, "1.0.2"},  // Eevee
        {{0xc2, 0x08, 0xdb, 0x6a, 0x4e, 0xf4, 0x36, 0x1f}, "1.0.2"},  // Pikachu (issue #1's log)
    };
    char p[1100];
    snprintf(p, sizeof p, "%s/main", exefs);
    uint8_t id[8] = {0};
    FILE *f = fopen(p, "rb");
    if (f) {
        fseek(f, 0x40, SEEK_SET);
        if (fread(id, 1, 8, f) != 8) memset(id, 0, 8);
        fclose(f);
    }
    for (size_t i = 0; i < sizeof k / sizeof *k; i++)
        if (!memcmp(id, k[i].id, 8)) return k[i].v;
    return "1.0.0";  // (a build not listed here)
}

const char *game_name(const char *exefs) {
    uint64_t id = program_id(exefs);
    return id == TITLE_EEVEE ? "Eevee" : id == TITLE_PIKACHU ? "Pikachu" : NULL;
}

// (a romfs.bin that isn't a readable RomFS - cut short, or another dump tool's format - stopped the game at its first
// read with 2002-6063, issue #31: set up again instead)
static bool image_ok(const char *dir) {
    char p[1100], why[128];
    snprintf(p, sizeof p, "%s/romfs.bin", dir);
    return romfs_image_ok(p, why, sizeof why);
}

static bool ready_in(const char *dir) {
    char exefs[1100];
    snprintf(exefs, sizeof exefs, "%s/exefs", dir);
    return game_ok(exefs) && image_ok(dir) && gamelib_present(dir);
}

bool setup_ready(void) { return ready_in(ROOT); }

bool setup_needs_build(void) {
    return game_ok(ROOT "/exefs") && image_ok(ROOT) && !gamelib_present(ROOT);
}

// ------------------------------------------------------------------ finding the game in the picked folder
// Paths in the FileSource (runtime/romfs_build.h); has_* say which were found ("" is the picked folder itself).
typedef struct {
    char exefs[1024], romfs[1024], romfs_bin[1024], lib[1024];
    bool has_exefs, has_romfs, has_romfs_bin, has_lib, package;
} Found;

typedef struct {
    bool npdm, main, bin, romfs_bin, lib, lib_id;
    char sub[64][256];
    int nsub;
} DirScan;

static bool scan_entry(void *arg, const FileEntry *e) {
    DirScan *d = arg;
    const char *n = e->name;
    if (n[0] == '.') return true;
    if (!e->dir) {
        d->npdm |= !strcmp(n, "main.npdm");
        d->main |= !strcmp(n, "main");
        d->romfs_bin |= !strcmp(n, "romfs.bin");
        d->lib |= !strcmp(n, GAMELIB_NAME);
        d->lib_id |= !strcmp(n, GAMELIB_NAME ".id");
    } else if (!strcmp(n, "bin")) {
        d->bin = true;
    } else if (d->nsub < 64 && strlen(n) < sizeof d->sub[0]) {
        snprintf(d->sub[d->nsub++], sizeof d->sub[0], "%s", n);
    }
    return true;
}

static bool has_message(void *arg, const FileEntry *e) {
    if (e->dir && !strcmp(e->name, "message")) *(bool *)arg = true;
    return !*(bool *)arg;
}

static void package_ext(void *arg, const char *n) {
    size_t len = strlen(n);
    if (len <= 4) return;
    char ext[5];
    for (int i = 0; i < 4; i++) ext[i] = (char)tolower((unsigned char)n[len - 4 + i]);
    ext[4] = 0;
    if (!strcmp(ext, ".xci") || !strcmp(ext, ".nsp") || !strcmp(ext, ".nca") || !strcmp(ext, ".nsz") ||
        !strcmp(ext, ".xcz"))
        ((Found *)arg)->package = true;
}
static bool package_entry(void *arg, const FileEntry *e) {
    if (!e->dir) package_ext(arg, e->name);
    return true;
}

static void join(char *out, size_t n, const char *rel, const char *name) {
    snprintf(out, n, "%s%s%s", rel, rel[0] ? "/" : "", name);
}

static void find_game(const FileSource *src, const char *rel, int depth, Found *f) {
    if (depth > 5 || (f->has_exefs && (f->has_romfs || f->has_romfs_bin))) return;
    DirScan *d = calloc(1, sizeof *d);  // (64 names: kept off the stack, the search recurses)
    if (!d || !src->list(src->ctx, rel, scan_entry, d)) { free(d); return; }
    if (!f->package) src->list(src->ctx, rel, package_entry, f);
    char p[1100];
    if (!f->has_exefs && d->npdm && d->main) snprintf(f->exefs, sizeof f->exefs, "%s", rel), f->has_exefs = true;
    if (!f->has_romfs && d->bin) {
        bool msg = false;
        join(p, sizeof p, rel, "bin");
        if (src->list(src->ctx, p, has_message, &msg) && msg) snprintf(f->romfs, sizeof f->romfs, "%s", rel), f->has_romfs = true;
    }
    if (!f->has_romfs_bin && d->romfs_bin) join(f->romfs_bin, sizeof f->romfs_bin, rel, "romfs.bin"), f->has_romfs_bin = true;
    // the PC tool's package: exefs/, romfs.bin, lasgame.so and its id side by side
    if (!f->has_lib && d->lib && d->lib_id) snprintf(f->lib, sizeof f->lib, "%s", rel), f->has_lib = true;
    for (int i = 0; i < d->nsub; i++) {
        join(p, sizeof p, rel, d->sub[i]);
        find_game(src, p, depth + 1, f);
    }
    free(d);
}

// ------------------------------------------------------------------ progress
// copying + the image are the first 15%, the game code the rest
static float g_phase0, g_phase1;
static bool copy_progress(uint64_t done, uint64_t total) {
    if (total) g_progress = g_phase0 + (g_phase1 - g_phase0) * (float)((double)done / (double)total);
    return !g_cancel;
}
static void build_progress(double f, const char *step) {
    g_progress = 0.15f + 0.85f * (float)f;
    g_state = !strncmp(step, "Reading", 7) ? SETUP_READING : !strncmp(step, "Finishing", 9) ? SETUP_FINISHING
                                                                                           : SETUP_COMPILING;
}
static bool cancelled(void) { return g_cancel; }

static int build_code(const SetupJob *job, const char *dir) {
    if (!gamebuild_available(job->kit)) return fail(SETUP_FAIL_TOOLS, "The game code builder is missing from this copy of the app.");
    int jobs = job->jobs;
    if (jobs < 1) {
        int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
        jobs = cores < ram_gb - 2 ? cores : ram_gb - 2 > 1 ? ram_gb - 2 : 1;
    }
    GameBuildOpts o = {build_progress, jobs, job->kit, cancelled};
    char why[256] = "";
    g_state = SETUP_READING;
    if (!gamebuild_run(dir, &o, why, sizeof why)) {
        LOG("[setup] game code: %s\n", why);
        if (g_cancel) return fail(SETUP_FAIL_STOPPED, "Setup was stopped.");
        return fail(SETUP_FAIL_BUILD, "The game code didn't build (%s).", why);
    }
    return SETUP_DONE;
}

// ------------------------------------------------------------------ .xci / .nsp (hactool)
// (Android: the descriptors the document picker gives, memfd_create for the keys; the desktop extracts first)
#if defined(__ANDROID__)
typedef struct { char name[160]; uint64_t off, size; } PkgFile;
#define MAX_PKG_FILES 256

static bool read_at(int fd, void *buf, size_t n, uint64_t off) {
    uint8_t *b = buf;
    while (n) {
        ssize_t got = pread(fd, b, n, (off_t)off);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        b += got, n -= (size_t)got, off += (uint64_t)got;
    }
    return true;
}

// The files of a PFS0 (an NSP: entries of 0x18 bytes) or an HFS0 (a partition of an XCI: 0x40) at off. false = not one.
static bool fs0_list(int fd, uint64_t off, uint64_t file_size, bool hfs0, PkgFile *out, int max, int *n) {
    uint8_t h[16];
    if (!read_at(fd, h, sizeof h, off) || memcmp(h, hfs0 ? "HFS0" : "PFS0", 4)) return false;
    uint32_t count, strtab;
    memcpy(&count, h + 4, 4);
    memcpy(&strtab, h + 8, 4);
    size_t esize = hfs0 ? 0x40 : 0x18;
    if (count > (uint32_t)max || strtab > (1u << 20)) return false;
    uint8_t *meta = malloc(esize * count + strtab + 1);
    if (!meta || !read_at(fd, meta, esize * count + strtab, off + 16)) { free(meta); return false; }
    meta[esize * count + strtab] = 0;
    uint64_t data = off + 16 + esize * count + strtab;
    *n = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *e = meta + esize * i;
        uint64_t eoff, esz;
        uint32_t name;
        memcpy(&eoff, e, 8), memcpy(&esz, e + 8, 8), memcpy(&name, e + 16, 4);
        if (name >= strtab || data + eoff < data || data + eoff + esz > file_size || data + eoff + esz < data) continue;
        PkgFile *p = &out[(*n)++];
        snprintf(p->name, sizeof p->name, "%s", (char *)meta + esize * count + name);
        p->off = data + eoff, p->size = esz;
    }
    free(meta);
    return true;
}

// The files of an NSP, or of an XCI's secure partition (the game's NCAs). false: neither.
static bool package_list(int fd, PkgFile *out, int *n, bool *xci) {
    struct stat st;
    if (fstat(fd, &st) != 0) return false;
    uint64_t size = (uint64_t)st.st_size;
    *xci = false;
    if (fs0_list(fd, 0, size, false, out, MAX_PKG_FILES, n)) return true;
    for (uint64_t base = 0; base <= 0x1000; base += 0x1000) {  // (a dump with the card's key area in front: +0x1000)
        uint8_t h[0x40];
        if (!read_at(fd, h, sizeof h, base + 0x100) || memcmp(h, "HEAD", 4)) continue;
        uint64_t root;
        memcpy(&root, h + 0x30, 8);  // (header +0x130: the root partition's HFS0)
        PkgFile parts[16];
        int np = 0;
        if (!fs0_list(fd, base + root, size, true, parts, 16, &np)) return false;
        for (int i = 0; i < np; i++)
            if (!strcmp(parts[i].name, "secure")) {
                *xci = true;
                return fs0_list(fd, parts[i].off, size, true, out, MAX_PKG_FILES, n);
            }
        return false;
    }
    return false;
}

static int by_size(const void *a, const void *b) {
    uint64_t x = (*(PkgFile *const *)a)->size, y = (*(PkgFile *const *)b)->size;
    return x < y ? 1 : x > y ? -1 : 0;
}

static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcasecmp(s + a - b, suffix);
}

// "<rights id> = <title key>" lines of the package's common tickets (*.tik) for hactool's title keys file.
static void ticket_keys(int fd, const PkgFile *files, int n, char *out, size_t out_size) {
    size_t used = strlen(out);
    for (int i = 0; i < n; i++) {
        if (!ends_with(files[i].name, ".tik") || files[i].size < 0x2C0) continue;
        uint8_t t[0x400] = {0};
        if (!read_at(fd, t, files[i].size < sizeof t ? (size_t)files[i].size : sizeof t, files[i].off)) continue;
        uint32_t type;
        memcpy(&type, t, 4);
        // the signature's size by its type (RSA-4096, RSA-2048, ECDSA; SHA-1 or SHA-256), then padding to 0x40
        size_t data = type == 0x10000 || type == 0x10003 ? 0x240 : type == 0x10001 || type == 0x10004 ? 0x140
                    : type == 0x10002 || type == 0x10005 ? 0x80 : 0;
        if (!data || data + 0x170 > sizeof t || t[data + 0x141] != 0) continue;  // (0: a common ticket's key in clear)
        char line[100];
        int k = 0;
        for (int j = 0; j < 16; j++) k += snprintf(line + k, sizeof line - k, "%02x", t[data + 0x160 + j]);
        k += snprintf(line + k, sizeof line - k, " = ");
        for (int j = 0; j < 16; j++) k += snprintf(line + k, sizeof line - k, "%02x", t[data + 0x40 + j]);
        snprintf(line + k, sizeof line - k, "\n");
        if (used + strlen(line) < out_size) memcpy(out + used, line, strlen(line) + 1), used += strlen(line);
        memset(line, 0, sizeof line);
    }
}

// An in-memory file (never on storage: keys), with the contents of fd (when >= 0) and then extra. -1 = failed.
static int memory_file(const char *name, int fd, const char *extra) {
    int m = memfd_create(name, MFD_CLOEXEC);
    if (m < 0) return -1;
    bool ok = true;
    if (fd >= 0) {
        uint8_t buf[1 << 14];
        uint64_t at = 0;
        for (ssize_t got; ok && (got = pread(fd, buf, sizeof buf, (off_t)at)) != 0; at += (uint64_t)got) {
            if (got < 0 && errno == EINTR) { got = 0; continue; }
            ok = got > 0 && at + (uint64_t)got <= (8u << 20) && write(m, buf, (size_t)got) == got;
        }
        memset(buf, 0, sizeof buf);
        ok = ok && write(m, "\n", 1) == 1;
    }
    if (ok && extra && *extra) ok = write(m, extra, strlen(extra)) == (ssize_t)strlen(extra);
    if (!ok) { close(m); return -1; }
    return m;
}

// hactool's output into our log, without anything that looks like key material (runs of 16+ hex digits).
static void log_hactool(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char line[512];
    for (int n = 0; n < 60 && fgets(line, sizeof line, f); n++) {
        line[strcspn(line, "\r\n")] = 0;
        char out[512];
        size_t o = 0;
        for (size_t i = 0; line[i] && o + 8 < sizeof out;) {
            size_t run = 0;
            while (isxdigit((unsigned char)line[i + run])) run++;
            if (run >= 16) { memcpy(out + o, "<hex>", 5), o += 5, i += run; continue; }
            if (run) { memcpy(out + o, line + i, run), o += run, i += run; continue; }
            out[o++] = line[i++];
        }
        out[o] = 0;
        if (out[0]) LOG("[setup]   hactool| %s\n", out);
    }
    fclose(f);
}

static bool log_has(const char *path, const char *text) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char line[512];
    bool found = false;
    while (!found && fgets(line, sizeof line, f)) found = strstr(line, text) != NULL;
    fclose(f);
    return found;
}

// Runs hactool on the NCA file of the package; out_arg: --exefsdir=... or --romfs=...; grow: a file it writes, whose
// size against expect is the progress between g_phase0 and g_phase1. Its exit code, or -2 when stopped.
static int run_hactool(const char *hactool, int pkg, int keys, int title_keys, const PkgFile *nca, const char *out_arg,
                       const char *log, const char *grow, uint64_t expect) {
    // (the descriptors the child inherits: duplicated without close-on-exec for it, closed again once it runs)
    int p = fcntl(pkg, F_DUPFD, 3), k = fcntl(keys, F_DUPFD, 3), t = title_keys >= 0 ? fcntl(title_keys, F_DUPFD, 3) : -1;
    char karg[32], targ[48], input[96];
    snprintf(karg, sizeof karg, "fd:%d", k);
    snprintf(targ, sizeof targ, "--titlekeys=fd:%d", t);
    snprintf(input, sizeof input, "fd:%d@%llu+%llu", p, (unsigned long long)nca->off, (unsigned long long)nca->size);
    const char *argv[16];
    int a = 0;
    argv[a++] = hactool, argv[a++] = "-k", argv[a++] = karg;
    if (t >= 0) argv[a++] = targ;
    argv[a++] = "-t", argv[a++] = "nca", argv[a++] = "-x", argv[a++] = "--disablekeywarns", argv[a++] = "--suppresskeys";
    argv[a++] = out_arg, argv[a++] = input, argv[a] = NULL;
    PlatProc proc = p >= 0 && k >= 0 && (title_keys < 0 || t >= 0) ? plat_spawn(argv, log, false) : 0;
    if (p >= 0) close(p);
    if (k >= 0) close(k);
    if (t >= 0) close(t);
    if (!proc) return 255;
    int r;
    while ((r = plat_proc_wait(proc, false)) < 0) {
        if (g_cancel) { plat_proc_kill(proc); return -2; }
        struct stat st;
        if (grow && expect && stat(grow, &st) == 0) copy_progress((uint64_t)st.st_size, expect);
        plat_sleep_until_ns(plat_now_ns() + 200000000ull);
    }
    return r;
}

static int unpack_package(const SetupJob *job, const char *dir) {
    char hactool[1100];
    if (!rt_resource("liblgpe-hactool.so", NULL, hactool, sizeof hactool) &&
        !rt_resource("hactool" PLAT_EXE_SUFFIX, NULL, hactool, sizeof hactool))
        return fail(SETUP_FAIL_TOOLS, "The game file unpacker is missing from this copy of the app.");
    if (job->keys_fd < 0) return fail(SETUP_FAIL_KEYS, "Pick your prod.keys too: an .xci or .nsp can't be read without it.");
    PkgFile *files = calloc(MAX_PKG_FILES, sizeof *files);
    int n = 0;
    bool xci = false;
    if (!files || !package_list(job->package_fd, files, &n, &xci)) {
        free(files);
        return fail(SETUP_FAIL_PACKAGE, "That file isn't an .xci or .nsp (a compressed .xcz / .nsz must be decompressed first).");
    }
    LOG("[setup] %s with %d files\n", xci ? "XCI (secure partition)" : "NSP", n);
    // the NCAs that can be the game's program, largest first (the program NCA holds the RomFS: GBs); the first few
    PkgFile *ncas[MAX_PKG_FILES];
    int nn = 0;
    for (int i = 0; i < n; i++) {
        LOG("[setup]   %s, %llu bytes\n", files[i].name, (unsigned long long)files[i].size);
        if (ends_with(files[i].name, ".nca") && !ends_with(files[i].name, ".cnmt.nca") && files[i].size >= (1u << 20))
            ncas[nn++] = &files[i];
    }
    qsort(ncas, nn, sizeof *ncas, by_size);
    if (nn > 4) nn = 4;
    // the title keys: the player's title.keys and the package's own common tickets (an NSP's .tik)
    char tik[4096] = "";
    ticket_keys(job->package_fd, files, n, tik, sizeof tik);
    int title_keys = job->title_keys_fd >= 0 || tik[0] ? memory_file("lgpe-titlekeys", job->title_keys_fd, tik) : -1;
    memset(tik, 0, sizeof tik);
    int keys = memory_file("lgpe-keys", job->keys_fd, NULL);
    if (keys < 0 || (job->title_keys_fd >= 0 && title_keys < 0)) {
        if (keys >= 0) close(keys);
        if (title_keys >= 0) close(title_keys);
        free(files);
        return fail(SETUP_FAIL_KEYS, "The key files couldn't be read.");
    }

    char work[1100], log[1100], exefs[1100], romfs[1100], arg[1200];
    snprintf(work, sizeof work, "%s/.unpack", dir);
    snprintf(log, sizeof log, "%s/hactool.log", work);
    snprintf(exefs, sizeof exefs, "%s/exefs", dir);
    snprintf(romfs, sizeof romfs, "%s/romfs.bin", dir);
    mkdir(work, 0700);
    int result = SETUP_DONE;
    bool found = false, key_trouble = false;
    for (int i = 0; i < nn && !found && result == SETUP_DONE; i++) {
        g_phase0 = 0, g_phase1 = 0.01f;
        rt_remove_game_file(dir, "exefs");
        snprintf(arg, sizeof arg, "--exefsdir=%s", exefs);
        LOG("[setup] hactool: the ExeFS of %s\n", ncas[i]->name);
        int r = run_hactool(hactool, job->package_fd, keys, title_keys, ncas[i], arg, log, NULL, 0);
        if (r == -2) { result = fail(SETUP_FAIL_STOPPED, "Setup was stopped."); break; }
        if (r != 0) log_hactool(log);
        key_trouble |= log_has(log, "Invalid NCA header") || log_has(log, "itlekey") || log_has(log, "key_area_key");
        if (!game_ok(exefs)) continue;
        found = true;
        g_phase0 = 0.01f, g_phase1 = 0.15f;
        snprintf(arg, sizeof arg, "--romfs=%s", romfs);
        LOG("[setup] hactool: the RomFS of %s\n", ncas[i]->name);
        r = run_hactool(hactool, job->package_fd, keys, title_keys, ncas[i], arg, log, romfs, ncas[i]->size);
        if (r == -2) result = fail(SETUP_FAIL_STOPPED, "Setup was stopped.");
        else if (r != 0 || !is_file(romfs)) {
            log_hactool(log);
            result = fail(SETUP_FAIL_COPY, "The game data couldn't be unpacked (is there enough free space?).");
        }
    }
    close(keys);
    if (title_keys >= 0) close(title_keys);
    if (result == SETUP_DONE && !found) {
        log_hactool(log);
        if (key_trouble || !nn)
            result = fail(SETUP_FAIL_KEYS, "The keys can't decrypt this game. Use prod.keys from your own console, with "
                                           "its current firmware%s.", xci ? "" : ", and its title key (title.keys)");
        else
            result = fail(SETUP_FAIL_VERSION, "That isn't Pokémon: Let's Go, Pikachu! or Eevee! (an update or DLC "
                                              "package can't be set up on its own).");
    }
    rt_remove_game_file(dir, ".unpack");
    free(files);
    return result;
}
#else
static int unpack_package(const SetupJob *job, const char *dir) {
    (void)job, (void)dir;
    return fail(SETUP_FAIL_PACKAGE, "Extract the .xci / .nsp first (exefs and romfs).");
}
#endif

// ------------------------------------------------------------------ the setup
// From the picked folder into dir: exefs, the RomFS image, the PC tool's prebuilt library when it fits. dir is emptied
// only once the folder is known to hold the game.
static int copy_game(const FileSource *src, const char *dir) {
    g_state = SETUP_LOOKING;
    Found f = {0};
    find_game(src, "", 0, &f);
    LOG("[setup] exefs %s, romfs %s, romfs.bin %s, game code %s\n", f.has_exefs ? f.exefs : "-",
        f.has_romfs ? f.romfs : "-", f.has_romfs_bin ? f.romfs_bin : "-", f.has_lib ? f.lib : "-");
    if (!f.has_exefs || (!f.has_romfs && !f.has_romfs_bin)) {
        if (f.package) return fail(SETUP_FAIL_PACKAGE, "That folder has an .xci / .nsp, not extracted game files: pick the file itself.");
        return fail(SETUP_FAIL_NOT_FOUND, "No game files there: pick the folder that holds exefs and romfs (or romfs.bin).");
    }
    char p[1100], q[4096], r[4096];
    join(p, sizeof p, f.exefs, "main.npdm");
    int fd = src->open(src->ctx, p);
    uint64_t id = npdm_program_id(fd);
    if (fd >= 0) close(fd);
    if (!title_ok(id)) return fail(SETUP_FAIL_VERSION, "That isn't Pokémon: Let's Go, Pikachu! or Eevee!.");
    // (the picked folder can't be our own copy: setting up again deletes that first)
    mkdir(dir, 0755);
    if (src->path && src->path(src->ctx, f.exefs, p, sizeof p) && realpath(p, q) && realpath(dir, r) &&
        !strncmp(q, r, strlen(r)))
        return fail(SETUP_FAIL_NOT_FOUND, "That is the app's own copy of the game: pick the folder you extracted.");

    rt_remove_game_files(dir);  // (an earlier or interrupted setup's)
    mkdir(dir, 0755);
    g_state = SETUP_COPYING;
    g_phase0 = 0, g_phase1 = 0.01f;
    bool ok = true;
    char exefs[1100];
    snprintf(exefs, sizeof exefs, "%s/exefs", dir);
    if (f.has_romfs && !strcmp(f.exefs, f.romfs)) {  // (a flat dump, main next to bin/: only the six code files)
        static const char *const code[] = {"main", "main.npdm", "rtld", "sdk", "subsdk0", "subsdk1"};
        mkdir(exefs, 0755);
        for (size_t i = 0; ok && i < sizeof code / sizeof *code; i++) {
            join(p, sizeof p, f.exefs, code[i]);
            snprintf(q, sizeof q, "%s/%s", exefs, code[i]);
            ok = romfs_copy(src, p, false, q, copy_progress);
        }
    } else {
        ok = romfs_copy(src, f.exefs, true, exefs, copy_progress);
    }
    if (ok && !game_ok(exefs)) return fail(SETUP_FAIL_VERSION, "That isn't Pokémon: Let's Go, Pikachu! or Eevee!.");
    snprintf(q, sizeof q, "%s/romfs.bin", dir);
    g_phase0 = 0.01f, g_phase1 = 0.15f;
    char why[256] = "";
    if (ok && f.has_romfs_bin) {
        ok = romfs_copy(src, f.romfs_bin, false, q, copy_progress);
    } else if (ok) {
        g_state = SETUP_IMAGE;
        ok = romfs_build(src, f.romfs, q, copy_progress, why, sizeof why);
        if (!ok) LOG("[setup] romfs image: %s\n", why);
    }
    if (g_cancel) return fail(SETUP_FAIL_STOPPED, "Setup was stopped.");
    if (!ok) return fail(SETUP_FAIL_COPY, "The game files couldn't be copied%s%s (is there enough free space?).",
                         why[0] ? ": " : "", why);
    if (!romfs_image_ok(q, why, sizeof why))
        return fail(SETUP_FAIL_IMAGE, "The game data image (romfs.bin) can't be read: %s.", why);

    // the PC tool's library, when it was built for this version of the app (else it's built here)
    if (f.has_lib) {
        char id[128] = "";
        join(p, sizeof p, f.lib, GAMELIB_NAME ".id");
        int fd = src->open(src->ctx, p);
        ssize_t n = fd >= 0 ? read(fd, id, sizeof id - 1) : -1;
        if (fd >= 0) close(fd);
        id[n > 0 ? n : 0] = 0;
        id[strcspn(id, "\r\n")] = 0;
        if (strcmp(id, gamelib_id())) {
            LOG("[setup] the package's game code is for another version (%s; this app: %s): building it here\n", id,
                gamelib_id());
        } else {
            g_state = SETUP_COPYING;
            join(p, sizeof p, f.lib, GAMELIB_NAME);
            snprintf(q, sizeof q, "%s/" GAMELIB_NAME, dir);
            snprintf(r, sizeof r, "%s/" GAMELIB_NAME ".id", dir);
            FILE *out = NULL;
            // (the id last: it's what says the library is there, gamelib_present)
            if (!romfs_copy(src, p, false, q, NULL) || !(out = fopen(r, "wb")) || fprintf(out, "%s\n", id) < 0 ||
                fclose(out) != 0) {
                if (out) fclose(out);
                rt_remove_game_file(dir, GAMELIB_NAME);
                rt_remove_game_file(dir, GAMELIB_NAME ".id");
                return fail(SETUP_FAIL_COPY, "The game code couldn't be copied (is there enough free space?).");
            }
            LOG("[setup] the package's game code is for this version: taken as it is\n");
        }
    }
    return SETUP_DONE;
}

// The game's shaders into the renderer's cache (nvn/vulkan/shprecomp.h), when a pass would add to it. Its own step:
// progress from 0 again. Not a failure of the setup when it fails or is stopped: the game plays, compiling what's
// missing as it goes; g_message tells the player.
static void precompile_shaders(const char *dir) {
    if (!shprecomp_needed(dir)) { LOG("[setup] shaders: precompiled already\n"); return; }
    g_state = SETUP_SHADERS;
    g_progress = 0;
    if (!shprecomp_start(dir)) {
        snprintf(g_message, sizeof g_message, "The shaders couldn't be precompiled: the game compiles them as it plays.");
        LOG("[setup] shaders: the pass didn't start\n");
        return;
    }
    bool asked = false;
    while (shprecomp_running()) {
        if (g_cancel && !asked) shprecomp_cancel(), asked = true;
        g_progress = shprecomp_progress();
        plat_sleep_until_ns(plat_now_ns() + 100000000ull);
    }
    char line[256];
    shprecomp_status(line, sizeof line);
    int st = shprecomp_state();
    LOG("[setup] shaders: %s (%s)\n", st == SHP_DONE ? "done" : st == SHP_CANCELLED ? "stopped" : "failed", line);
    if (st == SHP_CANCELLED)
        snprintf(g_message, sizeof g_message, "The shader precompile was stopped: the game is ready and compiles the rest as it plays.");
    else if (st != SHP_DONE)
        snprintf(g_message, sizeof g_message, "The shaders couldn't be precompiled (%s): the game compiles them as it plays.", line);
    g_cancel = false;  // (the game itself is set up: stopping this step doesn't undo it)
}

int setup_run(const SetupJob *job) {
    g_running = true;
    g_cancel = false;
    g_progress = 0;
    g_message[0] = 0;
    g_state = SETUP_LOOKING;
    int result;
    const char *dir = job->installed ? job->installed : job->dir ? job->dir : ROOT;
    if (job->installed) {  // only the game code (files set up already, e.g. a new version of the app)
        LOG("[setup] the game files are set up, the game code is from another version: rebuilding it\n");
        char exefs[1100];
        snprintf(exefs, sizeof exefs, "%s/exefs", dir);
        result = !game_ok(exefs) || !image_ok(dir)
                     ? fail(SETUP_FAIL_NOT_FOUND, "The game files are incomplete: set the game up again.")
                 : gamelib_present(dir) ? SETUP_DONE : build_code(job, dir);
    } else {
        if (job->package_fd >= 0) {
            rt_remove_game_files(dir);  // (an earlier or interrupted setup's)
            mkdir(dir, 0755);
            g_state = SETUP_UNPACKING;
            result = unpack_package(job, dir);
        } else if (job->folder) {
            result = copy_game(job->folder, dir);
        } else {
            result = fail(SETUP_FAIL_NOT_FOUND, "No game files were picked.");
        }
        if (result == SETUP_DONE) {
            char why[128];
            char romfs[1100];
            snprintf(romfs, sizeof romfs, "%s/romfs.bin", dir);
            if (!romfs_image_ok(romfs, why, sizeof why))
                result = fail(SETUP_FAIL_IMAGE, "The game data image (romfs.bin) can't be read: %s.", why);
            else if (!gamelib_present(dir))
                result = build_code(job, dir);
        }
    }
    if (result == SETUP_DONE && !ready_in(dir)) result = fail(SETUP_FAIL_BUILD, "The game code isn't usable after the build.");
    if (result == SETUP_DONE && job->shaders) precompile_shaders(dir);
    if (result == SETUP_DONE) g_state = SETUP_DONE, g_progress = 1;
    LOG("[setup] %s\n", result == SETUP_DONE ? "ready" : "failed");
    g_running = false;
    return result;
}

static void *setup_thread(void *arg) {
    { extern void perf_thread_name(const char *); perf_thread_name("lgpe-setup"); }
    (void)arg;
    FileSource src = romfs_dir_source(g_folder);
    SetupJob job = {.folder = g_folder[0] ? &src : NULL, .package_fd = -1, .keys_fd = -1, .title_keys_fd = -1,
                    .installed = g_folder[0] ? NULL : ROOT};
    LOG("[setup] %s\n", g_folder[0] ? g_folder : "(rebuild)");
    setup_run(&job);
    return NULL;
}

void setup_start(const char *folder) {
    if (g_running) return;
    snprintf(g_folder, sizeof g_folder, "%s", folder ? folder : "");
    for (char *c = g_folder; *c; c++) if (*c == '\\') *c = '/';
    g_running = true;
    g_state = SETUP_LOOKING;
    pthread_t t;
    pthread_create(&t, NULL, setup_thread, NULL);
    pthread_detach(t);
}
