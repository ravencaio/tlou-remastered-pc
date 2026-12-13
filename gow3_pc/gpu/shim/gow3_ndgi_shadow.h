/* NDGI shadow draw (12 Dec 2026): one draw captured from the engine's render API (NDGI) by the
 * game-side hooks (src/runtime_ndgi_snapshot.c) and redrawn by a separate mini-backend in the GPU
 * library (video_core/renderer_vulkan/gow3_ndgi_shadow.cpp) from this record alone: shaders
 * translated from their Gnmx structs, descriptors laid out from their input usage slots, constants
 * and geometry from the copies below. Only the sampled images come from the current renderer
 * (GPU-written render targets, looked up by their T#). Step 2 of tlou-renderer/ndgi/FEASIBILITY.md.
 * C layout: included by C and C++. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NDGI_SHADOW_SLOTS = 16,
    NDGI_SHADOW_SHADER_BYTES = 0x200,
    NDGI_SHADOW_DATA_BYTES = 4096,
    NDGI_SHADOW_ELEMENTS = 8,
    /* Room for every buffer a record can hold: 2 stages x (16 texture buffers + 16 constant
     * buffers), indices and vertices. A record is sent with only the part of the pool it uses. */
    NDGI_SHADOW_POOL_BYTES = (2 * 2 * NDGI_SHADOW_SLOTS + 2) * NDGI_SHADOW_DATA_BYTES,
    NDGI_BLOCK_BYTES = 2048,
    NDGI_BLOCK_BUFFERS = 16,
};

typedef struct {
    uint64_t code;          /* code address */
    uint64_t hash;          /* OrbShdr shader hash */
    uint64_t fetch_shader;  /* vertex shader: the fetch shader's code address */
    uint8_t gnmx[NDGI_SHADOW_SHADER_BYTES]; /* Gnmx shader struct: registers, input usage slots,
                                               semantics */
} NdgiShadowShader;

typedef struct {
    uint32_t words[4];      /* V# */
    uint32_t bytes;         /* bytes copied */
    uint32_t offset;        /* where in the record's pool */
} NdgiShadowBuffer;

typedef struct {
    uint32_t texture_kind[NDGI_SHADOW_SLOTS];   /* 0 none, 1 buffer (V#), 2 image (T#) */
    uint32_t textures[NDGI_SHADOW_SLOTS][8];
    NdgiShadowBuffer texture_buffers[NDGI_SHADOW_SLOTS]; /* kind 1: the buffer's contents */
    uint32_t sampler_mask;
    uint32_t samplers[NDGI_SHADOW_SLOTS][4];
    uint32_t cb_mask;
    NdgiShadowBuffer cbs[NDGI_SHADOW_SLOTS];
} NdgiShadowStage;

typedef struct {
    uint32_t user_data_slot;  /* index in the vertex buffer table */
    uint32_t vsharp[4];       /* as the game's binder builds it (V# of this element) */
} NdgiShadowElement;

typedef struct NdgiShadowJob {
    uint64_t sequence;
    uint64_t cmdptr;          /* Gnmx draw command buffer write pointer at the draw call */
    NdgiShadowShader vs, ps;
    NdgiShadowStage vs_res, ps_res;
    float viewport[6];        /* scale xyz, offset xyz */
    uint32_t blend[8], depth[8], raster[8];
    float blend_factor[4];    /* blend constant color */
    uint32_t rt_count;
    uint32_t rt[8][16];       /* Gnm::RenderTarget: CB_COLOR registers, size in word 15 */
    uint32_t has_depth;
    uint32_t depth_target[13]; /* Gnm::DepthRenderTarget (DB_Z_INFO first) */
    uint32_t primitive_type;  /* Gnm primitive type */
    uint32_t ps_disabled;     /* the bound PS is an empty one: NDGI unbinds it, its registers stay stale */
    uint32_t index_size;      /* 2 or 4; 0: not indexed */
    uint32_t index_count, first_index;
    uint32_t indices_offset, indices_bytes;   /* in the pool */
    uint32_t element_count;
    NdgiShadowElement elements[NDGI_SHADOW_ELEMENTS];
    uint64_t vertex_base;     /* guest address of the vertex data */
    uint32_t vertex_offset, vertex_bytes;     /* in the pool */
    uint32_t pool_bytes;      /* used part of the pool */
    uint8_t pool[NDGI_SHADOW_POOL_BYTES];
} NdgiShadowJob;
/* The bytes of a record that matter: the header and the used part of its pool. */
#define NDGI_SHADOW_JOB_BYTES(job) (offsetof(NdgiShadowJob, pool) + (job)->pool_bytes)

/* GPU library: queues a copy of the job for the next draw of the same pixel shader on the GPU
 * recording thread (GOW3_NDGI_SHADOW), or, with GOW3_NDGI_TAKEOVER, for the PM4 draw packet at
 * or after its cmdptr, which the mini-backend then draws in place of the PM4 path. */
void gow3_ndgi_shadow_submit(const NdgiShadowJob* job);
/* GOW3_NDGI_TAKEOVER: a SetTargets call (0xb2f840), by the address of its first packet. A draw's
 * targets are those of the last SetTargets call the PM4 stream passed (the submit order rule). */
typedef struct NdgiTakeoverTargets {
    uint64_t cmdptr;
    uint32_t rt_count;
    uint32_t rt[8][16];
    uint32_t has_depth;
    uint32_t depth[13];
} NdgiTakeoverTargets;
void gow3_ndgi_takeover_targets(const NdgiTakeoverTargets* targets);

/* NDGI/PM4 parity (GOW3_NDGI_PARITY, step 3 of the study): every NDGI draw of a short window,
 * keyed by the Gnmx draw command buffer's write pointer at the draw call (its packets follow
 * from there). The GPU library matches it with the PM4 draw packet at or after that address and
 * compares the registers the PM4 path decoded with what the NDGI state gives. */
typedef struct {
    uint32_t texture_kind[NDGI_SHADOW_SLOTS];
    uint32_t textures[NDGI_SHADOW_SLOTS][8];
    uint32_t sampler_mask;
    uint32_t samplers[NDGI_SHADOW_SLOTS][4];
    uint32_t cb_mask;
    uint32_t cbs[NDGI_SHADOW_SLOTS][4];
    /* Mesh-style resource block (0xb31740: constants, buffer addresses, descriptors in frame
     * memory, bound as a user-data pointer) set for this stage since the previous draw. */
    uint32_t block_set, block_buffers, block_textures, block_constants, block_mode;
    uint64_t block_extra;                 /* mode 3: the second user-data pointer */
    uint8_t block_tex_kind[32];           /* NDGI resource kind of each block texture (1, 2, 3) */
    uint32_t block_bytes;                 /* expected contents (0: too large or unreadable) */
    uint8_t block[NDGI_BLOCK_BYTES];      /* as 0xb31740 lays it out */
    uint32_t block_vsharps[NDGI_BLOCK_BUFFERS][4]; /* the buffer objects' V#s */
} NdgiParityStage;

typedef struct NdgiParityJob {
    uint64_t cmdptr;          /* Gnmx draw command buffer write pointer at the draw call */
    uint64_t caller;          /* return address of the NDGI draw call */
    NdgiShadowShader vs, ps;
    NdgiParityStage vs_res, ps_res;
    uint32_t blend[8], depth[8], raster[8];
    uint32_t rt_count;
    uint32_t rt[8][16];
    uint32_t primitive_type;
    uint32_t ps_disabled;     /* the bound pixel shader is an empty one: NDGI unbinds it (0xb2b040) */
    uint32_t rt_age_ms;       /* since this context's last SetTargets (~0u: none seen) */
    uint64_t ctx;
    uint32_t seq;             /* call order of draws and SetTargets calls */
    uint32_t rt_source;       /* 0 none seen, 1 this context's SetTargets */
} NdgiParityJob;

/* A SetTargets call (0xb2f840) around the parity window. */
typedef struct NdgiParityTargets {
    uint32_t seq, count;
    uint64_t ctx, caller, cmdptr;
    uint32_t rt0;             /* CB_COLOR_BASE word of target 0 (0: none) */
    uint32_t depth;           /* word 2 of the depth target (0: none) */
} NdgiParityTargets;
void gow3_ndgi_parity_targets(const NdgiParityTargets* targets);
/* A context closed (0xb3ac80): its command buffer segment goes on the submit list (0xb500a0). */
typedef struct NdgiParitySegment {
    uint64_t begin, end, ctx, key;    /* key: ctx +0xe890, stored with the submit entry */
    uint32_t flag, seq;               /* flag: ctx +0xe87c; seq: call order */
} NdgiParitySegment;
void gow3_ndgi_parity_segment(const NdgiParitySegment* segment);

void gow3_ndgi_parity_submit(const NdgiParityJob *job);

/* A compute dispatch in the parity window. */
typedef struct NdgiParityDispatch {
    uint64_t cmdptr, caller;
    uint32_t entry;                 /* 0xb2c540, 0xb2c400 (compute context), 0xb30340 (graphics) */
    uint32_t dim[3];
    uint64_t cs;                    /* Gnmx CS struct (0: not known for this entry) */
    uint32_t srt_start, srt_dwords; /* the user SRT the context binds (dwords 0: none) */
    uint32_t srt[16];               /* as passed to 0xb2c390 */
} NdgiParityDispatch;
void gow3_ndgi_parity_dispatch(const NdgiParityDispatch *dispatch);
/* Any NDGI call on a known context in the window: where its command buffer stood (the last call
 * before a PM4 draw without a draw record names the path that drew it). */
void gow3_ndgi_parity_call(uint64_t cmdptr, uint32_t entry, uint64_t caller);

#ifdef __cplusplus
}
#endif
