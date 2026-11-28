// CPU decode of compressed texture formats the GPU can't sample (see swdec.h).
#include "swdec.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

#include "../astc.h"
#include "../bcn.h"

// ASTC on desktop GPUs, BC (S3TC / RGTC / BPTC) on Arm Mali: the blocks are decoded at upload into an uncompressed
// format with the same channels, sign and colour space, so the shaders sample the same values (BC4 / BC5 stay one /
// two channels, signed stays signed, BC6H stays half float). TexBackend.swdec is the compressed format (else UNDEFINED).
static bool is_astc(VkFormat f) { return f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK; }
static bool astc_is_srgb(VkFormat f) { return is_astc(f) && ((f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) & 1); }

VkFormat vk_swdec_target(VkFormat f) {
    if (is_astc(f)) return astc_is_srgb(f) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    switch (f) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC3_UNORM_BLOCK:
    case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK:
    case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_BC4_UNORM_BLOCK: return VK_FORMAT_R8_UNORM;
    case VK_FORMAT_BC4_SNORM_BLOCK: return VK_FORMAT_R8_SNORM;
    case VK_FORMAT_BC5_UNORM_BLOCK: return VK_FORMAT_R8G8_UNORM;
    case VK_FORMAT_BC5_SNORM_BLOCK: return VK_FORMAT_R8G8_SNORM;
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK: return VK_FORMAT_R16G16B16A16_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

uint32_t vk_swdec_texel_bytes(VkFormat f) {
    switch (vk_swdec_target(f)) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: return 2;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
    default: return 4;
    }
}

// The block size in texels (ASTC: 14 sizes, each a UNORM / SRGB pair in Vulkan's order; BC: 4 x 4).
void vk_swdec_block(VkFormat f, uint32_t *bw, uint32_t *bh) {
    static const uint8_t astc[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
                                        {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    if (is_astc(f)) *bw = astc[(f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) / 2][0], *bh = astc[(f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) / 2][1];
    else *bw = *bh = 4;
}

// Block rows [y0, y1) of a wb-wide image: blocks and out point at the image's first row (see vk_swdec_decode).
static void decode_rows(VkFormat f, const uint8_t *blocks, uint32_t wb, uint32_t y0, uint32_t y1, uint8_t *out) {
    uint32_t bw, bh;
    vk_swdec_block(f, &bw, &bh);
    if (is_astc(f)) {
        size_t pitch = (size_t)wb * bw * 4;
        astc_decode_ldr(blocks + (size_t)y0 * wb * 16, wb * bw, (y1 - y0) * bh, bw, bh, astc_is_srgb(f), out + (size_t)y0 * bh * pitch);
        return;
    }
    bool half_block = f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || f == VK_FORMAT_BC1_RGBA_SRGB_BLOCK ||
                      f == VK_FORMAT_BC4_UNORM_BLOCK || f == VK_FORMAT_BC4_SNORM_BLOCK;
    uint32_t block_bytes = half_block ? 8 : 16, tb = vk_swdec_texel_bytes(f);
    size_t pitch = (size_t)wb * 4 * tb;  // (bcdec's pitches are in bytes, BC6H's in halfs)
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = 0; x < wb; x++) {
            const uint8_t *blk = blocks + ((size_t)y * wb + x) * block_bytes;
            uint8_t *d = out + (size_t)y * 4 * pitch + (size_t)x * 4 * tb;
            switch (f) {
            case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: bcdec_bc1(blk, d, (int)pitch); break;
            case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: bcdec_bc2(blk, d, (int)pitch); break;
            case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: bcdec_bc3(blk, d, (int)pitch); break;
            case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK: bcdec_bc7(blk, d, (int)pitch); break;
            case VK_FORMAT_BC4_UNORM_BLOCK: case VK_FORMAT_BC4_SNORM_BLOCK:
                bcdec_bc4(blk, d, (int)pitch, f == VK_FORMAT_BC4_SNORM_BLOCK);
                break;
            case VK_FORMAT_BC5_UNORM_BLOCK: case VK_FORMAT_BC5_SNORM_BLOCK:
                bcdec_bc5(blk, d, (int)pitch, f == VK_FORMAT_BC5_SNORM_BLOCK);
                break;
            default: {  // BC6H: RGB halfs, alpha 1.0
                uint16_t rgb[16 * 3];
                bcdec_bc6h_half(blk, rgb, 4 * 3, f == VK_FORMAT_BC6H_SFLOAT_BLOCK);
                for (int i = 0; i < 16; i++) {
                    uint16_t px[4] = {rgb[i * 3], rgb[i * 3 + 1], rgb[i * 3 + 2], 0x3C00};
                    memcpy(d + (size_t)(i / 4) * pitch + (size_t)(i % 4) * 8, px, sizeof px);
                }
                break;
            }
            }
        }
}

// ---- helpers: a large image is cut into bands of block rows, taken by the helpers and the caller alike
// One decode at a time (call_mu); the helpers wait for a new job (gen) and join it while it lasts. The caller returns when
// every band is done and no helper still holds the job (active 0), so the job may live on the caller's stack.
typedef struct {
    VkFormat f;
    const uint8_t *blocks;
    uint8_t *out;
    uint32_t wb, hb, band_rows, bands;
    atomic_uint next;
} Job;

static pthread_mutex_t call_mu = PTHREAD_MUTEX_INITIALIZER, mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_work = PTHREAD_COND_INITIALIZER, cv_idle = PTHREAD_COND_INITIALIZER;
static Job *cur;
static uint64_t gen;
static int active, n_helpers, helpers_wanted = -1;
static atomic_uint_fast64_t stat_ns, stat_bytes;

static void run_bands(Job *j) {
    for (uint32_t b; (b = atomic_fetch_add(&j->next, 1)) < j->bands;) {
        uint32_t y0 = b * j->band_rows, y1 = y0 + j->band_rows < j->hb ? y0 + j->band_rows : j->hb;
        decode_rows(j->f, j->blocks, j->wb, y0, y1, j->out);
    }
}

static void *helper_main(void *unused) {
    (void)unused;
    uint64_t seen = 0;
    pthread_mutex_lock(&mu);
    for (;;) {
        while (gen == seen || !cur) {
            if (gen != seen) seen = gen;  // (a job that ended before this helper woke)
            pthread_cond_wait(&cv_work, &mu);
        }
        seen = gen;
        Job *j = cur;
        active++;
        pthread_mutex_unlock(&mu);
        run_bands(j);
        pthread_mutex_lock(&mu);
        if (--active == 0) pthread_cond_signal(&cv_idle);
    }
    return NULL;
}

void vk_swdec_set_helpers(int n) { helpers_wanted = n < 0 ? 0 : n > 8 ? 8 : n; }

void vk_swdec_stats(uint64_t *ns, uint64_t *bytes) {
    *ns = atomic_exchange(&stat_ns, 0);
    *bytes = atomic_exchange(&stat_bytes, 0);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// blocks: wb x hb blocks, rows packed. out: (wb * block width) x (hb * block height) texels of vk_swdec_target(f), rows
// packed (whole blocks: the caller copies the level's own size out of it).
void vk_swdec_decode(VkFormat f, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint8_t *out) {
    uint64_t t0 = now_ns();
    uint32_t bw, bh;
    vk_swdec_block(f, &bw, &bh);
    // (bands of at least 16K texels: below that, waking the helpers costs more than it saves)
    uint32_t band_rows = (16384 + wb * bw * bh - 1) / (wb * bw * bh);
    if (band_rows < 1) band_rows = 1;
    uint32_t bands = (hb + band_rows - 1) / band_rows;
    if (helpers_wanted < 0) helpers_wanted = 3;
    if (bands < 2 || helpers_wanted == 0) {
        decode_rows(f, blocks, wb, 0, hb, out);
    } else {
        pthread_mutex_lock(&call_mu);
        while (n_helpers < helpers_wanted) {
            pthread_t t;
            if (pthread_create(&t, NULL, helper_main, NULL)) { helpers_wanted = n_helpers; break; }
            pthread_detach(t);
            n_helpers++;
        }
        Job j = {.f = f, .blocks = blocks, .out = out, .wb = wb, .hb = hb, .band_rows = band_rows, .bands = bands};
        atomic_init(&j.next, 0);
        pthread_mutex_lock(&mu);
        cur = &j;
        gen++;
        pthread_cond_broadcast(&cv_work);
        pthread_mutex_unlock(&mu);
        run_bands(&j);
        pthread_mutex_lock(&mu);
        cur = NULL;  // (no helper takes it from here on; those inside finish their band)
        while (active > 0) pthread_cond_wait(&cv_idle, &mu);
        pthread_mutex_unlock(&mu);
        pthread_mutex_unlock(&call_mu);
    }
    atomic_fetch_add(&stat_bytes, (uint64_t)wb * bw * hb * bh * vk_swdec_texel_bytes(f));
    atomic_fetch_add(&stat_ns, now_ns() - t0);
}
