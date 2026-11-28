// CPU decode of compressed texture formats the GPU can't sample (swdec.c): ASTC on desktop GPUs, BC (S3TC / RGTC /
// BPTC) on Arm Mali. textures.c makes such a texture's image in the decoded format (TexBackend.swdec: the compressed
// one) and decodes its blocks at every upload; exec.c does the same for buffer -> texture copies.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan_core.h>

// The uncompressed format a compressed one decodes to (the same channels, sign and colour space; BC6H: RGBA16F with
// alpha 1), VK_FORMAT_UNDEFINED when there is no decoder for it.
VkFormat vk_swdec_target(VkFormat compressed);
uint32_t vk_swdec_texel_bytes(VkFormat compressed);         // of the decoded format
void vk_swdec_block(VkFormat compressed, uint32_t *bw, uint32_t *bh);  // block size in texels
// blocks: wb x hb blocks, rows packed. out: (wb * bw) x (hb * bh) decoded texels, rows packed - whole blocks, so a
// level smaller than a block, or not a multiple of it, is the top-left part (copy rows of wb * bw texels).
void vk_swdec_decode(VkFormat compressed, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint8_t *out);
// Large images are decoded in bands by up to n helper threads besides the caller (0: the caller alone; default 3).
void vk_swdec_set_helpers(int n);
// Decode time (wall clock, ns) and decoded bytes since the last call.
void vk_swdec_stats(uint64_t *ns, uint64_t *bytes);
