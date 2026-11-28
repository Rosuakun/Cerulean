// Vulkan backend for the NVN layer (Windows; macOS uses runtime/nvn/metal.m + renderer.m).
// Files: device.c (instance, window, swapchain, present, screenshots, ImGui hooks), textures.c (images, uploads,
// views), exec.c (command execution: passes, draws, clears, copies, compute), shaders.c (GLSL -> SPIR-V, programs,
// pipelines). Mirrors the Metal backend's behaviour; differences are noted where they happen.
//
// Synchronisation model: every image lives in VK_IMAGE_LAYOUT_GENERAL, and a full memory barrier separates
// render passes, copies and dispatches (Metal tracks these hazards itself). Submissions are numbered; a timeline
// semaphore signals each number, which is what NVN fences (renderer_fence_seq / renderer_wait_seq) wait for.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef LGPE_VOLK
#include "volk.h"  // Android: every call through volk's pointers, from the system or a custom driver (gpu_driver.c)
#else
#include <vulkan/vulkan.h>
#endif
#if __has_include(<vma/vk_mem_alloc.h>)
#include <vma/vk_mem_alloc.h>
#else
#include <vk_mem_alloc.h>  // (Debian / Ubuntu libvulkan-memory-allocator-dev)
#endif

#include "../nvn.h"
#include "../maxwell/shader.h"

void vk_device_fault_report(void);
void vk_pipeline_cache_save(void);  // cache/vk_pipelines.bin (any thread)
#define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { if (r_ == VK_ERROR_DEVICE_LOST) vk_device_fault_report(); \
    FATAL("%s failed: %d (%s:%d)\n", #x, r_, __FILE__, __LINE__); } } while (0)

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VmaAllocator vma;
    VkPhysicalDeviceProperties props;
    VkPipelineCache pcache;
    VkSemaphore timeline;      // value = last completed submission number
    VkCommandPool pool;        // render thread only
    bool custom_border, divisor, host_import;
    // window
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat sc_format;
    VkExtent2D sc_extent;
    uint32_t sc_count;
    VkImage *sc_images;
    VkImageView *sc_views;
} VkG;
extern VkG g_vk;

// ---- submissions (exec.c)
// Work is recorded into the current command buffer; uploads go into a separate one that runs first.
VkCommandBuffer vk_cmd(void);         // current command buffer (outside any rendering unless exec.c began one)
VkCommandBuffer vk_upload_cmd(void);  // upload command buffer of the pending submission
uint64_t vk_pending_seq(void);        // number the pending submission will get
uint64_t vk_completed_seq(void);
void vk_wait_seq(uint64_t seq);
void vk_full_barrier(VkCommandBuffer cb);
void vk_end_pass(void);
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra);  // submit + one more cb (present)

// Transient GPU-visible memory that lives until the submission it was allocated for completes.
typedef struct { VkBuffer buf; uint64_t off; void *ptr; } VkSpan;
VkSpan vk_transient(uint64_t size, uint64_t align);
VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align);
VkSpan vk_readback(uint64_t size);  // host-cached GPU -> CPU staging (read right after the copy completes)
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout);

// ---- textures (textures.c)
typedef struct TexBackend {
    VkImage image;
    VmaAllocation mem;
    VkFormat format;
    VkImageViewType base_type;
    uint32_t width, height, depth, layers, levels, samples;
    VkImageAspectFlags aspect;
    bool gpu_owned, uploaded, dynamic;
    uint64_t data_hash, sample_hash, checked_frame, full_frame;
    bool scalable, presented;
    bool half, half_want, half_lock;  // (textures.c "half-size blur targets")
    uint64_t half_flip_frame;
    uint64_t touched_frame, frame_cleared;
    uint32_t level_gen;
    float sx, sy;
    void *pending_rgba;  // host-produced pixels (video) waiting to be uploaded on the render thread
    uint32_t pending_w, pending_h, pending_stride;
    uint8_t astc_bw, astc_bh;  // ASTC without GPU support: decoded to RGBA8 on upload (runtime/nvn/astc.c)
    bool astc_srgb;
    int reg;  // slot in textures.c's live list + 1 (a reboot destroys them all)
    uint64_t dirty_seq;  // last host write (backend_pool_written) this texture was checked against
    uint8_t font_k;      // > 1: a glyph cache drawn at that scale (runtime/hle/font_hires.c): filled from its K x image
    uint8_t ui2x;        // 1: an interface texture drawn from its 2x version (runtime/ui2x.c): ui2x_fmt, ui2x_w x ui2x_h
    VkFormat ui2x_fmt;
    uint32_t ui2x_w, ui2x_h;
    uint64_t ui2x_hash;  // the guest data it was checked against (data_hash)
    uint8_t fx_role;     // a texture of the trainer transition (runtime/fadefx.h): its role, 0 = not one
    uint32_t fx_var;     // ... and the variant its image holds now (0: the game's own)
    // The in-between images at a reduced size (textures.c vk_tex_lo_begin): a scaled render target's smaller twin (lo),
    // which stands in for it while they are rendered; full: the twin's own target. lo_use: the twin's first use in this
    // image (0 none yet, 1 rendered to, 2 read first); lo_seed: read before being rendered to, so filled from the full
    // image first next time.
    struct TexBackend *lo, *full;
    uint8_t lo_use;
    bool lo_seed;
    // Lazy clear (exec.c "lazy clears"): a whole-image clear the game asked for and not made yet. The next pass that
    // renders to all of it starts with it (load op CLEAR: no pass of its own, no store of the cleared image to memory);
    // any other use clears it for real first (vk_tex -> vk_lazy_flush). Bits: 1 colour, 2 depth, 4 stencil.
    uint8_t lazy;
    VkClearValue lazy_value;
    // Unwritten attachments (exec.c): passes in a row this image was a colour / depth-stencil attachment of and no draw
    // or clear wrote it, kept apart for passes that load it [0] and passes that begin by clearing it [1] (a frame's scene
    // pass clears the depth the passes after it only test). From 2 on, the next such pass leaves the colour out / stores
    // no depth-stencil (a write reopens it).
    uint8_t cw_idle[2], dw_idle[2];
    // The formats its views may take when the image was made with a format list (textures.c "format lists"): its own
    // and fmt_alt (UNDEFINED: none). fmt_listed false: any (MUTABLE_FORMAT without a list).
    bool fmt_listed;
    VkFormat fmt_alt;
} TexBackend;
extern bool vk_lazy_consuming;  // (exec.c begin_pass: the attachments' vk_tex calls take a lazy clear instead of flushing it)
void vk_lazy_flush(TexBackend *b);
bool vk_pass_suspend(void);       // (exec.c: ends the open pass for work outside one; true when one was open)
void vk_pass_resume(bool was);    // (the pass again, after vk_pass_suspend returned true)

TexBackend *vk_tex(NvnTexture *t, bool for_render);  // backend image (uploads CPU contents unless for_render)
// The in-between images at f x the render size (exec.c vk_interp_replay): every scaled render target gives way to its
// smaller twin until vk_tex_lo_end. vk_tex_lo(b): the twin standing in for b now (b itself outside).
void vk_tex_lo_begin(float f);
void vk_tex_lo_end(void);
bool vk_tex_lo_active(void);
TexBackend *vk_tex_lo(TexBackend *b);
VkFormat vk_format(uint32_t nvn_format);
bool vk_format_alpha_one(uint32_t nvn_format);
// View of t (optionally through an NVN texture view) for rendering or sampling.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype);
VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect);
VkImageView vk_dummy_view(int textype);
VkImageView vk_dummy_depth_view(int textype);  // (depth-compare lookups without a depth texture: exec.c texture_info)
VkSampler vk_sampler(NvnSamplerDesc *d);
VkSampler vk_sampler_biased(NvnSamplerDesc *d, float bias);  // (TAA / FSR 3.1: d with more mip bias)
VkSampler vk_default_sampler(bool linear);
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect);
// Destruction once every submission that may use the object has completed.
void vk_defer_image(VkImage img, VmaAllocation mem);
void vk_defer_view(VkImageView v);
void vk_views_forget(TexBackend *b);  // drop (deferred) the cached views of an image being replaced
uint64_t vk_frame_counter(void);

// ---- shaders / pipelines (shaders.c)
VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name);  // NULL on failure (logged)
VkShaderModule vk_builtin_shader(const char *name);  // internal shaders (clear, copy, present)

// ---- device / window (device.c)
// The driver Vulkan is loaded from (gpu_driver.c, Android): its vkGetInstanceProcAddr; system = the system driver, and
// what failed when a custom one was asked for (written to the log). gpu_driver_active: the custom driver's folder name, or
// "" (system).
#ifdef LGPE_VOLK
PFN_vkGetInstanceProcAddr gpu_driver_open(bool system);
const char *gpu_driver_active(void);
bool gpu_driver_mapped(void);  // the custom driver's library really loaded (not the stock driver behind libadrenotools)
void gpu_driver_booted(void);  // the game ran a while on it: the crash guard's marker goes
#endif
void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);
