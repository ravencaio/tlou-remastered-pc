/* NDGI draw snapshot (see runtime_ndgi_trace.h): the complete state of a draw as the engine's
 * render API holds it, taken from the cached device context and the calls before the draw, with
 * no command-stream decoding. The step-2 check of tlou-renderer/ndgi/FEASIBILITY.md: everything a
 * backend needs to redo the draw must be here, and match what the PM4 path sees for the same draw
 * (GOW3_TRACE_PS=<hash> in the renderer). Layouts from TLOUDecomp (unk/render.h,
 * ndgi-orbis-device-context.cpp, cached-device-context.cpp). */
#include "runtime_ndgi_trace.h"
#include "gpu/shim/gow3_ndgi_shadow.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

enum {
    kSetVs = 0xb4c540, kSetPs = 0xb4c580,
    kSetTargets = 0xb2f840,   /* (ctx, count, ppSurfaces, ppDepth, slice) */
    kSetIndexBuffer = 0xb2f670, /* (ctx, handle, format, offset) */
    kSetVertexBuffer = 0xb2f490, /* (ctx, layout, -, buffer, stride, -, offset, count) */
    kSetPrimitive = 0xb2f710, /* (ctx, index) */
    kSetStages = 0xb32920,    /* (ctx, index) */
    kDraw = 0xb301c0,         /* (ctx, count, a, b) */
};

/* Cached device context (Unk_GfxContext) members. */
enum {
    kCtxViewportScale = 0xe8a8, kCtxBlend = 0xe8d8, kCtxBlendFactor = 0xe8e0, kCtxDepth = 0xe8f0,
    kCtxStencilRef = 0xe8f8, kCtxRaster = 0xe900, kCtxVsCbs = 0xe908, kCtxPsCbs = 0xe988,
    kCtxVsSamplers = 0xea08, kCtxPsSamplers = 0xea88, kCtxVsTextures = 0xeb08,
    kCtxPsTextures = 0xef08, kCtxVs = 0xf308, kCtxPs = 0xf310,
};

typedef struct {
    _Atomic uint64_t ctx;
    uint32_t rt_count;
    uint8_t rt[8][0x40];
    int has_depth;
    uint8_t depth[0x34];
    int32_t slice;
    uint64_t ib_handle;
    uint32_t ib_format, ib_offset;
    uint64_t vb_layout, vb_buffer;
    uint32_t vb_stride, vb_offset, vb_count;
    uint32_t primitive, stages;
} CtxState;

/* Contexts are created per job and frame (~150 per frame): a direct-mapped table whose entry a
 * new context takes over. Its state calls come right before its draws on the same thread. */
enum { kContexts = 4096 };
static CtxState contexts[kContexts];
static uint64_t wanted_hash;
static uint64_t open_ms;
static int remaining;
static _Atomic uint64_t target_shader; /* the Gnmx shader struct whose hash matched */
static atomic_flag writing = ATOMIC_FLAG_INIT;
static FILE *out;
static int shadow_mode;   /* GOW3_NDGI_SHADOW: hand the draws to the GPU library's mini-backend */
static const unsigned char *game_image;

/* Game helpers (SysV), called on the game thread inside the hook. */
typedef __attribute__((sysv_abi)) uint32_t (*GetFormatFn)(uint32_t format);             /* 0xb282a0 */
typedef __attribute__((sysv_abi)) void (*BuildVSharpFn)(void *out, uint64_t addr, uint32_t format,
                                                        uint32_t stride, uint32_t count); /* 0xdde540 */
typedef __attribute__((sysv_abi)) const uint32_t *(*BufferDescFn)(void *const *handle); /* 0xb43550 */
typedef __attribute__((sysv_abi)) uint32_t (*PrimitiveTypeFn)(int32_t index);           /* 0xb284f0 */

static uint64_t now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
#endif
}

int runtime_ndgi_snapshot_wanted(void) {
    const char *env = getenv("GOW3_NDGI_SNAPSHOT");
    const char *shadow = getenv("GOW3_NDGI_SHADOW");
    return (env && *env) || (shadow && *shadow);
}

void runtime_ndgi_snapshot_start(const unsigned char *image) {
    game_image = image;
    const char *env = getenv("GOW3_NDGI_SNAPSHOT");
    const char *shadow = getenv("GOW3_NDGI_SHADOW");
    if (shadow && *shadow) {
        env = shadow;
        shadow_mode = 1;
    }
    if (!env || !*env) return;
    char *end = NULL;
    wanted_hash = strtoull(env, &end, 16);
    double start_s = 0;
    remaining = 1;
    if (end && *end == ':') start_s = strtod(end + 1, &end);
    if (end && *end == ':') remaining = atoi(end + 1);
    if (remaining <= 0) remaining = 1;
    open_ms = now_ms() + (uint64_t)(start_s * 1000.0);
    printf("NDGI %s: %d draw(s) with pixel shader %08llx from %.1f s on\n",
           shadow_mode ? "shadow" : "snapshot", remaining,
           (unsigned long long)wanted_hash, start_s);
    fflush(stdout);
}

static CtxState *state_of(uint64_t ctx, int claim) {
    CtxState *st = &contexts[((ctx >> 7) ^ (ctx >> 19)) & (kContexts - 1)];
    if (atomic_load_explicit(&st->ctx, memory_order_acquire) == ctx) return st;
    if (!claim) return NULL;
    memset((char *)st + sizeof(st->ctx), 0, sizeof(*st) - sizeof(st->ctx));
    atomic_store_explicit(&st->ctx, ctx, memory_order_release);
    return st;
}

static const uint8_t *gnmx_shader(uint64_t handle) {
    if (!handle) return NULL;
    const uint8_t *obj = *(const uint8_t *const *)(uintptr_t)handle;
    return obj ? *(const uint8_t *const *)obj : NULL;
}

static uint64_t shader_code(const uint8_t *s) {
    const uint32_t lo = *(const uint32_t *)(s + 8), hi = *(const uint32_t *)(s + 0xc);
    return ((uint64_t)lo | (uint64_t)(hi & 0xff) << 32) << 8;
}

static uint64_t shader_hash(const uint8_t *s) {
    const uint32_t *words = (const uint32_t *)(uintptr_t)shader_code(s);
    const unsigned char *info = NULL;
    if (words[0] == 0xBEEB03FFu && !memcmp(words + (words[1] + 1) * 2, "OrbShdr", 7))
        info = (const unsigned char *)(words + (words[1] + 1) * 2);
    for (unsigned i = 0; !info && i < 0x4000; ++i)
        if (!memcmp(words + i, "OrbShdr", 7)) info = (const unsigned char *)(words + i);
    uint64_t hash = 0;
    if (info) memcpy(&hash, info + 16, 8);
    return hash;
}

static void hex_words(const char *label, const void *p, unsigned words) {
    const uint32_t *w = (const uint32_t *)p;
    fprintf(out, "  %s:", label);
    for (unsigned i = 0; i < words; ++i) fprintf(out, " %08x", w[i]);
    fputc('\n', out);
}

/* T# (8 dwords; layout as AmdGpu::Image in the GPU library). */
static void print_tsharp(const char *label, const uint64_t *q) {
    const uint64_t base = (q[0] & ((1ull << 38) - 1)) << 8;
    fprintf(out, "  %s: T# %#llx %llux%llu pitch %llu levels %llu-%llu format %llu/%llu tiling %llu type %llu\n",
            label, (unsigned long long)base, (unsigned long long)(q[1] & 0x3fff) + 1,
            (unsigned long long)((q[1] >> 14) & 0x3fff) + 1, (unsigned long long)((q[2] >> 13) & 0x3fff) + 1,
            (unsigned long long)((q[1] >> 44) & 0xf), (unsigned long long)((q[1] >> 48) & 0xf),
            (unsigned long long)((q[0] >> 52) & 0x3f), (unsigned long long)((q[0] >> 58) & 0xf),
            (unsigned long long)((q[1] >> 52) & 0x1f), (unsigned long long)((q[1] >> 60) & 0xf));
    hex_words("   words", q, 8);
}

/* V# (4 dwords): base 44 bits, stride 14 bits at 48, records in dword 2. */
static void print_vsharp(const char *label, const void *p, int data_bytes) {
    const uint64_t *q = (const uint64_t *)p;
    const uint32_t *w = (const uint32_t *)p;
    const uint64_t base = q[0] & ((1ull << 44) - 1);
    const unsigned stride = (unsigned)((q[0] >> 48) & 0x3fff);
    fprintf(out, "  %s: V# %#llx stride %u records %u (%08x %08x %08x %08x)\n", label,
            (unsigned long long)base, stride, w[2], w[0], w[1], w[2], w[3]);
    if (data_bytes > 0 && base) {
        unsigned bytes = stride ? stride * w[2] : w[2];
        if (bytes > (unsigned)data_bytes) bytes = (unsigned)data_bytes;
        const float *f = (const float *)(uintptr_t)base;
        for (unsigned i = 0; i < bytes / 16; ++i)
            fprintf(out, "     [%2u] %12.6g %12.6g %12.6g %12.6g\n", i, f[i * 4], f[i * 4 + 1], f[i * 4 + 2],
                    f[i * 4 + 3]);
    }
}

/* Gnmx shader: dword 0 bits 24-31 input usage slot count; VS regs +8..+0x27 then slots at +0x28,
 * PS regs +8..+0x37 then slots at +0x3c (ndgi-orbis-device-context.cpp sub_0b32430 / sub_0b325c0). */
static void print_shader(const char *label, uint64_t handle, int pixel) {
    const uint8_t *s = gnmx_shader(handle);
    if (!s) {
        fprintf(out, "%s: none\n", label);
        return;
    }
    const unsigned slots = s[3];
    fprintf(out, "%s: hash %08llx code %#llx, %u input usage slots\n", label,
            (unsigned long long)shader_hash(s), (unsigned long long)shader_code(s), slots);
    hex_words("regs", s, pixel ? 0x3c / 4 : 0x28 / 4);
    const uint8_t *u = s + (pixel ? 0x3c : 0x28);
    static const char *const kinds[] = {
        [0x00] = "resource", [0x01] = "sampler", [0x02] = "const buffer", [0x03] = "vertex buffer",
        [0x04] = "rw resource", [0x0a] = "srt", [0x12] = "fetch shader ptr",
        [0x13] = "resource table ptr", [0x15] = "sampler table ptr", [0x16] = "const buffer table ptr",
        [0x17] = "vertex buffer table ptr", [0x1b] = "extended user data ptr",
    };
    for (unsigned i = 0; i < slots; ++i, u += 4) {
        const char *kind = u[0] < sizeof(kinds) / sizeof(*kinds) && kinds[u[0]] ? kinds[u[0]] : "?";
        fprintf(out, "  slot %2u: usage %#04x %-24s api slot %3u -> user data s[%2u] (%u dwords)\n", i, u[0], kind,
                u[1], u[2], (u[3] & 1) ? 8 : 4);
    }
    if (!pixel) {
        const uint8_t *obj = *(const uint8_t *const *)(uintptr_t)handle;
        fprintf(out, "  fetch shader %#llx modifier %#x\n",
                (unsigned long long)*(const uint64_t *)(obj + 8), *(const uint32_t *)(obj + 0x10));
    }
}

/* Ndgi_BindRes: kind in bits 0-1; kind 1: +8 points at a 16-byte descriptor, kinds 2/3: at 32. */
static void print_textures(const char *label, uint64_t ctx, unsigned offset) {
    const uint64_t *table = (const uint64_t *)(uintptr_t)(ctx + offset);
    for (unsigned i = 0; i < 16; ++i) {
        const uint8_t *r = (const uint8_t *)(uintptr_t)table[i];
        if (!r) continue;
        const uint32_t kind = *(const uint32_t *)r & 3;
        const int32_t index = *(const int32_t *)(r + 4);
        const void *desc = *(const void *const *)(r + 8);
        char name[48];
        snprintf(name, sizeof name, "%s texture %u (kind %u, index %d)", label, i, kind, index);
        if (!desc) {
            fprintf(out, "  %s: no descriptor\n", name);
        } else if (kind == 2 || kind == 3) {
            print_tsharp(name, (const uint64_t *)desc);
        } else {
            print_vsharp(name, desc, 0);
        }
    }
}

static void print_samplers(const char *label, uint64_t ctx, unsigned offset) {
    const uint64_t *table = (const uint64_t *)(uintptr_t)(ctx + offset);
    for (unsigned i = 0; i < 16; ++i) {
        if (!table[i]) continue;
        char name[32];
        snprintf(name, sizeof name, "%s sampler %u S#", label, i);
        hex_words(name, (const void *)(uintptr_t)table[i], 4);
    }
}

/* Constant buffer handles point at the buffer's V# (BufferAddress in the decomp reads its words). */
static void print_cbs(const char *label, uint64_t ctx, unsigned offset) {
    const uint64_t *table = (const uint64_t *)(uintptr_t)(ctx + offset);
    for (unsigned i = 0; i < 16; ++i) {
        if (!table[i]) continue;
        char name[32];
        snprintf(name, sizeof name, "%s constant buffer %u", label, i);
        print_vsharp(name, (const void *)(uintptr_t)table[i], 512);
    }
}

static void print_state_object(const char *label, uint64_t p) {
    if (!p) {
        fprintf(out, "  %s: none\n", label);
        return;
    }
    char name[48];
    snprintf(name, sizeof name, "%s %#llx", label, (unsigned long long)p);
    hex_words(name, (const void *)(uintptr_t)p, 8);
}

static void snapshot(uint64_t ctx, const uint64_t *saved, unsigned n) {
    CtxState *st = state_of(ctx, 0);
    const uint8_t *c = (const uint8_t *)(uintptr_t)ctx;
    fprintf(out, "=== NDGI draw %u: context %#llx, draw (count %llu, %#llx, %#llx) from %#llx\n", n,
            (unsigned long long)ctx, (unsigned long long)saved[21], (unsigned long long)saved[22],
            (unsigned long long)saved[23], (unsigned long long)saved[25]);
    print_shader("VS", *(const uint64_t *)(c + kCtxVs), 0);
    print_shader("PS", *(const uint64_t *)(c + kCtxPs), 1);
    fprintf(out, "Pixel shader resources:\n");
    print_textures("ps", ctx, kCtxPsTextures);
    print_samplers("ps", ctx, kCtxPsSamplers);
    print_cbs("ps", ctx, kCtxPsCbs);
    fprintf(out, "Vertex shader resources:\n");
    print_textures("vs", ctx, kCtxVsTextures);
    print_samplers("vs", ctx, kCtxVsSamplers);
    print_cbs("vs", ctx, kCtxVsCbs);
    fprintf(out, "Fixed function:\n");
    const float *vp = (const float *)(c + kCtxViewportScale);
    fprintf(out, "  viewport scale %g %g %g offset %g %g %g\n", vp[0], vp[1], vp[2], vp[3], vp[4], vp[5]);
    print_state_object("blend state", *(const uint64_t *)(c + kCtxBlend));
    const float *bf = (const float *)(c + kCtxBlendFactor);
    fprintf(out, "  blend factor %g %g %g %g\n", bf[0], bf[1], bf[2], bf[3]);
    print_state_object("depth state", *(const uint64_t *)(c + kCtxDepth));
    fprintf(out, "  stencil ref %u\n", *(const uint32_t *)(c + kCtxStencilRef));
    print_state_object("raster state", *(const uint64_t *)(c + kCtxRaster));
    if (!st) {
        fprintf(out, "  (no tracked state for this context)\n");
        return;
    }
    fprintf(out, "  primitive index %u, stage configuration index %u\n", st->primitive, st->stages);
    fprintf(out, "Render targets: %u (slice %d)\n", st->rt_count, st->slice);
    for (unsigned i = 0; i < st->rt_count && i < 8; ++i) {
        const uint32_t *w = (const uint32_t *)st->rt[i];
        fprintf(out, "  rt%u: base %#llx\n", i, (unsigned long long)w[0] << 8);
        hex_words("   regs", w, 16);
    }
    if (st->has_depth) {
        const uint32_t *w = (const uint32_t *)st->depth;
        hex_words("depth target", w, 13);
    }
    fprintf(out, "Index buffer: format %#x offset %u\n", st->ib_format, st->ib_offset);
    if (st->ib_handle) print_vsharp("ib", (const void *)(uintptr_t)st->ib_handle, 0);
    if (st->ib_handle) {
        const uint64_t base = *(const uint64_t *)(uintptr_t)st->ib_handle & ((1ull << 44) - 1);
        const uint16_t *idx = (const uint16_t *)(uintptr_t)(base + st->ib_offset);
        fprintf(out, "  first indices: %u %u %u %u %u %u\n", idx[0], idx[1], idx[2], idx[3], idx[4], idx[5]);
    }
    fprintf(out, "Vertex buffer: stride %u offset %u count %d\n", st->vb_stride, st->vb_offset, (int)st->vb_count);
    if (st->vb_buffer) print_vsharp("vb", (const void *)(uintptr_t)st->vb_buffer, 64);
    if (st->vb_layout) {
        const uint8_t *layout = (const uint8_t *)(uintptr_t)st->vb_layout;
        const unsigned count = *(const uint32_t *)layout;
        const uint8_t *e = *(const uint8_t *const *)(layout + 8);
        for (unsigned i = 0; i < count && i < 16; ++i, e += 0x28)
            fprintf(out, "  element %u: user data slot %u ndgi format %u stream %u offset %u\n", i,
                    *(const uint32_t *)(e + 0xc), *(const uint32_t *)(e + 0x10), *(const uint32_t *)(e + 0x14),
                    *(const uint32_t *)(e + 0x18));
    }
    fflush(out);
}

static void copy_buffer(NdgiShadowBuffer *b, const void *vsharp) {
    memcpy(b->words, vsharp, 16);
    const uint64_t base = *(const uint64_t *)vsharp & ((1ull << 44) - 1);
    const unsigned stride = (unsigned)((*(const uint64_t *)vsharp >> 48) & 0x3fff);
    uint64_t bytes = stride ? (uint64_t)stride * b->words[2] : b->words[2];
    if (bytes > NDGI_SHADOW_DATA_BYTES) bytes = NDGI_SHADOW_DATA_BYTES;
    b->bytes = base ? (uint32_t)bytes : 0;
    if (b->bytes) memcpy(b->data, (const void *)(uintptr_t)base, b->bytes);
}

static void job_shader(NdgiShadowShader *out_shader, uint64_t handle, int vertex) {
    const uint8_t *s = gnmx_shader(handle);
    if (!s) return;
    out_shader->code = shader_code(s);
    out_shader->hash = shader_hash(s);
    memcpy(out_shader->gnmx, s, NDGI_SHADOW_SHADER_BYTES);
    if (vertex) {
        const uint8_t *obj = *(const uint8_t *const *)(uintptr_t)handle;
        out_shader->fetch_shader = *(const uint64_t *)(obj + 8);
    }
}

static void job_stage(NdgiShadowStage *st, uint64_t ctx, unsigned textures, unsigned samplers, unsigned cbs) {
    const uint64_t *tex = (const uint64_t *)(uintptr_t)(ctx + textures);
    for (unsigned i = 0; i < NDGI_SHADOW_SLOTS; ++i) {
        const uint8_t *r = (const uint8_t *)(uintptr_t)tex[i];
        if (!r) continue;
        const uint32_t kind = *(const uint32_t *)r & 3;
        const void *desc = *(const void *const *)(r + 8);
        if (!desc) continue;
        if (kind == 2 || kind == 3) {
            st->texture_kind[i] = 2;
            memcpy(st->textures[i], desc, 32);
        } else if (kind == 1) {
            st->texture_kind[i] = 1;
            memcpy(st->textures[i], desc, 16);
            copy_buffer(&st->texture_buffers[i], desc);
        }
    }
    const uint64_t *smp = (const uint64_t *)(uintptr_t)(ctx + samplers);
    for (unsigned i = 0; i < NDGI_SHADOW_SLOTS; ++i) {
        if (!smp[i]) continue;
        st->sampler_mask |= 1u << i;
        memcpy(st->samplers[i], (const void *)(uintptr_t)smp[i], 16);
    }
    const uint64_t *cb = (const uint64_t *)(uintptr_t)(ctx + cbs);
    for (unsigned i = 0; i < NDGI_SHADOW_SLOTS; ++i) {
        if (!cb[i]) continue;
        st->cb_mask |= 1u << i;
        copy_buffer(&st->cbs[i], (const void *)(uintptr_t)cb[i]);
    }
}

static void submit_job(uint64_t ctx, const uint64_t *saved) {
    static NdgiShadowJob job;   /* one at a time (the writing flag); the GPU library copies it */
    static uint64_t sequence;
    CtxState *st = state_of(ctx, 0);
    if (!st || !game_image) return;
    memset(&job, 0, sizeof(job));
    job.sequence = ++sequence;
    const uint8_t *c = (const uint8_t *)(uintptr_t)ctx;
    job_shader(&job.vs, *(const uint64_t *)(c + kCtxVs), 1);
    job_shader(&job.ps, *(const uint64_t *)(c + kCtxPs), 0);
    job_stage(&job.vs_res, ctx, kCtxVsTextures, kCtxVsSamplers, kCtxVsCbs);
    job_stage(&job.ps_res, ctx, kCtxPsTextures, kCtxPsSamplers, kCtxPsCbs);
    memcpy(job.viewport, c + kCtxViewportScale, sizeof(job.viewport));
    const uint64_t blend = *(const uint64_t *)(c + kCtxBlend), depth = *(const uint64_t *)(c + kCtxDepth),
                   raster = *(const uint64_t *)(c + kCtxRaster);
    if (blend) memcpy(job.blend, (const void *)(uintptr_t)blend, 32);
    if (depth) memcpy(job.depth, (const void *)(uintptr_t)depth, 32);
    if (raster) memcpy(job.raster, (const void *)(uintptr_t)raster, 32);
    job.rt_count = st->rt_count;
    memcpy(job.rt, st->rt, sizeof(job.rt));
    job.primitive_type = ((PrimitiveTypeFn)(uintptr_t)(game_image + 0xb284f0))((int32_t)st->primitive);
    /* Draw (0xb301c0): (ctx, index count, first index, -) on the bound index buffer. */
    job.index_count = (uint32_t)saved[21];
    job.first_index = (uint32_t)saved[22];
    if (st->ib_handle) {
        job.index_size = st->ib_format == 0x39 ? 2 : 4;
        const uint64_t base = *(const uint64_t *)(uintptr_t)st->ib_handle & ((1ull << 44) - 1);
        uint64_t bytes = (uint64_t)(job.first_index + job.index_count) * job.index_size;
        if (bytes > sizeof(job.indices)) bytes = sizeof(job.indices);
        memcpy(job.indices, (const void *)(uintptr_t)(base + st->ib_offset), bytes);
    }
    /* Vertex elements: the V#s the binder (0xb2f490) builds, with the game's own helpers. */
    if (st->vb_layout && st->vb_buffer) {
        const uint8_t *layout = (const uint8_t *)(uintptr_t)st->vb_layout;
        const unsigned count = *(const uint32_t *)layout;
        const uint8_t *e = *(const uint8_t *const *)(layout + 8);
        void *buffer = (void *)(uintptr_t)st->vb_buffer;
        const uint32_t *desc = ((BufferDescFn)(uintptr_t)(game_image + 0xb43550))(&buffer);
        const uint64_t base = (*(const uint64_t *)(uintptr_t)st->vb_buffer & ((1ull << 44) - 1)) + st->vb_offset;
        uint32_t size = desc[0] - st->vb_offset;
        if (st->vb_count != 0xffffffffu) size = st->vb_stride * st->vb_count;
        job.vertex_base = base;
        job.vertex_bytes = size < NDGI_SHADOW_DATA_BYTES ? size : NDGI_SHADOW_DATA_BYTES;
        memcpy(job.vertex_data, (const void *)(uintptr_t)base, job.vertex_bytes);
        for (unsigned i = 0; i < count && i < NDGI_SHADOW_ELEMENTS; ++i, e += 0x28) {
            const uint32_t format = ((GetFormatFn)(uintptr_t)(game_image + 0xb282a0))(*(const uint32_t *)(e + 0x10));
            const uint64_t addr = base + *(const uint32_t *)(e + 0x18);
            job.elements[i].user_data_slot = *(const uint32_t *)(e + 0xc);
            ((BuildVSharpFn)(uintptr_t)(game_image + 0xdde540))(job.elements[i].vsharp, addr, format, st->vb_stride,
                                                                 st->vb_stride ? size / st->vb_stride : size);
        }
        job.element_count = count < NDGI_SHADOW_ELEMENTS ? count : NDGI_SHADOW_ELEMENTS;
    }
    gow3_ndgi_shadow_submit(&job);
}

void runtime_ndgi_snapshot_call(uint32_t entry, const uint64_t *saved) {
    if (!wanted_hash || remaining <= 0) return;
    const uint64_t ctx = saved[20];
    switch (entry) {
    case kSetPs: {
        if (atomic_load_explicit(&target_shader, memory_order_relaxed)) return;
        const uint8_t *s = gnmx_shader(saved[21]);
        if (s && (shader_hash(s) & 0xffffffffu) == (wanted_hash & 0xffffffffu))
            atomic_store(&target_shader, (uint64_t)(uintptr_t)s);
        return;
    }
    case kSetTargets: {
        CtxState *st = state_of(ctx, 1);
        if (!st) return;
        const uint32_t count = (uint32_t)saved[21];
        const uint64_t *surfaces = (const uint64_t *)(uintptr_t)saved[22];
        const uint64_t *depth = (const uint64_t *)(uintptr_t)saved[23];
        st->rt_count = count > 8 ? 8 : count;
        for (unsigned i = 0; i < st->rt_count; ++i) {
            const uint64_t h = surfaces ? surfaces[i] : 0;
            const void *rt = h ? *(const void *const *)(uintptr_t)h : NULL;
            if (rt) memcpy(st->rt[i], rt, 0x40);
            else memset(st->rt[i], 0, 0x40);
        }
        st->has_depth = depth != NULL;
        if (depth) memcpy(st->depth, (const void *)(uintptr_t)*depth, 0x34);
        st->slice = (int32_t)saved[19];
        return;
    }
    case kSetIndexBuffer: {
        CtxState *st = state_of(ctx, 1);
        if (!st) return;
        st->ib_handle = saved[21];
        st->ib_format = (uint32_t)saved[22];
        st->ib_offset = (uint32_t)saved[23];
        return;
    }
    case kSetVertexBuffer: {
        CtxState *st = state_of(ctx, 1);
        if (!st) return;
        st->vb_layout = saved[21];
        st->vb_buffer = saved[23];
        st->vb_stride = (uint32_t)saved[19];
        st->vb_offset = (uint32_t)saved[26];   /* stack arguments above the return address */
        st->vb_count = (uint32_t)saved[27];
        return;
    }
    case kSetPrimitive: {
        CtxState *st = state_of(ctx, 1);
        if (st) st->primitive = (uint32_t)saved[21];
        return;
    }
    case kSetStages: {
        CtxState *st = state_of(ctx, 1);
        if (st) st->stages = (uint32_t)saved[21];
        return;
    }
    case kDraw: {
        const uint64_t target = atomic_load_explicit(&target_shader, memory_order_relaxed);
        if (!target || now_ms() < open_ms) return;
        const uint8_t *ps = gnmx_shader(*(const uint64_t *)(uintptr_t)(ctx + kCtxPs));
        if ((uint64_t)(uintptr_t)ps != target) return;
        if (atomic_flag_test_and_set(&writing)) return;
        if (shadow_mode && remaining > 0) {
            submit_job(ctx, saved);
            --remaining;
        } else if (remaining > 0) {
            if (!out) {
                const char *path = getenv("GOW3_NDGI_SNAPSHOT_FILE");
                out = fopen(path && *path ? path : "ndgi-snapshot.txt", "w");
            }
            if (out) {
                static unsigned n;
                snapshot(ctx, saved, ++n);
                if (--remaining == 0) {
                    fclose(out);
                    out = NULL;
                    printf("NDGI snapshot: written (%u draws)\n", n);
                    fflush(stdout);
                }
            }
        }
        atomic_flag_clear(&writing);
        return;
    }
    default:
        return;
    }
}
