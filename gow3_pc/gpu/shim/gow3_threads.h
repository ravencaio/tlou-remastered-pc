// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: helper thread sizing. Counts follow the hardware threads this process may run on
// (the affinity mask, so `taskset` can emulate a Steam Deck), and speculative helpers run as
// SCHED_IDLE: they use cores the game leaves idle and never take time from its threads.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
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

/// gow3 10 Dec 2026: logical processors for the GPU command, draw recording and Vulkan recording
/// threads (GOW3_GPU_THREAD_CORES). Unpinned, The Last of Us Remastered ran at ~36 or ~43 FPS
/// at random from one run to the next (i7-8750H + GTX 1050 Ti, university, 720p: 35.5, 36.0,
/// 41.8); pinned to three different physical cores, 46.8-48.3 in 8 runs of 8 (2,4,6 and
/// 6,8,10 alike). Two of them on hyperthread siblings was mostly as fast (46.4, 47.1, 39.6), so
/// what matters is that they stop moving between cores.
/// "auto": each on one of three physical cores of the fastest efficiency class (P-cores on
/// hybrid Intel CPUs), skipping the core of processor 0 (where interrupts usually land), within
/// the process affinity mask; none with fewer than 6 such cores (3 pinned threads would leave a
/// 4-core CPU one core for the game's job workers; not measured).
/// "single": the same cores, one logical processor of each ("auto" until 23 Dec 2026).
/// (Whole cores since then: about every 30 s a kernel thread of priority 30 runs for tens of
/// milliseconds on some processor. The thread tied to that one stood ready until it was done, the
/// other two and the game's threads waiting for it, with 9 of the 12 processors idle. University,
/// 720p, 4 minutes of play each: 18 frames over 40 ms, the longest 130 ms, against none, at the
/// same frame rate.)
/// "<a,b,c>": these logical processors. "0" or "off": no pinning. Unset = "auto" (the default
/// since 10 Dec 2026: 47.5, 48.4, 46.9 FPS against 36.3, 36.6, 42.2 unpinned; launcher switch
/// "Fixar threads da GPU em núcleos").
/// Affinity masks, one per thread.
inline const std::vector<DWORD_PTR>& GpuThreadCores() {
    static const std::vector<DWORD_PTR> cores = [] {
        std::vector<DWORD_PTR> out;
        const char* env = std::getenv("GOW3_GPU_THREAD_CORES");
        if (!env || !*env) {
            env = "auto";
        }
        if (!std::strcmp(env, "0") || !std::strcmp(env, "off")) {
            return out;
        }
        const bool single = !std::strcmp(env, "single");
        if (!single && std::strcmp(env, "auto") != 0) {
            for (const char* at = env; at && *at;) {
                out.push_back(DWORD_PTR{1} << (std::atoi(at) & 63));
                at = std::strchr(at, ',');
                at = at ? at + 1 : nullptr;
            }
            return out;
        }
        DWORD_PTR process = 0, system = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system) || !process) {
            return out;
        }
        DWORD length = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
        std::vector<char> buffer(length);
        auto* info = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data());
        if (!length || !GetLogicalProcessorInformationEx(RelationProcessorCore, info, &length)) {
            return out;
        }
        struct Core {
            DWORD_PTR mask;
            int efficiency;
        };
        std::vector<Core> all;
        for (DWORD offset = 0; offset < length;) {
            const auto* entry =
                reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
            const auto& group = entry->Processor.GroupMask[0];
            const DWORD_PTR mask = group.Group == 0 ? (group.Mask & process) : 0;
            if (mask) {
                all.push_back({mask, entry->Processor.EfficiencyClass});
            }
            offset += entry->Size;
        }
        int best = 0;
        for (const auto& core : all) {
            best = std::max(best, core.efficiency);
        }
        std::vector<DWORD_PTR> fast;
        for (const auto& core : all) {
            if (core.efficiency == best) {
                fast.push_back(core.mask);
            }
        }
        if (fast.size() < 6) {
            return out;
        }
        for (size_t i = (fast.front() & 1) ? 1 : 0; i < fast.size() && out.size() < 3; ++i) {
            out.push_back(single ? fast[i] & (~fast[i] + 1) : fast[i]);
        }
        if (out.size() < 3) {
            out.clear();
        }
        return out;
    }();
    return cores;
}

/// GOW3_GPU_THREAD_PRIORITY=above|high for the GPU command thread and, since 21 Oct 2026, the
/// draw and Vulkan recording threads. At normal priority they shared cores with the guest's
/// busy job workers in some sessions for the whole session (The Last of Us Remastered: 33-34
/// instead of 46-47 FPS in 5 of 11 runs, these threads at ~49% of a core instead of ~67%;
/// "above": 47 FPS in 4 runs of 4). Also pins them (GpuThreadCores), in the order they start.
inline void ApplyGpuThreadPriority(const char* name) {
    if (const auto& cores = GpuThreadCores(); !cores.empty()) {
        static std::atomic<size_t> next{0};
        if (const size_t index = next.fetch_add(1); index < cores.size()) {
            const DWORD_PTR mask = cores[index];
            const bool ok = SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
            std::printf("%s: pinned to logical processors %#llx%s\n", name,
                        static_cast<unsigned long long>(mask), ok ? "" : " (FAILED)");
        }
    }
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
