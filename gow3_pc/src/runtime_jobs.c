#include "runtime.h"
#include "runtime_jobs.h"
#include <SDL3/SDL_timer.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    WORKER_UNLOCK_CALL = 0xc88c70, /* call ScopedLock's release, after the picked job's checks */
    LOCK_RELEASE = 0xc89c70,
    COUNTER_CHANGED = 0xc875f0,    /* (counter, value): wakes what waits for it; lock held */
    MANAGER = 0x1aa4780,           /* the job manager's pointer */
};
static const unsigned char *jobs_image;

int runtime_jobs_code_matches(const unsigned char *image, uint64_t size) {
    static const unsigned char unlock[] = {0xe8, 0xfb, 0x0f, 0x00, 0x00, 0x41, 0xbe, 0x00, 0x00, 0x00, 0x00,
                                           0x4d, 0x85, 0xe4, 0x0f, 0x84};
    /* test r12, r12; mov r12, [rsp+0x80]; je: the counter a job signals when it ends */
    static const unsigned char ended[] = {0x4d, 0x85, 0xe4, 0x4c, 0x8b, 0xa4, 0x24, 0x80, 0x00, 0x00, 0x00, 0x0f, 0x84};
    /* push rbp .. sub rsp, 0x28; mov [rbp-0x40], rsi; mov [rbp-0x30], rdi */
    static const unsigned char changed[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53,
                                            0x48, 0x83, 0xec, 0x28, 0x48, 0x89, 0x75, 0xc0, 0x48, 0x89, 0x7d, 0xd0};
    if (size < 0x1b00000) return 0;
    if (memcmp(image + WORKER_UNLOCK_CALL, unlock, sizeof(unlock)) || memcmp(image + 0xc88e50, ended, sizeof(ended)) ||
        memcmp(image + COUNTER_CHANGED, changed, sizeof(changed)))
        return 0;
    jobs_image = image;
    return 1;
}

int runtime_jobs_signals_wanted(void) {
    const char *value = getenv("GOW3_JOB_SIGNALS");
    return !(value && value[0] == '0');
}

/* GOW3_JOB_SIGNAL_DELAY=<every>,<ms> (test): one in <every> declarations stops for <ms> after the
 * lock is released, as a worker that loses its processor there. With GOW3_JOB_SIGNALS=0 the
 * HALT follows within seconds of a movie. */
static unsigned delay_every, delay_ms;
static ABI void signal_delay(void) {
    static unsigned seen;
    if (__atomic_add_fetch(&seen, 1, __ATOMIC_RELAXED) % delay_every == 0) SDL_Delay(delay_ms);
}

static unsigned put_call(unsigned char *p, const void *target, int jump) {
    const uint64_t address = (uint64_t)(uintptr_t)target;
    unsigned n = 0;
    p[n++] = 0x48; p[n++] = 0xb8; /* mov rax, target */
    memcpy(p + n, &address, 8); n += 8;
    p[n++] = 0xff; p[n++] = jump ? 0xe0 : 0xd0;
    return n;
}

uint64_t runtime_jobs_build_stub(unsigned char *stub, const unsigned char *image) {
    /* In the worker's frame: r12 the job's function (0: a declaration), [rsp+0x88] the job's
     * fiber when it goes on after a wait, [rsp+0x80] the counter it signals; +8 here (the
     * return address). rsp is 8 past a multiple of 16. */
    static const unsigned char declaration[] = {
        0x4d, 0x85, 0xe4,                                     /* test r12, r12 */
        0x75, 0,                                              /* jne (not a declaration) */
        0x48, 0x83, 0xbc, 0x24, 0x90, 0x00, 0x00, 0x00, 0x00, /* cmp qword [rsp+0x90], 0 */
        0x75, 0};                                             /* jne */
    static const unsigned char signal[] = {
        0x48, 0x8b, 0xbc, 0x24, 0x88, 0x00, 0x00, 0x00,       /* mov rdi, [rsp+0x88] */
        0x48, 0x85, 0xff,                                     /* test rdi, rdi */
        0x74, 0,                                              /* je (signals nothing) */
        0x48, 0xc7, 0xc6, 0xff, 0xff, 0xff, 0xff,             /* mov rsi, -1 */
        0xf0, 0x48, 0x0f, 0xc1, 0x77, 0x20,                   /* lock xadd [rdi+0x20], rsi */
        0x48, 0xff, 0xce,                                     /* dec rsi */
        0x48, 0xc7, 0x84, 0x24, 0x88, 0x00, 0x00, 0x00, 0, 0, 0, 0, /* mov qword [rsp+0x88], 0: done */
        0x48, 0x83, 0xec, 0x08};                              /* sub rsp, 8 */
    static const unsigned char leave[] = {0x48, 0x83, 0xc4, 0x08}; /* add rsp, 8 */
    const char *delay = getenv("GOW3_JOB_SIGNAL_DELAY");
    if (!delay || sscanf(delay, "%u,%u", &delay_every, &delay_ms) != 2 || !delay_every) delay_every = 0;
    unsigned n = 0;
    if (runtime_jobs_signals_wanted()) {
        memcpy(stub, declaration, sizeof(declaration)); n = sizeof(declaration);
        const unsigned at = n;
        memcpy(stub + n, signal, sizeof(signal)); n += sizeof(signal);
        n += put_call(stub + n, image + COUNTER_CHANGED, 0);
        memcpy(stub + n, leave, sizeof(leave)); n += sizeof(leave);
        stub[4] = (unsigned char)(n - 5);
        stub[15] = (unsigned char)(n - 16);
        stub[at + 12] = (unsigned char)(n - (at + 13));
    }
    if (!delay_every) {
        put_call(stub + n, image + LOCK_RELEASE, 1);
        return WORKER_UNLOCK_CALL;
    }
    static const unsigned char enter[] = {0x48, 0x83, 0xec, 0x08};
    memcpy(stub + n, enter, sizeof(enter)); n += sizeof(enter);
    n += put_call(stub + n, image + LOCK_RELEASE, 0);
    memcpy(stub + n, leave, sizeof(leave)); n += sizeof(leave);
    const unsigned at = n;
    memcpy(stub + n, declaration, sizeof(declaration)); n += sizeof(declaration);
    memcpy(stub + n, enter, sizeof(enter)); n += sizeof(enter);
    n += put_call(stub + n, (const void *)(uintptr_t)signal_delay, 0);
    memcpy(stub + n, leave, sizeof(leave)); n += sizeof(leave);
    stub[at + 4] = (unsigned char)(n - (at + 5));
    stub[at + 15] = (unsigned char)(n - (at + 16));
    stub[n] = 0xc3;
    printf("Job system: test, one in %u signals between jobs stops for %u ms\n", delay_every, delay_ms);
    return WORKER_UNLOCK_CALL;
}

static uint64_t word(const unsigned char *at) {
    uint64_t value;
    memcpy(&value, at, 8);
    return value;
}

static void report_wait(uint64_t counter, int64_t wanted, unsigned test) {
    const int64_t value = (int64_t)word((const unsigned char *)(uintptr_t)counter + 0x20);
    fprintf(stderr, " counter %#" PRIx64 " holds %" PRId64 ", needs %s%" PRId64 "%s", counter, value,
            test == 1 ? "at most " : "", wanted,
            test == 1 ? (value <= wanted ? " (met)" : "") : value == wanted ? " (met)" : value < wanted ? " (passed)" : "");
}

/* Layouts: job-scheduling.cpp of TLOUDecomp, checked against 1.11 (0xc87c10, 0xc875f0). */
void runtime_jobs_report(void) {
    if (!jobs_image) return;
    const unsigned char *manager = (const unsigned char *)(uintptr_t)word(jobs_image + MANAGER);
    if (!manager) return;
    const uint64_t waiting = word(manager + 0x4ee0);
    const unsigned char *jobs = (const unsigned char *)(uintptr_t)word(manager + 0x4ed8);
    fprintf(stderr, "Job system at the fault: %" PRIu64 " waiting jobs\n", waiting);
    for (uint64_t i = 0; jobs && i < waiting && i < 256; ++i) {
        const unsigned char *job = jobs + i * 0x80;
        const uint64_t entry = word(job), first = word(job + 0x18), second = word(job + 0x20), flags = word(job + 0x38);
        if (entry) fprintf(stderr, "  job %#" PRIx64 ":", entry - (uint64_t)(uintptr_t)jobs_image);
        else fprintf(stderr, "  signal to %#" PRIx64 ":", word(job + 0x10));
        if (first) report_wait(first, (int64_t)word(job + 0x28), flags & 3);
        if (second) report_wait(second, (int64_t)word(job + 0x30), flags >> 2 & 3);
        fputc('\n', stderr);
    }
    unsigned lists = 0;
    for (const unsigned char *node = (const unsigned char *)(uintptr_t)word(manager + 0x4ed0); node && lists < 64;
         node = (const unsigned char *)(uintptr_t)word(node + 8), ++lists) {
        const unsigned char *list = (const unsigned char *)(uintptr_t)word(node);
        uint32_t jobs_left;
        memcpy(&jobs_left, list + 8, 4);
        fprintf(stderr, "  list of %u jobs:", jobs_left);
        if (word(list + 0x20)) report_wait(word(list + 0x20), (int64_t)word(list + 0x28), (unsigned)word(list + 0x30) & 3);
        fputc('\n', stderr);
    }
    const unsigned char *levels = (const unsigned char *)(uintptr_t)word(manager + 0x4f10);
    for (unsigned level = 0; levels && level < 8; ++level) {
        const uint64_t queued = word(levels + level * 0x2078), resumed = word(levels + level * 0x2078 + 0x2038);
        if (queued || resumed)
            fprintf(stderr, "  level %u: %" PRIu64 " lists queued, %" PRIu64 " jobs ready to go on\n", level, queued, resumed);
    }
}
