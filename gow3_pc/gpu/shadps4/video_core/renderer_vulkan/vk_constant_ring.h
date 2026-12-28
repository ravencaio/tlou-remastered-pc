// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: small read-only guest buffers (constants) copied by the GPU command thread (stage A of
// the draw pipeline, vk_draw_pipe.h) into this ring, so the draw recording thread only binds
// them. Positions are monotonic byte counts; a region is reused once the submission that
// recorded its last draw has completed on the GPU. Stage B stamps each packet it records with
// the submission tick (Stamp), stage A retires stamps whose tick the GPU has passed.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "common/assert.h"
#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

class ConstantRing {
public:
    /// 32 MiB; GOW3_CONSTANT_RING_MB=<n> (1-1024, diagnostics): a smaller ring is reused sooner,
    /// so a region reused while the GPU still reads it shows up sooner.
    static u64 ConfiguredCapacity() {
        const char* env = std::getenv("GOW3_CONSTANT_RING_MB");
        const u64 mb = env ? std::strtoull(env, nullptr, 10) : 0;
        return (mb >= 1 && mb <= 1024 ? mb : 32) << 20;
    }

    ConstantRing(const Instance& instance, Scheduler& scheduler_)
        : Capacity{ConfiguredCapacity()}, scheduler{scheduler_},
          buffer{instance, 0, Capacity, VideoCore::MemoryType::Stream, "gow3 constant ring"} {
        ASSERT(!buffer.mapped_data.empty());
        std::printf("Constant ring: %llu MiB\n", static_cast<unsigned long long>(Capacity >> 20));
    }

    [[nodiscard]] vk::Buffer Handle() const noexcept {
        return buffer.Handle();
    }

    /// Stage A: `size` bytes at `alignment`; returns the ring offset, or nullopt when the ring is
    /// still in use by the GPU (the caller leaves the binding to stage B).
    std::optional<u64> Allocate(u64 size, u64 alignment) {
        u64 at = (position + alignment - 1) & ~(alignment - 1);
        if (at % Capacity + size > Capacity) {
            at += Capacity - at % Capacity; // wrap to the ring start
        }
        const auto in_use = [&] { return at + size > Capacity && at + size - Capacity > retired; };
        if (in_use()) {
            Retire();
            if (in_use()) {
                return std::nullopt;
            }
        }
        position = at + size;
        return at % Capacity;
    }

    [[nodiscard]] u8* Data(u64 offset) noexcept {
        return buffer.mapped_data.data() + offset;
    }
    /// The ring's buffer (late-constant refresh, vk_rasterizer.cpp).
    [[nodiscard]] VideoCore::Buffer& Storage() noexcept {
        return buffer;
    }

    /// Stage A, after writing: makes the bytes visible to the GPU.
    void Flush(u64 offset, u64 size) {
        buffer.Flush(offset, size);
    }

    /// Stage A: the position the next packet's allocations end at.
    [[nodiscard]] u64 Position() const noexcept {
        return position;
    }

    /// Stage A, diagnostics (GOW3_RING_STATS=1): what the ring waits for.
    void PrintState() {
        auto* semaphore = scheduler.GetWorkSemaphore();
        semaphore->Refresh();
        const u64 tail = stamps_tail.load(std::memory_order_relaxed);
        const u64 head = stamps_head.load(std::memory_order_acquire);
        const StampEntry first = tail < head ? stamps[tail % stamps.size()] : StampEntry{};
        const StampEntry last = tail < head ? stamps[(head - 1) % stamps.size()] : StampEntry{};
        std::printf("  ring state: %.1f MB in use, %llu stamps waiting (%.1f to %.1f MB behind; "
                    "ticks %llu to %llu, first %s), scheduler tick %llu, %llu stamps dropped\n",
                    (position - retired) / 1e6, static_cast<unsigned long long>(head - tail),
                    (position - first.end) / 1e6, (position - last.end) / 1e6,
                    static_cast<unsigned long long>(first.tick),
                    static_cast<unsigned long long>(last.tick),
                    tail < head && semaphore->IsFree(first.tick) ? "free" : "in use",
                    static_cast<unsigned long long>(scheduler.CurrentTick()),
                    static_cast<unsigned long long>(dropped.load(std::memory_order_relaxed)));
    }

    /// Stage B, after recording a packet whose allocations end at `end`. Stamps of one
    /// submission tick are merged: only the last end per tick is published.
    /// gow3 23 Dec 2026: the end is published when the tick moves on even if no packet allocates
    /// any more. Waiting for a new end left the ring full for the rest of the session once a
    /// whole ring had gone by within one tick (a long frame): stage A was refused everything, so
    /// no new end ever came, and every constant took the recording thread's slower path.
    void Stamp(u64 end) {
        const u64 tick = scheduler.CurrentTick();
        if (tick != pending_tick && pending_end != last_published) {
            Publish(pending_end, pending_tick);
        }
        if (end == pending_end) {
            return;
        }
        pending_end = end;
        pending_tick = tick;
    }

private:
    void Publish(u64 end, u64 tick) {
        const u64 at = stamps_head.load(std::memory_order_relaxed);
        if (at - stamps_tail.load(std::memory_order_acquire) >= stamps.size()) {
            dropped.fetch_add(1, std::memory_order_relaxed);
            return; // full: this region retires with a later stamp
        }
        stamps[at % stamps.size()] = {end, tick};
        stamps_head.store(at + 1, std::memory_order_release);
        last_published = end;
    }

    /// gow3 22 Dec 2026: the GPU tick is read from the driver at most once per
    /// GOW3_RING_REFRESH_US (default 100; 0 = every call, as before). With the 32 MiB ring full
    /// (the GPU a few frames behind), every allocation called Retire and Refresh: ~313,000
    /// drm_syncobj_query ioctls a second, ~40% of the GPU command thread on an FX-6300, almost all
    /// answering "still in use". The cached tick only lags by that interval; a region is still
    /// reused only once the GPU is past it.
    static u64 RefreshIntervalNs() {
        static const u64 value = [] {
            const char* env = std::getenv("GOW3_RING_REFRESH_US");
            const long us = env && *env ? std::strtol(env, nullptr, 10) : 100;
            const u64 ns = us > 0 ? u64(std::min(us, 100000L)) * 1000 : 0;
            std::printf("Constant ring: GPU tick refreshed at most every %llu us (GOW3_RING_REFRESH_US)\n",
                        static_cast<unsigned long long>(ns / 1000));
            return ns;
        }();
        return value;
    }

    void Retire() {
        auto* semaphore = scheduler.GetWorkSemaphore();
        const u64 interval = RefreshIntervalNs();
        if (interval == 0) {
            semaphore->Refresh();
        } else {
            const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  std::chrono::steady_clock::now().time_since_epoch())
                                                  .count());
            if (now - last_refresh_ns >= interval) {
                semaphore->Refresh();
                last_refresh_ns = now;
            }
        }
        u64 at = stamps_tail.load(std::memory_order_relaxed);
        const u64 head = stamps_head.load(std::memory_order_acquire);
        while (at < head && semaphore->IsFree(stamps[at % stamps.size()].tick)) {
            retired = stamps[at % stamps.size()].end;
            ++at;
        }
        stamps_tail.store(at, std::memory_order_release);
    }

    struct StampEntry {
        u64 end;
        u64 tick;
    };
    const u64 Capacity;
    Scheduler& scheduler;
    VideoCore::Buffer buffer;
    u64 position = 0;     ///< stage A
    u64 retired = 0;      ///< stage A: the GPU is done with everything before this
    u64 last_refresh_ns = 0; ///< stage A: when Retire last read the GPU tick
    u64 pending_end = 0, pending_tick = 0, last_published = 0; ///< stage B
    std::array<StampEntry, 1024> stamps{};
    std::atomic<u64> dropped{0}; ///< diagnostics
    alignas(64) std::atomic<u64> stamps_head{0}; ///< stage B writes
    alignas(64) std::atomic<u64> stamps_tail{0}; ///< stage A reads
};

} // namespace Vulkan
