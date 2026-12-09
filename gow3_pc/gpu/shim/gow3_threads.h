// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: helper thread sizing. Counts follow the hardware threads this process may run on
// (the affinity mask, so `taskset` can emulate a Steam Deck), and speculative helpers run as
// SCHED_IDLE: they use cores the game leaves idle and never take time from its threads.

#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#ifdef _WIN32
#include <bit>
#include <windows.h>
#else
#include <cerrno>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace Gow3Threads {
#ifdef _WIN32
/// Hardware threads available to the process (its affinity mask).
inline unsigned Available() {
    DWORD_PTR process = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process) {
        return std::max(1, std::popcount(static_cast<unsigned long long>(process)));
    }
    return std::max(1u, std::thread::hardware_concurrency());
}

/// The calling thread only runs when cores are otherwise idle (lowest Windows priority).
inline void MakeBackground() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
}

/// GOW3_GPU_THREAD_PRIORITY=above|high for the GPU command thread and, since 21 Oct 2026, the
/// draw and Vulkan recording threads. At normal priority they shared cores with the guest's
/// busy job workers in some sessions for the whole session (The Last of Us Remastered: 33-34
/// instead of 46-47 FPS in 5 of 11 runs, these threads at ~49% of a core instead of ~67%;
/// "above": 47 FPS in 4 runs of 4).
inline void ApplyGpuThreadPriority(const char* name) {
    const char* env = std::getenv("GOW3_GPU_THREAD_PRIORITY");
    if (!env || !*env) {
        return;
    }
    const int priority = !std::strcmp(env, "high")    ? THREAD_PRIORITY_HIGHEST
                         : !std::strcmp(env, "above") ? THREAD_PRIORITY_ABOVE_NORMAL
                                                      : THREAD_PRIORITY_NORMAL;
    SetThreadPriority(GetCurrentThread(), priority);
    std::printf("%s: priority %s\n", name, env);
}
#else

/// Hardware threads available to the process.
inline unsigned Available() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        return std::max(1, CPU_COUNT(&set));
    }
    return std::max(1u, std::thread::hardware_concurrency());
}

/// The calling thread only runs on otherwise idle cores (falls back to the lowest nice level).
inline void MakeBackground() {
    sched_param param{};
    if (sched_setscheduler(0, SCHED_IDLE, &param) != 0) {
        setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 19);
    }
}

/// True when this process may lower nice values below 0 (root, or RLIMIT_NICE allowing -10).
/// The same test as runtime_thread.c's, so the guest's and these threads' scales agree.
inline bool CanRaisePriority() {
    static const bool value = [] {
        if (geteuid() == 0) {
            return true;
        }
        rlimit limit{};
        return getrlimit(RLIMIT_NICE, &limit) == 0 &&
               (limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur >= 30);
    }();
    return value;
}

/// Linux counterpart of the Windows GOW3_GPU_THREAD_PRIORITY: setpriority() on a thread ID
/// changes that thread's nice value only. With permission to raise priority, "above" is nice -5
/// and "high" nice -10 (as GOW3_GUEST_PRIORITY maps the guest's above-normal and highest
/// threads). Without it these threads stay at nice 0 and GOW3_GUEST_PRIORITY moves the guest's
/// normal and low threads to nice 5 and 10 instead, which keeps the same order.
inline void ApplyGpuThreadPriority(const char* name) {
    const char* env = std::getenv("GOW3_GPU_THREAD_PRIORITY");
    if (!env || !*env) {
        return;
    }
    const int nice_value = !std::strcmp(env, "high")    ? -10
                           : !std::strcmp(env, "above") ? -5
                                                        : 0;
    if (nice_value == 0) {
        return;
    }
    if (!CanRaisePriority()) {
        std::printf("%s: priority %s kept at nice 0 (no permission to raise; the guest's normal "
                    "threads go to nice 5 with GOW3_GUEST_PRIORITY=1)\n",
                    name, env);
        return;
    }
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), nice_value) == 0) {
        std::printf("%s: priority %s (nice %d)\n", name, env, nice_value);
    } else {
        std::printf("%s: priority %s not applied: %s\n", name, env, std::strerror(errno));
    }
}
#endif

} // namespace Gow3Threads
