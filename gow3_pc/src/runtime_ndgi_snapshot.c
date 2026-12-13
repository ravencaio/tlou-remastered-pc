/* NDGI draw snapshot (see runtime_ndgi_trace.h): the complete state of a draw as the engine's
 * render API holds it, taken from the cached device context and the calls before the draw, with
 * no command-stream decoding. The step-2 check of tlou-renderer/ndgi/FEASIBILITY.md: everything a
 * backend needs to redo the draw must be here, and match what the PM4 path sees for the same draw
 * (GOW3_TRACE_PS=<hash> in the renderer). Layouts from TLOUDecomp (unk/render.h,
 * ndgi-orbis-device-context.cpp, cached-device-context.cpp). */
#include "runtime.h"
#include "runtime_ndgi_trace.h"
#include "gpu/shim/gow3_ndgi_shadow.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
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
    /* Resource blocks (0xb31740 with the Gnmx stage: 1 PS, 2 VS). */
    kBlockVs = 0xb31930,      /* (ctx, buffers, n, textures, n, constants, n, extra, mode) */
    kBlockPs = 0xb31980,      /* (ctx, buffers, n, textures, n, extra, mode) */
    /* Compute contexts (the argument points at the Gnmx compute context). */
    kSetCsSrt = 0xb2c390,     /* (cctx, data, bytes): copied into the CS user data */
    kDispatch = 0xb2c540,     /* (cctx, x, y, z, label) */
    kDispatchLabel = 0xb2c400, /* (cctx, x, y, z, &label) */
    kDispatchGfx = 0xb30340,  /* (ctx, x, y, z, &label): on a graphics context */
    kClose = 0xb3ac80,        /* (ctx): the segment [ctx+0, ctx+0x10) goes on the submit list */
    /* Gnmx user data (gnmx = ctx + 0x2e8, stage, data, dwords); called by 0xb31740 to bind a
     * resource block (the call returns into [kBlockBuild, kBlockVs)). */
    kSetUserData = 0xdd3670, kBlockBuild = 0xb31740,
};

/* Gnmx compute context members (behind the compute context argument). */
enum { kCcCmdptr = 0x20, kCcShader = 0x1ae8, kCcSrtStart = 0x1af8, kCcSrtDwords = 0x1afc };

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
    NdgiParityStage block_vs, block_ps;   /* only the block_* fields */
    uint32_t srt_dwords[2], srt[2][16];   /* user data set by 0xdd3670: [0] VS, [1] PS */
    /* The last block's layout per stage (0xb31740's arguments): bytes, constants, buffers and
     * each buffer's V# size. */
    uint32_t blk_bytes[2], blk_constants[2], blk_buffers[2];
    uint32_t blk_buffer_bytes[2][NDGI_BLOCK_BUFFERS];
    uint64_t rt_ms;                       /* when SetTargets was last called */
    uint32_t rt_source;                   /* see NdgiParityJob */
} CtxState;

/* Contexts are created per job and frame (~150 per frame): a direct-mapped table whose entry a
 * new context takes over. Its state calls come right before its draws on the same thread. */
enum { kContexts = 4096 };
static CtxState contexts[kContexts];
static uint64_t wanted_hash;
static uint64_t open_ms;
static int remaining;
static _Atomic uint64_t target_shader; /* the Gnmx shader struct whose hash matched */
/* GOW3_NDGI_TAKEOVER=<ps hash>[,<ps hash>...][:check]: every draw of these pixel shaders goes to
 * the GPU library's mini-backend, which draws it in place of the PM4 draw. */
enum { kTakeoverShaders = 32 };
static int takeover_mode;
static int takeover_all;   /* "*": every draw (GOW3_NDGI_TAKEOVER=*:list finds what the backend can take) */
static unsigned takeover_count;
static uint64_t takeover_hashes[kTakeoverShaders];
static _Atomic uint64_t takeover_shaders[kTakeoverShaders]; /* their Gnmx shader structs */
static atomic_flag writing = ATOMIC_FLAG_INIT;
static FILE *out;
static int shadow_mode;   /* GOW3_NDGI_SHADOW: hand the draws to the GPU library's mini-backend */
static const unsigned char *game_image;
static int parity_mode;          /* GOW3_NDGI_PARITY */
static uint64_t parity_close_ms;
static _Atomic unsigned parity_dispatches;
static _Atomic uint32_t parity_seq;   /* call order of draws and SetTargets */
/* The SRT 0xb2c390 bound last on this thread (it comes right before the dispatch). */
static _Thread_local struct { uint64_t cctx; uint32_t dwords; uint32_t data[16]; } last_srt;
static _Atomic unsigned parity_jobs;

/* Game helpers (SysV), called on the game thread inside the hook. */
typedef __attribute__((sysv_abi)) uint32_t (*GetFormatFn)(uint32_t format);             /* 0xb282a0 */
typedef __attribute__((sysv_abi)) void (*BuildVSharpFn)(void *out, uint64_t addr, uint32_t format,
                                                        uint32_t stride, uint32_t count); /* 0xdde540 */
typedef __attribute__((sysv_abi)) const uint32_t *(*BufferDescFn)(void *const *handle); /* 0xb43550 */
typedef __attribute__((sysv_abi)) uint32_t (*PrimitiveTypeFn)(int32_t index);           /* 0xb284f0 */
typedef __attribute__((sysv_abi)) void (*MemoryTypeFn)(void *desc, uint32_t type);     /* 0xdde5d0, 0xe08d30 */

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
    const char *parity = getenv("GOW3_NDGI_PARITY");
    const char *takeover = getenv("GOW3_NDGI_TAKEOVER");
    return (env && *env) || (shadow && *shadow) || (parity && *parity) || (takeover && *takeover);
}

void runtime_ndgi_snapshot_start(const unsigned char *image) {
    game_image = image;
    const char *parity = getenv("GOW3_NDGI_PARITY");
    if (parity && *parity) {
        char *end = NULL;
        const double start_s = strtod(parity, &end);
        double window_ms = 60;
        if (end && *end == ':') window_ms = strtod(end + 1, NULL);
        parity_mode = 1;
        open_ms = now_ms() + (uint64_t)(start_s * 1000.0);
        parity_close_ms = open_ms + (uint64_t)window_ms;
        printf("NDGI parity: every draw from %.1f s on for %.0f ms\n", start_s, window_ms);
        fflush(stdout);
        return;
    }
    const char *takeover = getenv("GOW3_NDGI_TAKEOVER");
    if (takeover && *takeover) {
        const char *p = takeover;
        if (*p == '*') takeover_all = 1;
        while (!takeover_all && *p && *p != ':' && takeover_count < kTakeoverShaders) {
            char *end = NULL;
            takeover_hashes[takeover_count++] = strtoull(p, &end, 16) & 0xffffffffu;
            p = end && *end == ',' ? end + 1 : end;
            if (!end || (*end != ',' && *end != ':' && *end)) break;
        }
        takeover_mode = shadow_mode = 1;
        remaining = 1;
        wanted_hash = takeover_all ? 1 : takeover_hashes[0];
        printf("NDGI takeover: %u pixel shader(s), first %08llx\n", takeover_count,
               (unsigned long long)wanted_hash);
        fflush(stdout);
        return;
    }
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
    if (ctx < 0x10000) return NULL;   /* the empty table entries hold 0 */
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

/* Appends to the record's pool (16-byte aligned); returns the offset. The pool has room for every
 * buffer a record can hold (NDGI_SHADOW_POOL_BYTES). */
static uint32_t pool_put(NdgiShadowJob *job, const void *src, uint32_t bytes) {
    const uint32_t offset = job->pool_bytes;
    memcpy(job->pool + offset, src, bytes);
    job->pool_bytes += (bytes + 15u) & ~15u;
    return offset;
}

static void copy_buffer(NdgiShadowJob *job, NdgiShadowBuffer *b, const void *vsharp) {
    memcpy(b->words, vsharp, 16);
    const uint64_t base = *(const uint64_t *)vsharp & ((1ull << 44) - 1);
    const unsigned stride = (unsigned)((*(const uint64_t *)vsharp >> 48) & 0x3fff);
    uint64_t bytes = stride ? (uint64_t)stride * b->words[2] : b->words[2];
    if (bytes > NDGI_SHADOW_DATA_BYTES) bytes = NDGI_SHADOW_DATA_BYTES;
    /* Up to 4 KiB: a buffer near the end of its mapping gets the mapped part only. */
    while (base && bytes && !runtime_memory_is_mapped((uintptr_t)base, bytes))
        bytes = bytes > 0x1000 - (base & 0xfff) ? 0x1000 - (base & 0xfff) : (bytes > 16 ? bytes / 2 : 0);
    b->bytes = base ? (uint32_t)bytes : 0;
    if (b->bytes) b->offset = pool_put(job, (const void *)(uintptr_t)base, b->bytes);
}

/* Up to `bytes` from `base`, the mapped part only (as copy_buffer). */
static uint32_t copy_mapped(NdgiShadowJob *job, uint64_t base, uint64_t bytes, uint32_t *out_bytes) {
    /* A guest address (44 bits; -1 and other filler values wrap the mapped check). */
    if (base < 0x10000 || base >= (1ull << 44)) base = 0;
    while (base && bytes && !runtime_memory_is_mapped((uintptr_t)base, bytes))
        bytes = bytes > 0x1000 - (base & 0xfff) ? 0x1000 - (base & 0xfff) : (bytes > 16 ? bytes / 2 : 0);
    *out_bytes = base ? (uint32_t)bytes : 0;
    return *out_bytes ? pool_put(job, (const void *)(uintptr_t)base, *out_bytes) : 0;
}

/* The data of a V# (4 dwords) of the user data or the block's constants: a guest address, a
 * plausible stride and size, buffer type bits (word 3 bits 30-31 = 0, a destination select). */
static void copy_vsharp(NdgiShadowJob *job, NdgiSrtCopy *c, const uint32_t *v) {
    if (c->vsharps >= NDGI_SRT_VSHARPS) return;
    const uint64_t base = v[0] | (uint64_t)(v[1] & 0xfff) << 32;
    const uint32_t stride = (v[1] >> 16) & 0x3fff;
    const uint64_t bytes = stride ? (uint64_t)stride * v[2] : v[2];
    if (base < 0x100000000ull || stride > 256 || !bytes || bytes > NDGI_SRT_VSHARP_BYTES || (v[3] >> 30) != 0 ||
        (v[3] & 0xfff) == 0)
        return;
    const unsigned n = c->vsharps;
    /* (+ a slack: the hardware checks the record index only, an element read can pass the end) */
    c->vsharp_offset[n] = copy_mapped(job, base, bytes + NDGI_SRT_SLACK_BYTES, &c->vsharp_bytes[n]);
    if (!c->vsharp_bytes[n]) return;
    c->vsharp_base[n] = base;
    ++c->vsharps;
}

/* A stage's SRT targets (NdgiSrtCopy), from the block 0xb31740 built last for this stage. */
static void copy_srt(NdgiShadowJob *job, unsigned s, const CtxState *st) {
    NdgiSrtCopy *c = &job->srt_copy[s];
    /* V#s in the user data after the block pointer (at any dword: the layouts vary) */
    for (uint32_t k = 2; k + 4 <= job->srt_dwords[s]; ++k) {
        const uint32_t before = c->vsharps;
        copy_vsharp(job, c, &job->srt[s][k]);
        if (c->vsharps != before) k += 3;
    }
    if (job->srt_dwords[s] < 2 || !st->blk_bytes[s] || st->blk_bytes[s] > NDGI_BLOCK_BYTES) return;
    const uint64_t block = job->srt[s][0] | (uint64_t)job->srt[s][1] << 32;
    if (block < 0x10000 || block >= (1ull << 44) || !runtime_memory_is_mapped((uintptr_t)block, st->blk_bytes[s]))
        return;
    c->constants = st->blk_constants[s];
    c->buffers = st->blk_buffers[s];
    c->block_bytes = st->blk_bytes[s];
    c->block_offset = pool_put(job, (const void *)(uintptr_t)block, c->block_bytes);
    for (uint32_t i = 0; i < c->buffers; ++i) {
        uint64_t addr;
        memcpy(&addr, job->pool + c->block_offset + c->constants * 16u + i * 8u, 8);
        uint64_t bytes = st->blk_buffer_bytes[s][i];
        if (bytes > NDGI_SHADOW_DATA_BYTES) {
            bytes = NDGI_SHADOW_DATA_BYTES;
            ++c->truncated;
        }
        c->buffer_offset[i] = copy_mapped(job, addr, bytes, &c->buffer_bytes[i]);
    }
    /* V#s among the constants (bone and instance matrices) */
    for (uint32_t k = 0; k < c->constants; ++k)
        copy_vsharp(job, c, (const uint32_t *)(job->pool + c->block_offset + k * 16u));
    if (job->srt_dwords[s] >= 4) {
        const uint64_t extra = job->srt[s][2] | (uint64_t)job->srt[s][3] << 32;
        c->extra_offset = copy_mapped(job, extra, NDGI_SRT_EXTRA_BYTES, &c->extra_bytes);
    }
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

static void job_stage(NdgiShadowJob *job, NdgiShadowStage *st, uint64_t ctx, unsigned textures, unsigned samplers,
                      unsigned cbs) {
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
            copy_buffer(job, &st->texture_buffers[i], desc);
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
        copy_buffer(job, &st->cbs[i], (const void *)(uintptr_t)cb[i]);
    }
}

static void submit_job(uint64_t ctx, const uint64_t *saved) {
    /* Per thread: game workers draw in parallel (~1,700 mesh draws per frame from 6 threads); the
     * GPU library copies it. */
    /* ~1 MiB with the SRT copies: on the heap, per thread that draws (a static thread-local would
     * take that much in every thread of the process). */
    static _Thread_local NdgiShadowJob *job;
    if (!job && !(job = (NdgiShadowJob *)malloc(sizeof *job))) return;
    static _Atomic uint64_t sequence;
    const CtxState *shared = state_of(ctx, 0);
    if (!shared || !game_image) return;
    /* A copy: another thread's context can take the table entry over while this one is read. */
    static _Thread_local CtxState copy;
    copy = *shared;
    const CtxState *st = &copy;
    memset(job, 0, offsetof(NdgiShadowJob, pool));
    job->sequence = atomic_fetch_add(&sequence, 1) + 1;
    job->cmdptr = *(const uint64_t *)(uintptr_t)(ctx + 0x10);
    const uint8_t *c = (const uint8_t *)(uintptr_t)ctx;
    job_shader(&job->vs, *(const uint64_t *)(c + kCtxVs), 1);
    job_shader(&job->ps, *(const uint64_t *)(c + kCtxPs), 0);
    if (*(const uint64_t *)(c + kCtxPs))
        job->ps_disabled = (*(const uint8_t *const *)(uintptr_t)*(const uint64_t *)(c + kCtxPs))[0xc] != 0;
    job_stage(job, &job->vs_res, ctx, kCtxVsTextures, kCtxVsSamplers, kCtxVsCbs);
    job_stage(job, &job->ps_res, ctx, kCtxPsTextures, kCtxPsSamplers, kCtxPsCbs);
    memcpy(job->srt_dwords, st->srt_dwords, sizeof(job->srt_dwords));
    /* The Gnmx user data mirror (0xdd3670 and the other setters write it; the draw emits it). */
    for (unsigned s = 0; s < 2; ++s) {
        const uint8_t *mirror = (const uint8_t *)(uintptr_t)(ctx + 0x2e8 + (s == 0 ? 2 : 1) * 0x450 + 0x404);
        memcpy(job->srt[s], mirror, sizeof(job->srt[s]));
        job->srt_dwords[s] = st->srt_dwords[s] ? 16 : 0;
    }
    copy_srt(job, 0, st);
    copy_srt(job, 1, st);
    memcpy(job->viewport, c + kCtxViewportScale, sizeof(job->viewport));
    const uint64_t blend = *(const uint64_t *)(c + kCtxBlend), depth = *(const uint64_t *)(c + kCtxDepth),
                   raster = *(const uint64_t *)(c + kCtxRaster);
    if (blend) memcpy(job->blend, (const void *)(uintptr_t)blend, 32);
    if (depth) memcpy(job->depth, (const void *)(uintptr_t)depth, 32);
    if (raster) memcpy(job->raster, (const void *)(uintptr_t)raster, 32);
    memcpy(job->blend_factor, c + kCtxBlendFactor, sizeof(job->blend_factor));
    /* Takeover: the GPU side gives each draw the targets of the last SetTargets call the PM4
     * stream passed (most contexts draw into targets an earlier segment set). */
    if (!takeover_mode) {
        job->rt_count = st->rt_count;
        memcpy(job->rt, st->rt, sizeof(job->rt));
    }
    job->primitive_type = ((PrimitiveTypeFn)(uintptr_t)(game_image + 0xb284f0))((int32_t)st->primitive);
    /* Draw (0xb301c0): (ctx, index count, first index, -) on the bound index buffer. */
    job->index_count = (uint32_t)saved[21];
    job->instance_count = (uint32_t)saved[23]; /* 0xb301c0's 4th argument, set with 0xdfa680 */
    job->first_index = (uint32_t)saved[22];
    /* The bound index and vertex buffers are the context's last bindings: a draw that binds none
     * (contexts are reused) can meet a buffer since freed, so every pointer is checked first. */
    if (st->ib_handle && runtime_memory_is_mapped((uintptr_t)st->ib_handle, 8)) {
        job->index_size = st->ib_format == 0x39 ? 2 : 4;
        const uint64_t base = *(const uint64_t *)(uintptr_t)st->ib_handle & ((1ull << 44) - 1);
        /* The draw's own indices, from its first one (draws share large index buffers). */
        const uint64_t first = base + st->ib_offset + (uint64_t)job->first_index * job->index_size;
        uint64_t bytes = (uint64_t)job->index_count * job->index_size;
        if (bytes > NDGI_INDEX_BYTES) bytes = NDGI_INDEX_BYTES;
        if (runtime_memory_is_mapped((uintptr_t)first, bytes)) {
            job->indices_bytes = (uint32_t)bytes;
            job->indices_offset = pool_put(job, (const void *)(uintptr_t)first, (uint32_t)bytes);
        }
    }
    /* Vertex elements: the V#s the binder (0xb2f490) builds, with the game's own helpers. */
    if (st->vb_layout && st->vb_buffer && runtime_memory_is_mapped((uintptr_t)st->vb_layout, 16) &&
        runtime_memory_is_mapped((uintptr_t)st->vb_buffer, 16)) {
        const uint8_t *layout = (const uint8_t *)(uintptr_t)st->vb_layout;
        unsigned count = *(const uint32_t *)layout;
        const uint8_t *e = *(const uint8_t *const *)(layout + 8);
        void *buffer = (void *)(uintptr_t)st->vb_buffer;
        const uint32_t *desc = ((BufferDescFn)(uintptr_t)(game_image + 0xb43550))(&buffer);
        const uint64_t base = (*(const uint64_t *)(uintptr_t)st->vb_buffer & ((1ull << 44) - 1)) + st->vb_offset;
        uint32_t size = desc[0] - st->vb_offset;
        if (st->vb_count != 0xffffffffu) size = st->vb_stride * st->vb_count;
        job->vertex_base = base;
        job->vertex_bytes = size < NDGI_SHADOW_DATA_BYTES ? size : NDGI_SHADOW_DATA_BYTES;
        if (!runtime_memory_is_mapped((uintptr_t)base, job->vertex_bytes) ||
            !runtime_memory_is_mapped((uintptr_t)e, (uint64_t)(count < NDGI_SHADOW_ELEMENTS ? count : NDGI_SHADOW_ELEMENTS) * 0x28)) {
            job->vertex_bytes = 0;
            count = 0;
        } else {
            job->vertex_offset = pool_put(job, (const void *)(uintptr_t)base, job->vertex_bytes);
        }
        for (unsigned i = 0; i < count && i < NDGI_SHADOW_ELEMENTS; ++i, e += 0x28) {
            const uint32_t format = ((GetFormatFn)(uintptr_t)(game_image + 0xb282a0))(*(const uint32_t *)(e + 0x10));
            const uint64_t addr = base + *(const uint32_t *)(e + 0x18);
            job->elements[i].user_data_slot = *(const uint32_t *)(e + 0xc);
            ((BuildVSharpFn)(uintptr_t)(game_image + 0xdde540))(job->elements[i].vsharp, addr, format, st->vb_stride,
                                                                 st->vb_stride ? size / st->vb_stride : size);
        }
        job->element_count = count < NDGI_SHADOW_ELEMENTS ? count : NDGI_SHADOW_ELEMENTS;
    }
    gow3_ndgi_shadow_submit(job);
}

static void parity_stage(NdgiParityStage *out_stage, uint64_t ctx, unsigned textures, unsigned samplers,
                         unsigned cbs, const NdgiParityStage *block) {
    const uint64_t *tex = (const uint64_t *)(uintptr_t)(ctx + textures);
    for (unsigned i = 0; i < NDGI_SHADOW_SLOTS; ++i) {
        const uint8_t *r = (const uint8_t *)(uintptr_t)tex[i];
        if (!r) continue;
        const uint32_t kind = *(const uint32_t *)r & 3;
        const void *desc = *(const void *const *)(r + 8);
        if (!desc) continue;
        out_stage->texture_kind[i] = kind == 1 ? 1 : 2;
        memcpy(out_stage->textures[i], desc, kind == 1 ? 16 : 32);
    }
    const uint64_t *smp = (const uint64_t *)(uintptr_t)(ctx + samplers);
    for (unsigned i = 0; i < NDGI_SHADOW_SLOTS; ++i) {
        if (!smp[i]) continue;
        out_stage->sampler_mask |= 1u << i;
        memcpy(out_stage->samplers[i], (const void *)(uintptr_t)smp[i], 16);
    }
    const uint64_t *cb = (const uint64_t *)(uintptr_t)(ctx + cbs);
    for (unsigned i = 0; i < NDGI_SHADOW_SLOTS; ++i) {
        if (!cb[i]) continue;
        out_stage->cb_mask |= 1u << i;
        memcpy(out_stage->cbs[i], (const void *)(uintptr_t)cb[i], 16);
    }
    out_stage->block_set = block->block_set;
    out_stage->block_buffers = block->block_buffers;
    out_stage->block_textures = block->block_textures;
    out_stage->block_constants = block->block_constants;
    out_stage->block_mode = block->block_mode;
    out_stage->block_extra = block->block_extra;
    memcpy(out_stage->block_tex_kind, block->block_tex_kind, sizeof(block->block_tex_kind));
    out_stage->block_bytes = block->block_bytes;
    memcpy(out_stage->block, block->block, block->block_bytes);
    memcpy(out_stage->block_vsharps, block->block_vsharps, sizeof(block->block_vsharps));
}

/* Every draw in the window: the parity record, keyed by the command buffer write pointer. */
static void parity_draw(uint64_t ctx, const uint64_t *saved) {
    const uint64_t now = now_ms();
    if (now >= parity_close_ms) {
        static atomic_flag reported = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set(&reported)) {
            printf("NDGI parity: %u draws, %u dispatches recorded\n", atomic_load(&parity_jobs),
                   atomic_load(&parity_dispatches));
            fflush(stdout);
        }
        return;
    }
    if (now < open_ms) return;
    CtxState *st = state_of(ctx, 0);
    NdgiParityJob *job = calloc(1, sizeof(*job));
    if (!job) return;
    const uint8_t *c = (const uint8_t *)(uintptr_t)ctx;
    job->cmdptr = *(const uint64_t *)(c + 0x10);   /* Gnmx context: draw command buffer cmdptr */
    job->caller = saved[25];
    job->ctx = ctx;
    job->seq = atomic_fetch_add(&parity_seq, 1);
    job_shader(&job->vs, *(const uint64_t *)(c + kCtxVs), 1);
    job_shader(&job->ps, *(const uint64_t *)(c + kCtxPs), 0);
    const uint64_t ps_handle = *(const uint64_t *)(c + kCtxPs);
    if (ps_handle) job->ps_disabled = (*(const uint8_t *const *)(uintptr_t)ps_handle)[0xc] != 0;
    static const NdgiParityStage no_block;
    parity_stage(&job->vs_res, ctx, kCtxVsTextures, kCtxVsSamplers, kCtxVsCbs, st ? &st->block_vs : &no_block);
    parity_stage(&job->ps_res, ctx, kCtxPsTextures, kCtxPsSamplers, kCtxPsCbs, st ? &st->block_ps : &no_block);
    const uint64_t blend = *(const uint64_t *)(c + kCtxBlend), depth = *(const uint64_t *)(c + kCtxDepth),
                   raster = *(const uint64_t *)(c + kCtxRaster);
    if (blend) memcpy(job->blend, (const void *)(uintptr_t)blend, 32);
    if (depth) memcpy(job->depth, (const void *)(uintptr_t)depth, 32);
    if (raster) memcpy(job->raster, (const void *)(uintptr_t)raster, 32);
    job->rt_age_ms = ~0u;
    if (st) {
        job->rt_source = st->rt_source;
    }
    if (st) {
        if (st->rt_ms) job->rt_age_ms = (uint32_t)(now - st->rt_ms);
        job->rt_count = st->rt_count;
        memcpy(job->rt, st->rt, sizeof(job->rt));
        job->primitive_type = ((PrimitiveTypeFn)(uintptr_t)(game_image + 0xb284f0))((int32_t)st->primitive);
        memset(&st->block_vs, 0, sizeof(st->block_vs));
        memset(&st->block_ps, 0, sizeof(st->block_ps));
    } else {
        job->primitive_type = ~0u;   /* no state tracked for this context */
    }
    gow3_ndgi_parity_submit(job);
    free(job);
    atomic_fetch_add(&parity_jobs, 1);
}

/* A resource block call with a null array entry (the original would read address 0). */
static void note_null_block(uint32_t entry, const char *what, uint32_t index, const NdgiParityStage *b,
                            uint64_t caller) {
    static _Atomic unsigned count;
    const unsigned n = atomic_fetch_add(&count, 1);
    if (n < 8)
        printf("NDGI parity: block %#x from %#llx: null %s %u (%u constants, %u buffers, %u textures, mode %u)\n",
               entry, (unsigned long long)caller, what, index, b->block_constants, b->block_buffers,
               b->block_textures, b->block_mode);
}

void runtime_ndgi_snapshot_call(uint32_t entry, const uint64_t *saved) {
    if (!parity_mode && (!wanted_hash || remaining <= 0)) return;
    const uint64_t ctx = saved[20];
    if (parity_mode && entry != kDraw) {
        const uint64_t now = now_ms();
        /* Device-context entry points take the context first: any context in the range of the
         * ones seen (they come from one heap) is read. */
        static _Atomic uint64_t ctx_lo = ~0ull, ctx_hi;
        if (state_of(ctx, 0)) {
            uint64_t lo = atomic_load(&ctx_lo), hi = atomic_load(&ctx_hi);
            while (ctx < lo && !atomic_compare_exchange_weak(&ctx_lo, &lo, ctx)) {}
            while (ctx > hi && !atomic_compare_exchange_weak(&ctx_hi, &hi, ctx)) {}
        }
        const int device_context = (entry >= 0xb2e4d0 && entry < 0xb32e50) || (entry >= 0xb4a000 && entry < 0xb4d000);
        if (now >= open_ms && now < parity_close_ms && device_context && !(ctx & 0xf) &&
            ctx >= atomic_load(&ctx_lo) && ctx <= atomic_load(&ctx_hi))
            gow3_ndgi_parity_call(*(const uint64_t *)(uintptr_t)(ctx + 0x10), entry, saved[25]);
    }
    switch (entry) {
    case kSetPs: {
        if (takeover_mode) {
            const uint8_t *s = gnmx_shader(saved[21]);
            if (!s) return;
            for (unsigned i = 0; i < takeover_count; ++i) {
                if (atomic_load_explicit(&takeover_shaders[i], memory_order_relaxed)) continue;
                if ((shader_hash(s) & 0xffffffffu) == takeover_hashes[i])
                    atomic_store(&takeover_shaders[i], (uint64_t)(uintptr_t)s);
            }
            return;
        }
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
        st->rt_ms = now_ms();
        st->rt_source = 1;
        if (takeover_mode) {
            NdgiTakeoverTargets t;
            t.cmdptr = *(const uint64_t *)(uintptr_t)(ctx + 0x10);
            t.rt_count = st->rt_count;
            memcpy(t.rt, st->rt, sizeof(t.rt));
            t.has_depth = st->has_depth;
            memcpy(t.depth, st->depth, sizeof(t.depth));
            gow3_ndgi_takeover_targets(&t);
        }
        if (parity_mode && st->rt_ms + 200 >= open_ms && st->rt_ms < parity_close_ms) {
            NdgiParityTargets t;
            memset(&t, 0, sizeof(t));
            t.seq = atomic_fetch_add(&parity_seq, 1);
            t.count = st->rt_count;
            t.ctx = ctx;
            t.caller = saved[25];
            t.cmdptr = *(const uint64_t *)(uintptr_t)(ctx + 0x10);
            if (st->rt_count) memcpy(&t.rt0, st->rt[0], 4);
            if (depth) memcpy(&t.depth, st->depth + 8, 4);
            gow3_ndgi_parity_targets(&t);
        }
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
    case kSetUserData: {
        /* (every caller: the block binders, some by a tail call, and other NDGI functions) */
        CtxState *st = state_of(saved[20] - 0x2e8, 1);
        const uint32_t stage = (uint32_t)saved[21], dwords = (uint32_t)saved[23];
        if (!st || (stage != 1 && stage != 2) || !dwords || dwords > 16 || !saved[22]) return;
        const unsigned s = stage == 2 ? 0 : 1;   /* Gnmx stages: 1 PS, 2 VS */
        st->srt_dwords[s] = dwords;
        memcpy(st->srt[s], (const void *)(uintptr_t)saved[22], dwords * 4u);
        return;
    }
    case kBlockPs:
    case kBlockVs: {
        CtxState *st = state_of(ctx, 1);
        if (!st) return;
        /* Built in a local copy: the table entry may be shared with another thread's context. */
        static _Thread_local NdgiParityStage local;
        NdgiParityStage *b = &local;
        memset(b, 0, offsetof(NdgiParityStage, block));
        b->block_set = 1;
        const uint32_t nbuf = b->block_buffers = (uint32_t)saved[22];
        const uint32_t ntex = b->block_textures = (uint32_t)saved[19];          /* r8 */
        const uint8_t *constants = NULL;
        if (entry == kBlockVs) {                          /* (.., constants r9, n, extra, mode) */
            constants = (const uint8_t *)(uintptr_t)saved[18];
            b->block_constants = (uint32_t)saved[26];     /* stack arguments past the return address */
            b->block_extra = saved[27];
            b->block_mode = (uint32_t)saved[28];
        } else {                                          /* (.., extra r9, mode) */
            b->block_extra = saved[18];
            b->block_mode = (uint32_t)saved[26];
        }
        const uint32_t nconst = b->block_constants;
        NdgiParityStage *dst = entry == kBlockPs ? &st->block_ps : &st->block_vs;
        /* The block 0xb31740 builds: constants, buffer data addresses, descriptors. */
        uint32_t size = nconst * 16 + nbuf * 8;
        const uint8_t *const *textures = (const uint8_t *const *)(uintptr_t)saved[23];
        const uint32_t *const *buffers = (const uint32_t *const *)(uintptr_t)saved[21];
        int ok = 1;
        for (uint32_t i = 0; i < ntex && ok; ++i) {
            const uint8_t *r = textures ? textures[i] : NULL;
            if (!r) { note_null_block(entry, "texture", i, b, saved[25]); ok = 0; break; }
            const uint32_t kind = *(const uint32_t *)r & 3;
            const void *desc = *(const void *const *)(r + 8);
            if (!desc) { note_null_block(entry, "descriptor", i, b, saved[25]); ok = 0; break; }
            if (i < 32) b->block_tex_kind[i] = (uint8_t)kind;
            size += kind == 2 || kind == 3 ? 32 : 16;
        }
        for (uint32_t i = 0; i < nbuf && ok; ++i)
            if (!buffers || !buffers[i]) { note_null_block(entry, "buffer", i, b, saved[25]); ok = 0; }
        if (nconst && !constants) { note_null_block(entry, "constants", 0, b, saved[25]); ok = 0; }
        {
            const unsigned s = entry == kBlockPs ? 1 : 0;
            st->blk_bytes[s] = ok ? size : 0;
            st->blk_constants[s] = nconst;
            st->blk_buffers[s] = nbuf < NDGI_BLOCK_BUFFERS ? nbuf : NDGI_BLOCK_BUFFERS;
            for (uint32_t i = 0; ok && i < st->blk_buffers[s]; ++i) {
                const uint32_t *v = buffers[i];
                const uint32_t stride = (v[1] >> 16) & 0x3fff;
                st->blk_buffer_bytes[s][i] = stride ? stride * v[2] : v[2];
            }
        }
        if (ok && size <= NDGI_BLOCK_BYTES && parity_mode) {
            uint8_t *p = b->block;
            if (nconst) memcpy(p, constants, nconst * 16u);
            p += nconst * 16u;
            for (uint32_t i = 0; i < nbuf; ++i, p += 8) {
                const uint32_t *v = buffers[i];
                const uint64_t addr = v[0] | (uint64_t)(v[1] & 0xfff) << 32;
                memcpy(p, &addr, 8);
                if (i < NDGI_BLOCK_BUFFERS) memcpy(b->block_vsharps[i], v, 16);
            }
            for (uint32_t i = 0; i < ntex; ++i) {
                const uint8_t *r = textures[i];
                const uint32_t kind = *(const uint32_t *)r & 3;
                const void *desc = *(const void *const *)(r + 8);
                if (kind == 2 || kind == 3) {
                    memcpy(p, desc, 32);
                    ((MemoryTypeFn)(uintptr_t)(game_image + 0xe08d30))(p, 0x10);
                    p += 32;
                } else {
                    memcpy(p, desc, 16);
                    ((MemoryTypeFn)(uintptr_t)(game_image + 0xdde5d0))(p, 0x10);
                    p += 16;
                }
            }
            b->block_bytes = size;
        }
        memcpy(dst, b, offsetof(NdgiParityStage, block) + b->block_bytes);
        memcpy(dst->block_vsharps, b->block_vsharps, sizeof(b->block_vsharps));
        return;
    }
    case kClose: {
        const uint64_t now = now_ms();
        if (!parity_mode || now + 200 < open_ms || now >= parity_close_ms || ctx < 0x10000) return;
        const uint8_t *c = (const uint8_t *)(uintptr_t)ctx;
        NdgiParitySegment s;
        s.begin = *(const uint64_t *)c;
        s.end = *(const uint64_t *)(c + 0x10);
        s.ctx = ctx;
        s.key = *(const uint64_t *)(c + 0xe890);
        s.flag = *(const uint32_t *)(c + 0xe87c);
        s.seq = atomic_fetch_add(&parity_seq, 1);
        gow3_ndgi_parity_segment(&s);
        return;
    }
    case kSetCsSrt: {
        if (!parity_mode) return;
        const uint32_t bytes = (uint32_t)saved[22];
        last_srt.cctx = ctx;
        last_srt.dwords = bytes / 4 <= 16 ? bytes / 4 : 0;
        if (last_srt.dwords) memcpy(last_srt.data, (const void *)(uintptr_t)saved[21], last_srt.dwords * 4u);
        return;
    }
    case kDispatch:
    case kDispatchLabel:
    case kDispatchGfx: {
        if (!parity_mode) return;
        const uint64_t now = now_ms();
        if (now < open_ms || now >= parity_close_ms || ctx < 0x10000) return;
        NdgiParityDispatch d;
        memset(&d, 0, sizeof(d));
        d.entry = entry;
        d.caller = saved[25];
        d.dim[0] = (uint32_t)saved[21];
        d.dim[1] = (uint32_t)saved[22];
        d.dim[2] = (uint32_t)saved[23];
        if (entry == kDispatchGfx) {
            d.cmdptr = *(const uint64_t *)(uintptr_t)(ctx + 0x10);
        } else {
            const uint8_t *cc = *(const uint8_t *const *)(uintptr_t)ctx;
            d.cmdptr = *(const uint64_t *)(cc + kCcCmdptr);
            const uint8_t *obj = *(const uint8_t *const *)(cc + kCcShader);
            if (obj) d.cs = *(const uint64_t *)(*(const uint8_t *const *)obj + 8);
            d.srt_start = *(const uint32_t *)(cc + kCcSrtStart);
            if (last_srt.cctx == ctx && last_srt.dwords) {
                d.srt_dwords = last_srt.dwords;
                memcpy(d.srt, last_srt.data, sizeof(d.srt));
            }
        }
        gow3_ndgi_parity_dispatch(&d);
        atomic_fetch_add(&parity_dispatches, 1);
        return;
    }
    case kDraw: {
        if (parity_mode) {
            parity_draw(ctx, saved);
            return;
        }
        if (takeover_mode) {
            const uint64_t ps = (uint64_t)(uintptr_t)gnmx_shader(*(const uint64_t *)(uintptr_t)(ctx + kCtxPs));
            unsigned i = 0;
            while (i < takeover_count && atomic_load_explicit(&takeover_shaders[i], memory_order_relaxed) != ps) ++i;
            if (!ps || (!takeover_all && i == takeover_count)) return;
            submit_job(ctx, saved);
            return;
        }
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
