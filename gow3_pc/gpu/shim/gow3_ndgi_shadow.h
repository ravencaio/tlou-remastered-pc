/* NDGI shadow draw (12 Dec 2026): one draw captured from the engine's render API (NDGI) by the
 * game-side hooks (src/runtime_ndgi_snapshot.c) and redrawn by a separate mini-backend in the GPU
 * library (video_core/renderer_vulkan/gow3_ndgi_shadow.cpp) from this record alone: shaders
 * translated from their Gnmx structs, descriptors laid out from their input usage slots, constants
 * and geometry from the copies below. Only the sampled images come from the current renderer
 * (GPU-written render targets, looked up by their T#). Step 2 of tlou-renderer/ndgi/FEASIBILITY.md.
 * C layout: included by C and C++. */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NDGI_SHADOW_SLOTS = 16,
    NDGI_SHADOW_SHADER_BYTES = 0x200,
    NDGI_SHADOW_DATA_BYTES = 4096,
    NDGI_SHADOW_ELEMENTS = 8,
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
    uint32_t bytes;         /* bytes copied to data */
    uint8_t data[NDGI_SHADOW_DATA_BYTES];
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
    NdgiShadowShader vs, ps;
    NdgiShadowStage vs_res, ps_res;
    float viewport[6];        /* scale xyz, offset xyz */
    uint32_t blend[8], depth[8], raster[8];
    uint32_t rt_count;
    uint32_t rt[8][16];       /* Gnm::RenderTarget: CB_COLOR registers, size in word 15 */
    uint32_t primitive_type;  /* Gnm primitive type */
    uint32_t index_size;      /* 2 or 4; 0: not indexed */
    uint32_t index_count, first_index;
    uint8_t indices[NDGI_SHADOW_DATA_BYTES];
    uint32_t element_count;
    NdgiShadowElement elements[NDGI_SHADOW_ELEMENTS];
    uint64_t vertex_base;     /* guest address of vertex_data */
    uint32_t vertex_bytes;
    uint8_t vertex_data[NDGI_SHADOW_DATA_BYTES];
} NdgiShadowJob;

/* GPU library: queues a copy of the job for the next draw of the same pixel shader on the GPU
 * recording thread. */
void gow3_ndgi_shadow_submit(const NdgiShadowJob* job);

#ifdef __cplusplus
}
#endif
