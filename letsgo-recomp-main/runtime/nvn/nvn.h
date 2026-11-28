// NVN implemented on the host. Guest NVN objects hold a pointer to a host object at offset 0;
// builders and small state objects store their fields directly in guest memory.
#pragma once
#include "../hle.h"
#include "tegra.h"

// Every NVN entry point passes the caller log's switch first (calllog.c: research, off unless asked for).
extern volatile int g_nvn_calllog;
void nvn_calllog(const char *name, Cpu *c);
void nvn_calllog_frame(void);
// Map-before-write check (mapcheck.c: research, off unless asked for). kind: 0 buffer map, 1 flushed range, 2 pool map.
extern volatile int g_mapcheck;
extern uint64_t g_mapcheck_ctx;  // (exec.c: the vertex program of the draw being prepared)
void mapcheck_stamp(uint64_t addr, uint64_t size, int kind);
uint32_t mapcheck_now(void);
void mapcheck_note(uint64_t addr, uint64_t len, bool changed, uint32_t since, uint32_t since2);
void mapcheck_note_volatile(uint64_t addr, uint64_t len, uint32_t since);
void mapcheck_frame(void);
// Command list lifetime (listlife.c: research, off unless asked for).
extern volatile int g_listlife;
void listlife_begin(uint64_t handle);
void listlife_submit(uint64_t handle);
void listlife_frame(void);
// Mapped buffer content vs its previous fill, by caller of the map (mapdiff.c: research, off unless asked for).
extern volatile int g_mapdiff;
void mapdiff_map(uint64_t addr, uint64_t size, uint64_t lr);
void mapdiff_frame(void);
// NVN calls made inside an object-draw function, call to call (listseq.c: research, off unless asked for).
extern volatile int g_listseq;
void listseq_begin(uint64_t fn, Cpu *c);
void listseq_note(const char *name, Cpu *c);
void listseq_end(Cpu *c);
void listseq_frame(void);
// Native replacement of f_7000623750's layer scan (natscan.c: debug.lgpe.natscan, off unless asked for at launch).
extern volatile int g_natscan;
int natscan_run(Cpu *c, uint64_t addr);
void natscan_frame(void);
#define NVN(name)                                                                           \
    static void nvn_impl_##name(Cpu *c);                                                    \
    HLE_FUNC(#name, hle_##name) {                                                           \
        if (__builtin_expect(g_nvn_calllog | g_listseq, 0)) {                               \
            if (g_nvn_calllog) nvn_calllog(#name, c);                                       \
            if (g_listseq) listseq_note(#name, c);                                          \
        }                                                                                   \
        nvn_impl_##name(c);                                                                 \
    }                                                                                       \
    static void nvn_impl_##name(Cpu *c)

// argument helpers
#define A(i) (c->x[(i)])
#define AP(i) ((void *)(uintptr_t)c->x[(i)])
#define AF(i) (*(float *)&c->v[(i)])
#define RET(v) (c->x[0] = (uint64_t)(v))
#define RETF(f) do { c->v[0] = 0; *(float *)&c->v[0] = (f); } while (0)
#define HOST(T, guest) ((T *)(uintptr_t)(*(uint64_t *)(uintptr_t)(guest)))
#define SET_HOST(guest, p) (*(uint64_t *)(uintptr_t)(guest) = (uint64_t)(uintptr_t)(p))
#define G(T, base, off) (*(T *)((uint8_t *)(uintptr_t)(base) + (off)))

typedef struct NvnPool {
    uint64_t storage, size;
    uint32_t flags;
} NvnPool;

typedef struct NvnTexture {
    TexLayout layout;
    uint32_t target, format, flags, width, height, depth, levels, samples, ds_mode;
    uint8_t swizzle[4];
    uint64_t stride;
    uint64_t addr;  // guest address of texel storage
    NvnPool *pool;
    uint64_t pool_offset;
    void *backend;  // renderer-side texture
    uint64_t debug_id;
    char label[64];
} NvnTexture;

typedef struct {
    uint32_t min_filter, mag_filter, wrap[3], compare_mode, compare_func, reduction;
    float lod_min, lod_max, lod_bias, max_aniso;
    float border[4];
    void *backend;
} NvnSamplerDesc;

typedef struct {
    uint32_t setmask;  // which fields are overridden
    uint16_t base_level, num_levels, min_layer, num_layers;
    uint32_t format, target, ds_mode;
    uint8_t swizzle[4];
} NvnTextureView;  // our layout of the guest NVNtextureView (0x28 bytes)

typedef struct {
    NvnTexture *tex;
    NvnTextureView view;
    bool has_view;
    uint64_t guest;  // the game's NVNtexture object it was registered with (objects.c: a finalized texture leaves the slot)
} NvnTexEntry;

typedef struct NvnDescPool {
    uint64_t addr;
    int count;
    void *entries;  // NvnTexEntry[] or NvnSamplerDesc[]
} NvnDescPool;

typedef struct NvnShaderStage {
    uint32_t stage;           // NVNshaderStage
    uint64_t code_addr;       // GPU (== CPU) address of the code
    const uint8_t *control;   // control section
    uint32_t const_offset, const_size;  // compiler constants (bound as c1), within the code blob
    void *backend;
    uint64_t content_hash;  // the code and constants as SetShaders found them (objects.c): with the address, the key of the
                            // translated program (the game reloads shader archives elsewhere: another shader at an address)
} NvnShaderStage;

typedef struct NvnProgram {
    NvnShaderStage stages[6];
    uint32_t stage_mask;
    void *backend;
} NvnProgram;

typedef struct NvnWindow {
    uint64_t textures[8];  // guest NVNtexture*
    int num, active, interval, next;
    int crop[4];
} NvnWindow;

typedef struct NvnSync {
    volatile int signaled;
    volatile uint64_t seq;  // GPU submission this fence belongs to (renderer_fence_seq), 0 = none
    volatile uint64_t ticket;  // with the render thread: the jobs queued when the game fenced (rt_fence_ticket), 0 = none
} NvnSync;

// ---- command recording (stored in guest command memory)
typedef struct {
    uint64_t mem;    // current command memory chunk (guest address)
    uint64_t size;   // chunk size
    uint64_t used;   // bytes used in chunk
    uint64_t start;  // first record of the list being recorded
    uint64_t callback, callback_data;
    bool recording;
    uint64_t guest;  // the guest NVNcommandBuffer*
    uint64_t obj_tag;  // frame interpolation: the game object the list's last CMD_OBJECT named (cmdbuf.c)
} NvnCmdBuf;

// One recorded command: header, the call's integer and float arguments, then copied data.
typedef struct {
    uint32_t op, size;  // size includes the header, multiple of 8
    uint64_t x[7];      // x1..x7 of the call
    float f[4];         // s0..s3 of the call
    uint8_t extra[];
} CmdRec;

enum {
    CMD_END = 0, CMD_JUMP, CMD_CALL,
    CMD_BIND_PROGRAM, CMD_BIND_BLEND, CMD_BIND_CHANNEL_MASK, CMD_BIND_COLOR, CMD_BIND_DEPTH_STENCIL,
    CMD_BIND_MULTISAMPLE, CMD_BIND_POLYGON, CMD_BIND_VERTEX_ATTRIB, CMD_BIND_VERTEX_STREAM,
    CMD_BIND_VERTEX_BUFFERS, CMD_BIND_UNIFORM_BUFFERS, CMD_BIND_STORAGE_BUFFERS, CMD_BIND_TEXTURES,
    CMD_BIND_IMAGES, CMD_SET_TEXTURE_POOL, CMD_SET_SAMPLER_POOL, CMD_SET_RENDER_TARGETS,
    CMD_SET_VIEWPORTS, CMD_SET_SCISSORS, CMD_SET_DEPTH_RANGES, CMD_SET_BLEND_COLOR, CMD_SET_STENCIL,
    CMD_SET_PRIMITIVE_RESTART, CMD_SET_ALPHA_REF, CMD_SET_DEPTH_BOUNDS, CMD_SET_POLYGON_OFFSET,
    CMD_SET_LINE_WIDTH, CMD_SET_POINT_SIZE, CMD_SET_SAMPLE_MASK, CMD_SET_RENDER_ENABLE,
    CMD_CLEAR_COLOR, CMD_CLEAR_DEPTH_STENCIL, CMD_CLEAR_TEXTURE, CMD_CLEAR_BUFFER,
    CMD_DRAW_ARRAYS, CMD_DRAW_ELEMENTS, CMD_DRAW_ARRAYS_INDIRECT, CMD_DRAW_ELEMENTS_INDIRECT,
    CMD_DISPATCH, CMD_DISPATCH_INDIRECT,
    CMD_COPY_BUFFER_TO_BUFFER, CMD_COPY_BUFFER_TO_TEXTURE, CMD_COPY_TEXTURE_TO_BUFFER,
    CMD_COPY_TEXTURE_TO_TEXTURE, CMD_DOWNSAMPLE, CMD_UPDATE_UNIFORM_BUFFER, CMD_FENCE_SYNC, CMD_WAIT_SYNC,
    CMD_BARRIER, CMD_SIGNAL_EVENT, CMD_WAIT_EVENT, CMD_REPORT_COUNTER, CMD_DISCARD_COLOR,
    CMD_DISCARD_DEPTH_STENCIL, CMD_SET_COPY_STRIDES, CMD_DRAW_TEXTURE, CMD_RESOLVE_DEPTH,
    CMD_OBJECT,  // (ours) x[0]: the game object the following draws belong to, 0 = none (frame interpolation)
    CMD_COUNT
};



// renderer backend (runtime/nvn/metal.m)
void backend_init(void);
void backend_execute(uint64_t handle);            // run a recorded command list
// show a texture in the window; crop: the game's window crop (x, y, w, h in texels, nvnWindowSetCrop; w or h 0: all of it)
void backend_present(NvnTexture *tex, const int crop[4]);
void backend_texture_destroyed(NvnTexture *tex);
void backend_pool_written(uint64_t addr, uint64_t size);
// render thread (vulkan/renderthread.c): with LARECOMP_RENDER_THREAD off these run the backend call on the spot
bool rt_active(void);
bool rt_on_render_thread(void);
void rt_submit(uint64_t handle);
// fences recorded in command lists (objects.c): with the render thread a sync fenced in a list takes the ticket of the
// job that runs the list when it is submitted, and nvnSyncWait waits for that job (and its GPU work) only
void nvn_list_begin(uint64_t list);
void nvn_list_fence(uint64_t list, uint64_t sync);
void nvn_list_call(uint64_t list, const uint64_t *called, int n);
void nvn_list_submitted(uint64_t list, uint64_t ticket);
void rt_present(NvnTexture *tex, const int crop[4]);
void rt_call(void (*fn)(void *), void *arg);
void rt_drain(void);
uint64_t rt_fence_ticket(void);
void rt_wait_ticket(uint64_t ticket, uint64_t *job_ns, uint64_t *gpu_seq);
void rt_reset(void);
uint64_t renderer_game_frame(void);  // presents the game has made (the backend's own count: renderer_present_count)
