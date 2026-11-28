// Host test of the CPU decode of compressed textures (runtime/nvn/vulkan/swdec.c): the formats chosen, the layout of
// several blocks in the output rows, signed RGTC, BC6H's alpha, and hand-made blocks with known texels.
//
// Build and run, from letsgo-recomp-main (<Vulkan>: a folder with vulkan/vulkan_core.h and vk_video/, e.g. copied out
// of the NDK's sysroot/usr/include; Windows with the MSVC runtime: add -Iruntime/nvn/tests/win_shims
// -D_CRT_SECURE_NO_WARNINGS; elsewhere add -lpthread):
//   clang -O2 -Wall -Iruntime/nvn -I<Vulkan> runtime/nvn/tests/swdec_test.c runtime/nvn/vulkan/swdec.c
//         runtime/nvn/bcn.c runtime/nvn/astc.c -o swdec_test && ./swdec_test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "astc.h"
#include "bcn.h"
#include "vulkan/swdec.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t rng = 12345;
static uint8_t rnd8(void) { rng = rng * 1103515245u + 12345u; return (uint8_t)(rng >> 16); }

// One block decoded by bcdec itself into a 4 x 4 tile of `tb`-byte texels (the reference for the layout test).
static void ref_block(VkFormat f, const uint8_t *blk, uint8_t *tile, uint32_t tb) {
    int pitch = 4 * (int)tb;
    switch (f) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: bcdec_bc1(blk, tile, pitch); break;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: bcdec_bc2(blk, tile, pitch); break;
    case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: bcdec_bc3(blk, tile, pitch); break;
    case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK: bcdec_bc7(blk, tile, pitch); break;
    case VK_FORMAT_BC4_UNORM_BLOCK: case VK_FORMAT_BC4_SNORM_BLOCK: bcdec_bc4(blk, tile, pitch, f == VK_FORMAT_BC4_SNORM_BLOCK); break;
    case VK_FORMAT_BC5_UNORM_BLOCK: case VK_FORMAT_BC5_SNORM_BLOCK: bcdec_bc5(blk, tile, pitch, f == VK_FORMAT_BC5_SNORM_BLOCK); break;
    default: {  // BC6H: three halfs, then alpha 1.0 as swdec writes it
        uint16_t rgb[48];
        bcdec_bc6h_half(blk, rgb, 12, f == VK_FORMAT_BC6H_SFLOAT_BLOCK);
        for (int i = 0; i < 16; i++) {
            uint16_t px[4] = {rgb[i * 3], rgb[i * 3 + 1], rgb[i * 3 + 2], 0x3C00};
            memcpy(tile + i * 8, px, 8);
        }
    }
    }
}

// wb x hb random blocks: swdec's rows must hold each block's tile at its place.
static void layout_test(VkFormat f, uint32_t block_bytes) {
    enum { WB = 3, HB = 2 };
    uint32_t tb = vk_swdec_texel_bytes(f);
    uint8_t blocks[WB * HB * 16];
    for (size_t i = 0; i < sizeof blocks; i++) blocks[i] = rnd8();
    size_t pitch = (size_t)WB * 4 * tb;
    uint8_t *out = calloc(pitch * HB * 4, 1);
    vk_swdec_decode(f, blocks, WB, HB, out);
    for (uint32_t by = 0; by < HB; by++)
        for (uint32_t bx = 0; bx < WB; bx++) {
            uint8_t tile[16 * 8];
            ref_block(f, blocks + (by * WB + bx) * block_bytes, tile, tb);
            for (uint32_t y = 0; y < 4; y++) {
                const uint8_t *row = out + (by * 4 + y) * pitch + bx * 4 * tb;
                CHECK(!memcmp(row, tile + y * 4 * tb, 4 * tb), "format %d block %u,%u row %u differs", f, bx, by, y);
            }
        }
    free(out);
}

int main(void) {
    // formats: same channels, sign and colour space
    CHECK(vk_swdec_target(VK_FORMAT_BC1_RGBA_SRGB_BLOCK) == VK_FORMAT_R8G8B8A8_SRGB, "BC1 sRGB");
    CHECK(vk_swdec_target(VK_FORMAT_BC7_UNORM_BLOCK) == VK_FORMAT_R8G8B8A8_UNORM, "BC7");
    CHECK(vk_swdec_target(VK_FORMAT_BC4_SNORM_BLOCK) == VK_FORMAT_R8_SNORM, "BC4 signed");
    CHECK(vk_swdec_target(VK_FORMAT_BC5_UNORM_BLOCK) == VK_FORMAT_R8G8_UNORM, "BC5");
    CHECK(vk_swdec_target(VK_FORMAT_BC6H_UFLOAT_BLOCK) == VK_FORMAT_R16G16B16A16_SFLOAT, "BC6H");
    CHECK(vk_swdec_target(VK_FORMAT_ASTC_8x8_SRGB_BLOCK) == VK_FORMAT_R8G8B8A8_SRGB, "ASTC sRGB");
    CHECK(vk_swdec_target(VK_FORMAT_R8G8B8A8_UNORM) == VK_FORMAT_UNDEFINED, "uncompressed: no decoder");
    CHECK(vk_swdec_texel_bytes(VK_FORMAT_BC5_SNORM_BLOCK) == 2 && vk_swdec_texel_bytes(VK_FORMAT_BC6H_SFLOAT_BLOCK) == 8, "texel sizes");
    uint32_t bw, bh;
    vk_swdec_block(VK_FORMAT_ASTC_10x8_UNORM_BLOCK, &bw, &bh);
    CHECK(bw == 10 && bh == 8, "ASTC 10x8 block: %ux%u", bw, bh);
    vk_swdec_block(VK_FORMAT_ASTC_12x12_SRGB_BLOCK, &bw, &bh);
    CHECK(bw == 12 && bh == 12, "ASTC 12x12 block: %ux%u", bw, bh);
    vk_swdec_block(VK_FORMAT_BC3_UNORM_BLOCK, &bw, &bh);
    CHECK(bw == 4 && bh == 4, "BC block");

    {   // BC1, four-colour mode (c0 > c1): index 0 = c0 (red), index 1 = c1 (blue)
        uint8_t blk[8] = {0x00, 0xF8, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x55};  // last row: every texel index 1
        uint8_t out[16 * 4];
        vk_swdec_decode(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, blk, 1, 1, out);
        CHECK(out[0] == 255 && out[1] == 0 && out[2] == 0 && out[3] == 255, "BC1 red: %u %u %u %u", out[0], out[1], out[2], out[3]);
        CHECK(out[48] == 0 && out[50] == 255 && out[51] == 255, "BC1 blue in the last row: %u %u %u", out[48], out[50], out[51]);
        // three-colour mode (c0 <= c1): index 3 is transparent black
        uint8_t t[8] = {0x1F, 0x00, 0x00, 0xF8, 0xFF, 0xFF, 0xFF, 0xFF};
        vk_swdec_decode(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, t, 1, 1, out);
        CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0, "BC1 transparent: %u %u %u %u", out[0], out[1], out[2], out[3]);
    }
    {   // BC4 signed: endpoints +127 / -127 (indices 0 and 1)
        uint8_t blk[8] = {0x7F, 0x81, 0x08, 0, 0, 0, 0, 0};  // texel 1: index 1
        int8_t out[16];
        vk_swdec_decode(VK_FORMAT_BC4_SNORM_BLOCK, blk, 1, 1, (uint8_t *)out);
        CHECK(out[0] == 127 && out[1] == -127, "BC4 signed: %d %d", out[0], out[1]);
        uint8_t u[8] = {0xFF, 0x00, 0x08, 0, 0, 0, 0, 0};
        uint8_t uo[16];
        vk_swdec_decode(VK_FORMAT_BC4_UNORM_BLOCK, u, 1, 1, uo);
        CHECK(uo[0] == 255 && uo[1] == 0, "BC4: %u %u", uo[0], uo[1]);
    }
    {   // BC5 signed: red +127, green -127, interleaved
        uint8_t blk[16] = {0x7F, 0x81, 0, 0, 0, 0, 0, 0, 0x81, 0x7F, 0, 0, 0, 0, 0, 0};
        int8_t out[32];
        vk_swdec_decode(VK_FORMAT_BC5_SNORM_BLOCK, blk, 1, 1, (uint8_t *)out);
        CHECK(out[0] == 127 && out[1] == -127 && out[30] == 127 && out[31] == -127, "BC5 signed: %d %d", out[0], out[1]);
    }
    {   // BC6H, a reserved mode (10011): RGB 0, alpha 1.0
        uint8_t blk[16] = {0x13};
        uint16_t out[16 * 4];
        vk_swdec_decode(VK_FORMAT_BC6H_UFLOAT_BLOCK, blk, 1, 1, (uint8_t *)out);
        CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0x3C00 && out[63] == 0x3C00, "BC6H alpha: %04x", out[3]);
    }

    static const struct { VkFormat f; uint32_t bytes; } fmts[] = {
        {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8}, {VK_FORMAT_BC2_SRGB_BLOCK, 16}, {VK_FORMAT_BC3_UNORM_BLOCK, 16},
        {VK_FORMAT_BC4_UNORM_BLOCK, 8}, {VK_FORMAT_BC4_SNORM_BLOCK, 8}, {VK_FORMAT_BC5_UNORM_BLOCK, 16},
        {VK_FORMAT_BC5_SNORM_BLOCK, 16}, {VK_FORMAT_BC6H_UFLOAT_BLOCK, 16}, {VK_FORMAT_BC6H_SFLOAT_BLOCK, 16},
        {VK_FORMAT_BC7_UNORM_BLOCK, 16}, {VK_FORMAT_BC7_SRGB_BLOCK, 16},
    };
    for (int r = 0; r < 20; r++)
        for (size_t i = 0; i < sizeof fmts / sizeof fmts[0]; i++) layout_test(fmts[i].f, fmts[i].bytes);

    {   // ASTC goes to astc_decode_ldr over the whole blocks
        uint8_t blocks[2 * 16];
        for (int i = 0; i < 32; i++) blocks[i] = rnd8();
        uint8_t a[12 * 10 * 4], b[12 * 10 * 4];
        vk_swdec_decode(VK_FORMAT_ASTC_6x5_SRGB_BLOCK, blocks, 2, 1, a);  // 2 x 1 blocks
        astc_decode_ldr(blocks, 12, 5, 6, 5, true, b);
        CHECK(!memcmp(a, b, 12 * 5 * 4), "ASTC 6x5");
    }

    // a large image in bands on the helpers: the same bytes as the caller alone, decode after decode
    static const VkFormat big[] = {VK_FORMAT_BC7_SRGB_BLOCK, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC5_SNORM_BLOCK,
                                   VK_FORMAT_BC6H_UFLOAT_BLOCK, VK_FORMAT_ASTC_8x8_UNORM_BLOCK};
    for (size_t k = 0; k < sizeof big / sizeof big[0]; k++)
        for (int rep = 0; rep < 4; rep++) {
            uint32_t wb = 130 + rep * 7, hb = 97 + rep * 13, bw2, bh2;  // (odd sizes: a short last band)
            vk_swdec_block(big[k], &bw2, &bh2);
            size_t in = (size_t)wb * hb * 16, out = (size_t)wb * bw2 * hb * bh2 * vk_swdec_texel_bytes(big[k]);
            uint8_t *blocks = malloc(in), *one = malloc(out), *many = malloc(out);
            for (size_t i = 0; i < in; i++) blocks[i] = rnd8();
            vk_swdec_set_helpers(0);
            vk_swdec_decode(big[k], blocks, wb, hb, one);
            vk_swdec_set_helpers(3);
            memset(many, 0xCD, out);
            vk_swdec_decode(big[k], blocks, wb, hb, many);
            CHECK(!memcmp(one, many, out), "format %d %ux%u blocks: helpers' decode differs", big[k], wb, hb);
            free(blocks), free(one), free(many);
        }
    uint64_t ns, bytes;
    vk_swdec_stats(&ns, &bytes);
    CHECK(bytes > 0, "decode stats");

    printf("%s (%d failures)\n", failures ? "FAILED" : "ok", failures);
    return failures != 0;
}
