// The game's shader stages from its own files, for the precompile at setup (shprecomp.c; the plan's Stage 1,
// docs/native-vulkan-plan.md). Everything read here is the user's dump: untrusted input, so every offset and size is
// checked against what was read, and nothing is trusted to be a whole container.
//
// Where the shaders are (work/scratch/shaderpack/report.md, Pikachu 1.0.0): BNSH containers loose in the RomFS
// (.bnsh, .bnsh_vsh / _fsh), inside .ptcl and .arc files, inside the entries of the GFLXPACK archives (.gfpak, each
// entry LZ4-compressed on its own), and two in the main program. A container's code blocks start with the NVN
// header word at 0x100-aligned offsets from the container (tools/shader_inventory.py, the same rules); the bytes from
// there are what the game passes to nvnProgramSetShaders (identical through the code for every archived shader
// checked against memory). Some shaders the game uses are in none of these (the post-effect chain's): those are
// still compiled at first use.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shscan.h"

#ifdef _WIN32  // (64-bit offsets: the image is over 4 GB)
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#else
#define fseek64 fseeko
#define ftell64 ftello
#endif

extern size_t maxwell_code_len(const uint8_t *blob, size_t max_size, int stage);  // maxwell/translate.c

static const uint8_t bnsh_sig[12] = {'B', 'N', 'S', 'H', 0, 0, 0, 0, 5, 1, 2, 0};  // magic, pad, version 5.1.2.0
#define NVN_MARK 0x12345678u
#define MAX_CONTAINER (16u << 20)
#define MAX_FILE (64ull << 20)       // the largest file in the RomFS is ~50 MB (an .arc)
#define MAX_ENTRY (64u << 20)        // an unpacked GFLXPACK entry
#define MIN_STAGE 0x90               // NVN header + SPH + at least two instruction words

static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

// ---- the set: stages by content
// h's value (a stage, or -1) to read or set; *added when h was not there before (and is now, with -1). Out of memory:
// reported as seen, so nothing more is added.
static int32_t *find_or_add(ShStageSet *s, uint64_t h, bool *added) {
    static int32_t none = -1;
    *added = false;
    if (!h) h = 1;
    if ((s->n_idx + 1) * 2 > s->cap_idx) {
        uint32_t cap = s->cap_idx ? s->cap_idx * 2 : 4096;
        uint64_t *x = calloc(cap, 8);
        int32_t *v = malloc(sizeof *v * cap);
        if (!x || !v) { free(x), free(v); none = -1; return &none; }
        for (uint32_t i = 0; i < s->cap_idx; i++) {
            if (!s->idx[i]) continue;
            uint32_t j = (uint32_t)(s->idx[i] ^ (s->idx[i] >> 29)) & (cap - 1);
            while (x[j]) j = (j + 1) & (cap - 1);
            x[j] = s->idx[i], v[j] = s->ival[i];
        }
        free(s->idx), free(s->ival);
        s->idx = x, s->ival = v, s->cap_idx = cap;
    }
    uint32_t i = (uint32_t)(h ^ (h >> 29)) & (s->cap_idx - 1);
    for (; s->idx[i]; i = (i + 1) & (s->cap_idx - 1))
        if (s->idx[i] == h) return &s->ival[i];
    s->idx[i] = h, s->ival[i] = -1;
    s->n_idx++;
    *added = true;
    return &s->ival[i];
}
static void add_stage(ShStageSet *s, const uint8_t *code, size_t max, int stage) {
    size_t len = maxwell_code_len(code, max, stage);
    if (len < MIN_STAGE || len > max) { s->bad++; return; }
    // content: the bytes the translation reads (it reads nothing past the program's end: the warm list's check mode,
    // shwarm.c, found identical GLSL from these bytes alone for every program compared)
    uint64_t h = fnv(fnv(0xcbf29ce484222325ull, &stage, sizeof stage), code, len);
    bool added;
    int32_t *slot = find_or_add(s, h, &added);
    if (!added) {
        ShStage *g = *slot >= 0 ? &s->v[*slot] : NULL;
        if (g && g->last_file != s->file_no) g->last_file = s->file_no, g->files++;
        return;
    }
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 1024;
        ShStage *v = realloc(s->v, sizeof *v * (size_t)cap);
        if (!v) return;
        s->v = v, s->cap = cap;
    }
    uint8_t *b = malloc(len);
    if (!b) return;
    memcpy(b, code, len);
    *slot = s->n;
    s->v[s->n++] = (ShStage){b, (uint32_t)len, (uint8_t)stage, s->origin, 1, s->file_no};
}

// One container at d[base..base+size): its blocks, each up to the next block or the container's name / relocation
// tables (whichever comes first after it)
static void scan_container(ShStageSet *s, const uint8_t *d, size_t base, size_t size) {
    uint32_t name_off = rd32(d + base + 0x10), reloc_off = rd32(d + base + 0x18);
    s->containers++;
    size_t prev = 0;
    bool have = false;
    for (size_t m = 0; m + 0x34 <= size; m += 0x100) {
        if (rd32(d + base + m) != NVN_MARK) continue;
        if (have) {
            int st = (int)((rd32(d + base + prev + 0x30) >> 10) & 0xF);
            if (st == 1 || st == 5) add_stage(s, d + base + prev, m - prev, st == 1 ? STAGE_VERTEX : STAGE_FRAGMENT), s->blocks++;
        }
        prev = m, have = true;
    }
    if (have) {
        size_t end = size;
        if (name_off > prev && name_off < end) end = name_off;
        if (reloc_off > prev && reloc_off < end) end = reloc_off;
        int st = (int)((rd32(d + base + prev + 0x30) >> 10) & 0xF);
        if (st == 1 || st == 5) add_stage(s, d + base + prev, end - prev, st == 1 ? STAGE_VERTEX : STAGE_FRAGMENT), s->blocks++;
    }
}

void shscan_buffer(ShStageSet *s, const uint8_t *d, size_t n) {
    if (n < 0x100) return;
    for (size_t i = 0; i + 0x64 <= n;) {
        const uint8_t *p = memchr(d + i, 'B', n - 0x64 + 1 - i);
        if (!p) break;
        i = (size_t)(p - d);
        if (!memcmp(p, bnsh_sig, sizeof bnsh_sig)) {
            uint32_t size = rd32(p + 0x1C);
            if (size > 0x100 && size < MAX_CONTAINER && size <= n - i && !memcmp(p + 0x60, "grsc", 4)) {
                scan_container(s, d, i, size);
                i += size;
                continue;
            }
        }
        i++;
    }
}

// LZ4 block format, bounds-checked (input from the user's files). The runtime has two other decoders, both static and
// both trusting their input (loader.c for the NSO it runs, hle/wildbattle.c for one archive): sharing one checked
// decoder is a follow-up for their owners.
static bool lz4_block(const uint8_t *in, size_t n, uint8_t *out, size_t outsz) {
    size_t i = 0, o = 0;
    while (i < n) {
        uint8_t tok = in[i++];
        size_t lit = tok >> 4;
        if (lit == 15) {
            uint8_t b;
            do { if (i >= n) return false; b = in[i++]; lit += b; } while (b == 255);
        }
        if (lit > n - i || lit > outsz - o) return false;
        memcpy(out + o, in + i, lit), i += lit, o += lit;
        if (i == n) break;  // (the last sequence has no match)
        if (n - i < 2) return false;
        size_t off = in[i] | (size_t)in[i + 1] << 8;
        i += 2;
        size_t ml = tok & 15;
        if (ml == 15) {
            uint8_t b;
            do { if (i >= n) return false; b = in[i++]; ml += b; } while (b == 255);
        }
        ml += 4;
        if (!off || off > o || ml > outsz - o) return false;
        for (size_t k = 0; k < ml; k++, o++) out[o] = out[o - off];  // (overlapping copies repeat the pattern)
    }
    return o == outsz;
}

// A GFLXPACK archive (layout as runtime/hle/wildbattle.c reads one): u32 entry count at +0x10, i64 file-table offset
// at +0x18; 0x18-byte entries, type at +2 (0 stored, 2 LZ4 block), u32 unpacked / packed sizes at +4 / +8, u32 data
// offset at +0x10. Entries repeat across archives (the same character shaders in many): an entry's packed bytes seen
// before are not unpacked again.
static void scan_pack(ShStageSet *s, const uint8_t *d, size_t n) {
    if (n < 0x20) return;
    uint32_t count = rd32(d + 0x10);
    uint64_t tab = rd64(d + 0x18);
    if (tab > n || count > (n - tab) / 0x18) { s->bad++; return; }
    s->packs++;
    uint8_t *buf = NULL;
    size_t bufsz = 0;
    for (uint32_t k = 0; k < count; k++) {
        const uint8_t *e = d + tab + 0x18ull * k;
        uint8_t type = e[2];
        uint32_t dsz = rd32(e + 4), csz = rd32(e + 8), off = rd32(e + 0x10);
        if (off > n || csz > n - off || dsz > MAX_ENTRY || (type != 0 && type != 2)) { s->entries_skipped++; continue; }
        if (type == 0 && dsz > csz) { s->entries_skipped++; continue; }
        uint64_t h = fnv(fnv(0x84222325cbf29ce4ull, &dsz, 4), d + off, csz);
        bool added;
        find_or_add(s, h ^ 0x5041434b454e5452ull, &added);  // ("PACKENTR": apart from the stages' hashes)
        if (!added) continue;
        s->pack_entries++;
        if (type == 0) { shscan_buffer(s, d + off, dsz); continue; }
        if (dsz > bufsz) {
            uint8_t *b = realloc(buf, dsz);
            if (!b) { s->entries_skipped++; continue; }
            buf = b, bufsz = dsz;
        }
        if (!lz4_block(d + off, csz, buf, dsz)) { s->bad++; continue; }
        shscan_buffer(s, buf, dsz);
    }
    free(buf);
}

static void scan_file(ShStageSet *s, const uint8_t *d, size_t n, bool effect) {
    s->file_no++;
    if (n >= 8 && !memcmp(d, "GFLXPACK", 8)) s->origin = SHSRC_ARCHIVE, scan_pack(s, d, n);
    else s->origin = effect ? SHSRC_EFFECT : SHSRC_LOOSE, shscan_buffer(s, d, n);
}

static bool read_at(FILE *f, void *dst, size_t n, uint64_t off) {
    return fseek64(f, (int64_t)off, SEEK_SET) == 0 && fread(dst, 1, n, f) == n;
}

// Files that are never shader containers (sound, video, textures): ~0.7 GB of the 4.2 GB image not read
static bool skipped_ext(const char *name, uint32_t nl) {
    static const char *const skip[] = {".wem", ".bnk", ".webm", ".wav", ".bntx"};
    for (size_t i = 0; i < sizeof skip / sizeof *skip; i++) {
        size_t k = strlen(skip[i]);
        if (nl >= k && !memcmp(name + nl - k, skip[i], k)) return true;
    }
    return false;
}

bool shscan_romfs(ShStageSet *s, const char *image, void (*progress)(void *, uint64_t, uint64_t), void *ctx,
                  const _Atomic int *cancel, char *why, size_t why_size) {
    FILE *fd = fopen(image, "rb");
    if (!fd) { snprintf(why, why_size, "cannot open %s", image); return false; }
    // header: size, dir hash (off, size), dir meta (off, size), file hash (off, size), file meta (off, size), data off
    uint64_t h[10];
    int64_t end = fseek64(fd, 0, SEEK_END) == 0 ? ftell64(fd) : -1;
    if (end < (int64_t)sizeof h || !read_at(fd, h, sizeof h, 0) || h[0] != 0x50) {
        fclose(fd);
        snprintf(why, why_size, "%s: not a RomFS image", image);
        return false;
    }
    uint64_t isize = (uint64_t)end, foff = h[7], fsz = h[8], data = h[9];
    if (foff > isize || fsz > isize - foff || fsz > (64u << 20) || data > isize) {
        fclose(fd);
        snprintf(why, why_size, "%s: its file table is outside the image", image);
        return false;
    }
    uint8_t *meta = malloc(fsz ? fsz : 1);
    if (!meta || !read_at(fd, meta, fsz, foff)) {
        free(meta), fclose(fd);
        snprintf(why, why_size, "%s: its file table could not be read", image);
        return false;
    }
    uint64_t total = isize - data, done = 0;
    uint8_t *buf = NULL;
    size_t bufsz = 0;
    bool ok = true;
    for (uint64_t o = 0; o + 0x20 <= fsz;) {
        if (cancel && *cancel) { ok = false; snprintf(why, why_size, "cancelled"); break; }
        uint64_t off = rd64(meta + o + 8), size = rd64(meta + o + 0x10);
        uint32_t nl = rd32(meta + o + 0x1C);
        if (nl > 0x300 || o + 0x20 + nl > fsz) break;  // (a garbled table: the rest of it is not trusted)
        const char *name = (const char *)meta + o + 0x20;
        o += 0x20 + ((nl + 3) & ~3u);
        done += size;
        if (progress) progress(ctx, done < total ? done : total, total);
        if (!size || size > MAX_FILE || skipped_ext(name, nl) || off > isize - data || size > isize - data - off) continue;
        if (size > bufsz) {
            uint8_t *b = realloc(buf, size);
            if (!b) { s->bad++; continue; }
            buf = b, bufsz = size;
        }
        if (!read_at(fd, buf, size, data + off)) { s->bad++; continue; }
        s->files++, s->bytes_read += size;
        scan_file(s, buf, size, nl >= 5 && !memcmp(name + nl - 5, ".ptcl", 5));
    }
    free(buf), free(meta), fclose(fd);
    return ok;
}

bool shscan_nso(ShStageSet *s, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t hd[0x100];
    if (fread(hd, 1, sizeof hd, f) != sizeof hd || memcmp(hd, "NSO0", 4)) { fclose(f); return false; }
    uint32_t flags = rd32(hd + 0xC);
    bool ok = true;
    for (int i = 0; i < 3 && ok; i++) {  // text, rodata, data: each scanned on its own (no container spans two)
        uint32_t file_off = rd32(hd + 0x10 + i * 0x10), size = rd32(hd + 0x18 + i * 0x10), csize = rd32(hd + 0x60 + i * 4);
        bool packed = flags >> i & 1;
        uint32_t in_n = packed ? csize : size;
        if (size > (256u << 20) || in_n > (256u << 20)) { ok = false; break; }
        uint8_t *in = malloc(in_n ? in_n : 1), *out = packed ? malloc(size ? size : 1) : in;
        ok = in && out && fseek(f, (long)file_off, SEEK_SET) == 0 && fread(in, 1, in_n, f) == in_n &&
             (!packed || lz4_block(in, in_n, out, size));
        if (ok) s->files++, s->bytes_read += size, s->origin = SHSRC_MAIN, s->file_no++, shscan_buffer(s, out, size);
        if (out != in) free(out);
        free(in);
    }
    fclose(f);
    return ok;
}

void shscan_free(ShStageSet *s) {
    for (int i = 0; i < s->n; i++) free(s->v[i].bytes);
    free(s->v), free(s->idx), free(s->ival);
    memset(s, 0, sizeof *s);
}

// ---- what is built, with which keys
bool shscan_ahead(const ShStage *g) {
    return g->origin != SHSRC_EFFECT || g->stage != STAGE_VERTEX || g->files >= SHSCAN_EFFECT_VS_FILES;
}

ShaderKey shscan_base_key(int stage) {
    ShaderKey k = {0};
    k.glsl = 1;
    // The window origin and depth mode the game sets (exec.c draw_: nvn_window_origin() == 0, nvn_depth_mode() == 0)
    // are not known before it runs; both were 1 in every program the warm list recorded (Pikachu 1.0.0, 248 of 248).
    // [inferred for the other versions: a wrong guess shows up as no vertex shader found in the cache]
    k.flip_y = 1;
    if (stage == STAGE_VERTEX) k.depth_minus_one = 1;
    if (stage == STAGE_FRAGMENT) k.vs_out_mask = 0xFFFFFFFFu;
    return k;
}

int shscan_keys(int stage, const ShaderInfo *base, bool jitter, ShaderKey *out) {
    ShaderKey k = shscan_base_key(stage);
    if (stage != STAGE_VERTEX) { out[0] = k; return 1; }
    static const int maybe_uint[2] = {7, 11};
    int n = 0, read[2], nr = 0;
    for (int i = 0; i < 2; i++) if (base && base->attr_mask >> maybe_uint[i] & 1) read[nr++] = maybe_uint[i];
    for (int c = 0; c < 1 << nr; c++) {
        ShaderKey v = k;
        for (int i = 0; i < nr; i++) v.attr_kind[read[i]] = c >> i & 1 ? 2 : 0;
        out[n++] = v;
        if (jitter) v.jitter = 1, out[n++] = v;
    }
    return n;
}
