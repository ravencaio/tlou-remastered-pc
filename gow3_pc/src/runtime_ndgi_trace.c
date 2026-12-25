/* NDGI call trace (see runtime_ndgi_trace.h). */
#define _GNU_SOURCE
#include "runtime_ndgi_trace.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <intrin.h>
#else
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <x86intrin.h>
#endif

/* One recorded call (104 bytes). File: "NDGT", version, record count, entry count, the entry
 * offsets (u32 each), then the records. */
typedef struct {
    uint64_t tsc;
    uint32_t id;
    uint32_t thread;
    uint64_t caller;    /* return address minus the image base */
    uint64_t args[6];   /* rdi, rsi, rdx, rcx, r8, r9 */
    uint64_t xmm[2];    /* low 64 bits of xmm0, xmm1 */
    uint64_t extra[2];  /* shader binds: code address, OrbShdr shader hash */
} NdgiRecord;

/* The cached context's SetVs / SetPs (cached-device-context.cpp): rsi is a handle whose double
 * indirection is the Gnmx shader; its +8/+0xc hold the code address >> 8. */
enum { kSetVs = 0xb4c540, kSetPs = 0xb4c580 };

static void shader_detail(uint64_t handle, uint64_t *out) {
    if (!handle) return;
    const uint8_t *obj = *(const uint8_t *const *)(uintptr_t)handle;
    if (!obj) return;
    const uint8_t *s = *(const uint8_t *const *)obj;
    if (!s) return;
    const uint32_t lo = *(const uint32_t *)(s + 8), hi = *(const uint32_t *)(s + 0xc);
    const uint64_t code = ((uint64_t)lo | (uint64_t)(hi & 0xff) << 32) << 8;
    out[0] = code;
    /* The OrbShdr binary info after the code, found as the GPU library does (FindBinaryInfo). */
    const uint32_t *words = (const uint32_t *)(uintptr_t)code;
    const unsigned char *info = NULL;
    if (words[0] == 0xBEEB03FFu && !memcmp(words + (words[1] + 1) * 2, "OrbShdr", 7))
        info = (const unsigned char *)(words + (words[1] + 1) * 2);
    for (unsigned i = 0; !info && i < 0x4000; ++i)
        if (!memcmp(words + i, "OrbShdr", 7)) info = (const unsigned char *)(words + i);
    if (info) memcpy(&out[1], info + 16, 8);   /* shader_hash: after signature, version, bits, bytes */
}

enum { kMaxRecords = 2000000 };

static const unsigned char *trace_image;
static const uint32_t *trace_offsets;
static unsigned trace_count;
static uint64_t open_ms, close_ms;
static NdgiRecord *records;
static atomic_uint_fast64_t next_record;
static atomic_int state; /* 0 waiting, 1 recording, 2 writing or done */
static int tracing, snapshots;

static uint64_t now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
#endif
}

static uint32_t thread_id(void) {
#ifdef _WIN32
    return (uint32_t)GetCurrentThreadId();
#else
    return (uint32_t)syscall(SYS_gettid);
#endif
}

int runtime_ndgi_trace_wanted(void) {
    const char *env = getenv("GOW3_NDGI_TRACE");
    return (env && *env) || runtime_ndgi_snapshot_wanted();
}

void runtime_ndgi_trace_set_image(const unsigned char *image, const uint32_t *offsets, unsigned count) {
    trace_offsets = offsets;
    trace_count = count;
    if (runtime_ndgi_snapshot_wanted()) {
        snapshots = 1;
        runtime_ndgi_snapshot_start(image);
    }
    const char *env = getenv("GOW3_NDGI_TRACE");
    if (!env || !*env) return;
    tracing = 1;
    char *end = NULL;
    const double start_s = strtod(env, &end);
    unsigned long window = 250;
    if (end && *end == ':') window = strtoul(end + 1, NULL, 10);
    if (!window) window = 250;
    trace_image = image;
    open_ms = now_ms() + (uint64_t)(start_s * 1000.0);
    close_ms = open_ms + window;
    printf("NDGI trace: %u entry points hooked; recording %lu ms from %.1f s on\n", count, window, start_s);
    fflush(stdout);
}

static void write_trace(uint64_t used) {
    const char *path = getenv("GOW3_NDGI_TRACE_FILE");
    if (!path || !*path) path = "ndgi-trace.bin";
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("NDGI trace: cannot write %s\n", path);
        return;
    }
    const uint32_t header[4] = {0x5447444eu /* "NDGT" */, 2, (uint32_t)used, trace_count};
    fwrite(header, sizeof(header), 1, f);
    fwrite(trace_offsets, sizeof(uint32_t), trace_count, f);
    fwrite(records, sizeof(NdgiRecord), used, f);
    fclose(f);
    printf("NDGI trace: %llu calls in %llu ms written to %s\n", (unsigned long long)used,
           (unsigned long long)(close_ms - open_ms), path);
    fflush(stdout);
}

__attribute__((sysv_abi)) void runtime_ndgi_trace_record(uint32_t id, const uint64_t *saved) {
    if (snapshots) runtime_ndgi_snapshot_call(trace_offsets[id], saved);
    if (!tracing) return;
    int s = atomic_load_explicit(&state, memory_order_acquire);
    if (s == 2 || !trace_image) return;
    const uint64_t t = now_ms();
    if (s == 0) {
        if (t < open_ms) return;
        int expected = 0;
        if (atomic_compare_exchange_strong(&state, &expected, -1)) {
            records = (NdgiRecord *)calloc(kMaxRecords, sizeof(NdgiRecord));
            atomic_store_explicit(&state, records ? 1 : 2, memory_order_release);
            if (!records) puts("NDGI trace: no memory for the records");
        }
        return; /* this call and the ones racing the allocation are not recorded */
    }
    if (s != 1) return;
    const uint64_t index = atomic_fetch_add_explicit(&next_record, 1, memory_order_relaxed);
    if (t >= close_ms || index >= kMaxRecords) {
        int expected = 1;
        if (atomic_compare_exchange_strong(&state, &expected, 2)) {
            close_ms = t;
            const uint64_t used = index < kMaxRecords ? index : kMaxRecords;
            /* Calls still being recorded by other threads finish within microseconds. */
#ifdef _WIN32
            Sleep(20);
#else
            usleep(20000);
#endif
            write_trace(used);
        }
        return;
    }
    NdgiRecord *r = &records[index];
    r->id = id;
    r->thread = thread_id();
    r->caller = saved[25] - (uint64_t)(uintptr_t)trace_image;
    r->args[0] = saved[20];
    r->args[1] = saved[21];
    r->args[2] = saved[22];
    r->args[3] = saved[23];
    r->args[4] = saved[19];
    r->args[5] = saved[18];
    r->xmm[0] = saved[0];
    r->xmm[1] = saved[2];
    r->extra[0] = r->extra[1] = 0;
    if (trace_offsets[id] == kSetVs || trace_offsets[id] == kSetPs) shader_detail(saved[21], r->extra);
    atomic_thread_fence(memory_order_release);
    r->tsc = __rdtsc(); /* last: a zero tsc marks a record that was not finished */
}
