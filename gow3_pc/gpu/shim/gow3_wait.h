// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: waiting on an atomic that really sleeps (after the Uncharted port's 20f1650, bbport_wait.h).
// libc++'s std::atomic::wait on Windows (MinGW, clang64) polls with yields
// (__libcpp_thread_poll_with_backoff): a "sleeping" draw recording thread kept a core busy, there
// ~90 % of a core for ~50 % of work on a 4-core/8-thread PC whose CPU was full. On Windows the
// wait is WaitOnAddress / WakeByAddressSingle (synchronization library). GOW3_SLEEPING_WAITS=0
// keeps std::atomic::wait. Wakes go to both kinds, so either wait is always woken.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdlib>

#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall WaitOnAddress(volatile void* address, void* compare,
                                                             std::size_t size, unsigned long ms);
extern "C" __declspec(dllimport) void __stdcall WakeByAddressSingle(void* address);
extern "C" __declspec(dllimport) void __stdcall WakeByAddressAll(void* address);
#endif

namespace Gow3Wait {

inline bool Sleeping() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_SLEEPING_WAITS");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// Returns when `value` may differ from `old` (spurious returns: the caller checks again).
template <typename T>
inline void Wait(const std::atomic<T>& value, T old) {
#ifdef _WIN32
    static_assert(sizeof(std::atomic<T>) == sizeof(T));
    if (Sleeping()) {
        WaitOnAddress(const_cast<std::atomic<T>*>(&value), &old, sizeof(T), 0xFFFFFFFFul);
        return;
    }
#endif
    value.wait(old, std::memory_order_seq_cst);
}

/// Wakes one thread in Wait() on `value`.
template <typename T>
inline void WakeOne(std::atomic<T>& value) {
#ifdef _WIN32
    WakeByAddressSingle(&value);
#endif
    value.notify_one();
}

/// Wakes every thread in Wait() on `value`.
template <typename T>
inline void WakeAll(std::atomic<T>& value) {
#ifdef _WIN32
    WakeByAddressAll(&value);
#endif
    value.notify_all();
}

} // namespace Gow3Wait
