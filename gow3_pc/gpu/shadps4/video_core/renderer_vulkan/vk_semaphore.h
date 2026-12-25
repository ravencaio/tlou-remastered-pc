// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <thread>
#include <queue>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

/// gow3 25 Dec 2026: the place of each numbered item (submission, memory binding) among all that
/// went to the graphics queue, noted with Scheduler::submit_mutex held: the unfinished one with the
/// lowest place is where the queue stands (Presenter::GpuState).
class QueueOrder {
public:
    void Note(u64 number) noexcept {
        places[number % places.size()].store(++last_place, std::memory_order_relaxed);
    }
    [[nodiscard]] u64 Of(u64 number) const noexcept {
        return places[number % places.size()].load(std::memory_order_relaxed);
    }

private:
    static inline u64 last_place = 0; ///< (Scheduler::submit_mutex)
    std::array<std::atomic<u64>, 4096> places{};
};

class Semaphore {
public:
    explicit Semaphore(const Instance& instance_);
    ~Semaphore();

    [[nodiscard]] u64 CurrentTick() const noexcept {
        return current_tick.load(std::memory_order_acquire);
    }

    [[nodiscard]] u64 KnownGpuTick() const noexcept {
        return gpu_tick.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return KnownGpuTick() >= tick;
    }

    [[nodiscard]] u64 NextTick() noexcept {
        return current_tick.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] vk::Semaphore Handle() const noexcept {
        return semaphore.get();
    }

    /// Refresh the known GPU tick
    void Refresh();

    /// Waits for a tick to be hit on the GPU
    void Wait(u64 tick);

    /// gow3: waits at most `timeout_ns` for a tick; true when the GPU reached it.
    bool WaitFor(u64 tick, u64 timeout_ns);

protected:
    const Instance& instance;
    vk::UniqueSemaphore semaphore;    ///< Timeline semaphore.
    std::atomic<u64> gpu_tick{0};     ///< Current known GPU tick.
    std::atomic<u64> current_tick{1}; ///< Current logical tick.
};

} // namespace Vulkan
