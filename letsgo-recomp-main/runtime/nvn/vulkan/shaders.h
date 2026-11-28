// Shader compilation and reflection for the Vulkan backend (shaders.c).
#pragma once
#include <stddef.h>

#include "vk.h"

typedef struct { uint32_t set, binding; VkDescriptorType type; } VkBindingInfo;

void vk_shaders_init(void);
uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords);  // malloc'd, NULL on error
VkShaderModule vk_module(const uint32_t *spv, size_t nwords);
// Descriptor bindings declared by a SPIR-V module.
int vk_reflect(const uint32_t *spv, size_t nwords, VkBindingInfo *out, int max);
VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages);
int vk_spirv_opt_mode(void);  // 0 none, 1 fragment and compute, 2 every stage (part of the warm list's signature)
// vk_glsl_to_spirv since launch: texts read from cache/spirv, compiled; of those compiled, stored (and their bytes)
// and not stored (the cache off, or a failed write)
typedef struct { unsigned long read, compiled, stored, unstored; unsigned long long stored_bytes; } VkSpirvCounts;
void vk_spirv_cache_counts(VkSpirvCounts *c);

// Shader warm list (shwarm.c: the list and its file; exec.c: building ahead and the lookups)
enum { SHW_RECORDED_PROGS, SHW_RECORDED_PIPES, SHW_REBUILT_PROGS, SHW_REBUILT_PIPES, SHW_FAILED, SHW_SIGSKIP_PROGS,
       SHW_SIGSKIP_PIPES, SHW_HIT_PROGS, SHW_HIT_PIPES, SHW_MISS_PROGS, SHW_MISS_PIPES, SHW_PROMOTED, SHW_COMPARED,
       SHW_DIFFS, SHW_COUNT };
typedef struct {
    uint64_t ck, vch, fch;  // the program's content key, its stages' content hashes (fch 0: vertex only)
    uint32_t ks, vlen, flen, vmax, fmax;  // bytes stored; the translation's limit (Prog.cmax) when they were recorded
    uint8_t vkey[64], fkey[64];  // ShaderKey bytes as get_program had them
    uint8_t *vblob, *fblob;      // the stages' bytes (malloc'd copies: the caller's)
} ShwProg;
int shwarm_mode(void);  // read at launch: 0 off, 1 record and prebuild, 2 check
void shwarm_load(void);  // (worker)
void shwarm_save(void);  // (worker)
bool shwarm_save_due(void);  // (render thread)
bool shwarm_has_prog(uint64_t ck, uint64_t sig);  // (and stamps it seen this session)
bool shwarm_has_stage(uint64_t ch);
void shwarm_rec_prog(uint64_t ck, uint64_t sig, uint64_t vch, uint64_t fch, const void *vkey, const void *fkey, uint32_t ks,
                     const void *vblob, uint32_t vlen, uint32_t vmax, const void *fblob, uint32_t flen, uint32_t fmax);
void shwarm_rec_pipe(uint64_t pk, uint64_t ck, uint64_t sig, const void *key, uint32_t ks);
int shwarm_take_progs(uint64_t sig, ShwProg **out);
int shwarm_take_pipes(uint64_t ck, uint64_t sig, uint32_t ks, uint8_t **keys);
void shwarm_count(int what, unsigned long n);
void shwarm_log(void);
