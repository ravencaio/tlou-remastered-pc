// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gow3_profiler.h"
#include <thread>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <string>
#include <cstdlib>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>
#ifndef _WIN32
#include <dlfcn.h>
#endif
#include <functional>

#include "gow3_copy.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "gow3_toggles.h"
#include "video_core/renderer_vulkan/vk_wait_diagnostics.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/thread.h"
#include "imgui/renderer/texture_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "gow3_threads.h"

namespace Vulkan {

std::mutex Scheduler::submit_mutex;

Scheduler::Scheduler(const Instance& instance, bool threaded_recording)
    : instance{instance}, work_semaphore{instance}, command_pool{instance, &work_semaphore},
      count_lock_waits{threaded_recording} {
    // gow3: GOW3_VK_RECORD_THREAD=0 records on the calling thread.
    const char* env = std::getenv("GOW3_VK_RECORD_THREAD");
    const char* checkpoints = std::getenv("GOW3_GPU_CHECKPOINTS");
    checkpoint_callers = instance.HasGpuCheckpoints() && checkpoints && checkpoints[0] == '2';
    if (threaded_recording && !(env && env[0] == '0')) {
        record_chunk = AcquireChunk();
        recorder_thread = std::jthread(std::bind_front(&Scheduler::RecorderThread, this));
        recording_threaded = true;
    }
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    AllocateWorkerCommandBuffers();
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
}

Scheduler::~Scheduler() {
    if (recorder_thread.joinable()) {
        SyncRecording();
        recorder_thread.request_stop();
        recorder_cv.notify_all();
        recorder_thread.join();
    }
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
}

void Scheduler::BeginRendering(const RenderState& new_state) {
    if (is_rendering && render_state == new_state) {
        return;
    }
    EndRendering();
    is_rendering = true;
    ++pass_serial;
    render_state = new_state;

    std::array<vk::RenderingAttachmentInfo, 8> color_attachments;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        const auto& cb = render_state.color_attachments[i];
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = render_state.depth_stencil_attachment;
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .offset = {0, 0},
                .extent = {render_state.width, render_state.height},
            },
        .layerCount = render_state.num_layers,
        .colorAttachmentCount = render_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    if (!recording_threaded) {
        current_cmdbuf.beginRendering(rendering_info);
        return;
    }
    // The attachment infos live on this stack frame: the recorded closure keeps copies.
    Record([info = rendering_info, color_attachments, depth_attachment,
            stencil_attachment](vk::CommandBuffer cmdbuf) mutable {
        info.pColorAttachments = color_attachments.data();
        if (info.pDepthAttachment) {
            info.pDepthAttachment = &depth_attachment;
        }
        if (info.pStencilAttachment) {
            info.pStencilAttachment = &stencil_attachment;
        }
        cmdbuf.beginRendering(info);
    });
}

void Scheduler::EndRendering() {
    if (!is_rendering || lane != Lane::Main) {
        return;
    }
    is_rendering = false;
    Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endRendering(); });
}

u32 Scheduler::AcquireOcclusionSlot() {
    const u32 slot = occlusion_next;
    occlusion_next = (occlusion_next + 1) % OcclusionPoolSize;
    return slot;
}

bool Scheduler::BeginOcclusionQuery() {
    std::scoped_lock lock{occlusion_mutex};
    if (!occlusion_pool) {
        if (occlusion_pool_failed) {
            return false;
        }
        const vk::QueryPoolCreateInfo info = {
            .queryType = vk::QueryType::eOcclusion,
            .queryCount = OcclusionPoolSize,
        };
        auto created = instance.GetDevice().createQueryPoolUnique(info);
        if (created.result != vk::Result::eSuccess) {
            occlusion_pool_failed = true;
            LOG_ERROR(Render_Vulkan, "Occlusion query pool: {}", vk::to_string(created.result));
            return false;
        }
        occlusion_pool = std::move(created.value);
        // Every slot reset once on the host: a slot's first reset in a command buffer is then
        // not its first use either way.
        instance.GetDevice().resetQueryPool(*occlusion_pool, 0, OcclusionPoolSize);
    }
    // Queries begin and end outside rendering (a reset must, and the query spans render passes).
    EndRendering();
    if (occlusion_active) {
        // A query left open (a guest begin without its end): ended here, its samples lost.
        const u32 open = occlusion_slots.back();
        Record([pool = *occlusion_pool, open](vk::CommandBuffer cmdbuf) { cmdbuf.endQuery(pool, open); });
    }
    const u32 slot = AcquireOcclusionSlot();
    occlusion_slots.assign(1, slot);
    occlusion_active = true;
    Record([pool = *occlusion_pool, slot](vk::CommandBuffer cmdbuf) {
        cmdbuf.resetQueryPool(pool, slot, 1);
        cmdbuf.beginQuery(pool, slot, {});
    });
    return true;
}

std::vector<u32> Scheduler::EndOcclusionQuery() {
    std::scoped_lock lock{occlusion_mutex};
    if (!occlusion_active) {
        return {};
    }
    EndRendering();
    Record([pool = *occlusion_pool, slot = occlusion_slots.back()](vk::CommandBuffer cmdbuf) {
        cmdbuf.endQuery(pool, slot);
    });
    occlusion_active = false;
    return std::exchange(occlusion_slots, {});
}

u64 Scheduler::OcclusionQueryResult(std::span<const u32> slots) {
    u64 total = 0;
    for (const u32 slot : slots) {
        u64 samples = 0;
        const auto result = instance.GetDevice().getQueryPoolResults(
            *occlusion_pool, slot, 1, sizeof(samples), &samples, sizeof(samples),
            vk::QueryResultFlagBits::e64);
        if (result == vk::Result::eSuccess) {
            total += samples;
        }
    }
    return total;
}

void Scheduler::TraceDirectRecording(void* caller) {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_RECORDER_TRACE");
        return env && env[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    static std::mutex mutex;
    static std::unordered_map<void*, u64> callers;
    static u64 calls;
    std::scoped_lock lk{mutex};
    ++callers[caller];
    if (++calls % 2000) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    for (const auto& [address, count] : callers) {
        top.emplace_back(count, address);
    }
    std::ranges::sort(top, std::greater{});
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
#ifdef _WIN32
        struct { const char* dli_fname; void* dli_fbase; } info{nullptr, nullptr};
#else
        Dl_info info{};
        dladdr(top[i].second, &info);
#endif
        std::printf("Recorder sync caller: %llu x %s+0x%lx\n",
                    static_cast<unsigned long long>(top[i].first),
                    info.dli_fname ? info.dli_fname : "?",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)));
    }
    callers.clear();
}

std::unique_ptr<RecordChunk> Scheduler::AcquireChunk() {
    std::scoped_lock lk{recorder_mutex};
    if (free_chunks.empty()) {
        return std::make_unique<RecordChunk>();
    }
    auto chunk = std::move(free_chunks.back());
    free_chunks.pop_back();
    return chunk;
}

void Scheduler::SignalAfterHostCopies(std::function<void()> signal) {
    guest_write_epoch.fetch_add(1, std::memory_order_relaxed);
    if (!IsRecordingDeferred()) {
        WaitHostCopies();
        signal();
        return;
    }
    Gow3Copy::FlushBatch();
    deferred_signals_issued.fetch_add(1, std::memory_order_relaxed);
    Record([signal = std::move(signal), done = deferred_signals_done](vk::CommandBuffer) mutable {
        Gow3Copy::AfterCopies([signal = std::move(signal), done = std::move(done)] {
            signal();
            done->fetch_add(1, std::memory_order_release);
            WakeOrderWaiters();
        });
    });
    KickRecording(true);
}

// gow3 25 Oct 2026 diagnostics (GOW3_PROFILE): time spent in the guest-write ordering waits by
// the task that waited (g_wait_owner: offset from the image base, symbolized against the build),
// every 5 s.
extern "C" char __ImageBase;
static bool OrderWaitStatsEnabled() {
    static const bool on = std::getenv("GOW3_PROFILE") != nullptr;
    return on;
}
static void NoteOrderWait(int kind, std::chrono::steady_clock::time_point start) {
    static std::mutex mutex;
    static std::map<std::pair<const void*, int>, std::pair<u64, u64>> waits;
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lock{mutex};
    auto& entry = waits[{g_wait_owner, kind}];
    ++entry.first;
    entry.second += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count());
    if (now - last < std::chrono::seconds{5}) {
        return;
    }
    last = now;
    std::vector<std::pair<u64, std::pair<const void*, int>>> sorted;
    for (const auto& [key, value] : waits) {
        sorted.emplace_back(value.second, key);
    }
    std::ranges::sort(sorted, std::greater{});
    static const char* const kinds[] = {"deferred signals", "recorder copies", "copy threads",
                                        "chained fence at landing"};
    std::string text;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 8); ++i) {
        const auto& [ns, key] = sorted[i];
        const auto offset = key.first ? static_cast<unsigned long long>(
                                            reinterpret_cast<uintptr_t>(key.first) -
                                            reinterpret_cast<uintptr_t>(&__ImageBase))
                                      : 0ull;
        text += fmt::format(" {} by {}: {}x {:.1f} ms;", kinds[key.second],
                            key.first ? fmt::format("task +{:#x}", offset) : std::string{"draws"},
                            waits[key].first, ns / 1e6);
    }
    std::printf("Ordering waits (5 s):%s\n", text.c_str());
    std::fflush(stdout);
    waits.clear();
}

// gow3 5 Dec 2026 (an idea from the REDUX fork, GOW3_ORDER_WAIT_BLOCK): the ordering waits
// below were yield loops. In Pittsburgh (save 7) on 12 hardware threads they wait 2.6 us on
// average, 18 ms a second; held to 4 cores (affinity 0x55) 23 us, 72 ms a second, most of it the
// GPU thread waiting for the recording thread's copies. A yield loop keeps a core busy all along,
// which the recording and copy threads it waits for may need when there are few. With
// GOW3_ORDER_WAIT_BLOCK=1 a wait yields for OrderWaitSpin, then sleeps until the counter it waits
// on advances (WakeOrderWaiters), at most 1 ms at a time. Off by default: on a GTX 1050 Ti held to
// 4 cores it gave 42.3 FPS against 41.4 and 41.9, and on 2 cores/4 threads 38.7 against 38.7
// (most waits end within the spin); a CPU-bound PC with few cores was not tried.
namespace {
struct OrderWake {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<u32> sleepers{0};
};
OrderWake& OrderWakeState() {
    static OrderWake state;
    return state;
}
constexpr auto OrderWaitSpin = std::chrono::microseconds{50};
bool OrderWaitBlocks() {
    static const bool on = [] {
        const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
        const char* env = std::getenv("GOW3_ORDER_WAIT_BLOCK");
        const bool block = env && env[0] == '1';
        if (!block) {
            return false;
        }
        std::printf("Scheduler: order waits %s (%u hardware threads; GOW3_ORDER_WAIT_BLOCK)\n",
                    "yield, then block", threads);
        std::fflush(stdout);
        return true;
    }();
    return on;
}
// Waits until done(), calling help() before each look (kicks, helping the copy threads).
template <typename Done, typename Help>
void WaitOrdered(Done&& done, Help&& help) {
    const bool blocks = OrderWaitBlocks();
    const auto start = blocks ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    while (!done()) {
        help();
        if (!blocks || std::chrono::steady_clock::now() - start < OrderWaitSpin) {
            std::this_thread::yield();
            continue;
        }
        auto& wake = OrderWakeState();
        wake.sleepers.fetch_add(1, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        {
            std::unique_lock lock{wake.mutex};
            if (!done()) {
                wake.cv.wait_for(lock, std::chrono::milliseconds{1});
            }
        }
        wake.sleepers.fetch_sub(1, std::memory_order_relaxed);
    }
}
} // namespace

void WakeOrderWaiters() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    auto& wake = OrderWakeState();
    if (wake.sleepers.load(std::memory_order_relaxed) != 0) {
        std::scoped_lock lock{wake.mutex};
        wake.cv.notify_all();
    }
}

void Scheduler::WaitDeferredSignals() {
    guest_write_epoch.fetch_add(1, std::memory_order_relaxed);
    const u64 issued = deferred_signals_issued.load(std::memory_order_relaxed);
    if (deferred_signals_done->load(std::memory_order_acquire) >= issued ||
        Gow3Toggle::Disabled(Gow3Toggle::OrderedGuestWrites)) {
        return;
    }
    Gow3Stats::WaitTimer timer{Gow3Stats::host_copies_wait_ns};
    const auto start = std::chrono::steady_clock::now();
    KickRecording(true);
    // Helps the copy threads the signals wait for.
    WaitOrdered([&] { return deferred_signals_done->load(std::memory_order_acquire) >= issued; },
                [] { Gow3Copy::WaitAsync(); });
    if (OrderWaitStatsEnabled()) {
        NoteOrderWait(0, start);
    }
}

void Scheduler::WaitGuestOrder(const GuestOrder& order) {
    const auto met = [&] {
        return host_copies_done.load(std::memory_order_acquire) >= order.host_copies &&
               deferred_signals_done->load(std::memory_order_acquire) >= order.deferred_signals;
    };
    if (met()) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    WaitOrdered(met, [this] {
        KickRecording(true);
        Gow3Copy::WaitAsync();
    });
    if (OrderWaitStatsEnabled()) {
        NoteOrderWait(3, start);
    }
}

void Scheduler::WaitHostCopies() {
    guest_write_epoch.fetch_add(1, std::memory_order_relaxed);
    if (host_copies_done.load(std::memory_order_acquire) < host_copies_issued) {
        Gow3Stats::WaitTimer timer{Gow3Stats::host_copies_wait_ns};
        Gow3Stats::host_copy_waits.fetch_add(1, std::memory_order_relaxed);
        const auto start = std::chrono::steady_clock::now();
        KickRecording(true);
        WaitOrdered([this] { return host_copies_done.load(std::memory_order_acquire) >= host_copies_issued; },
                    [] {});
        if (OrderWaitStatsEnabled()) {
            NoteOrderWait(1, start);
        }
    }
    // gow3 20 Oct 2026 (idle CPU): nothing on the copy threads and nothing batched by this
    // thread (the common case): no clock reads for the statistics and no pool mutex. The
    // recorder's copies are ordered by the acquire loads of host_copies_done above (released
    // after each copy); the copy threads' by Gow3Copy::Idle's acquire load, which pairs with the
    // pool's release store made once the last task and its AfterCopies callbacks had run. The
    // caller's guest-visible write that follows therefore comes after every copy, as with
    // WaitAsync. GOW3_COPY_WAIT_BLOCK=0: Idle() is false, WaitAsync as before.
    if (Gow3Copy::Idle()) {
        return;
    }
    Gow3Stats::WaitTimer timer{Gow3Stats::copy_threads_wait_ns};
    const auto start = std::chrono::steady_clock::now();
    Gow3Copy::WaitAsync();
    if (OrderWaitStatsEnabled()) {
        NoteOrderWait(2, start);
    }
}

void Scheduler::WaitHostCopiesOver(VAddr address, u64 size) {
    static const bool ranged = [] {
        const char* env = std::getenv("GOW3_RANGED_COPY_WAIT");
        return !(env && env[0] == '0');
    }();
    const u64 issued = host_copies_issued;
    const u64 done = host_copies_done.load(std::memory_order_acquire);
    bool overlap = !ranged || issued - done > HostCopySourceSlots;
    for (u64 seq = done + 1; !overlap && seq <= issued; ++seq) {
        const HostCopySource& source = host_copy_sources[seq % HostCopySourceSlots];
        overlap = source.address < address + size && address < source.address + source.size;
    }
    if (overlap) {
        WaitHostCopies();
        return;
    }
    guest_write_epoch.fetch_add(1, std::memory_order_relaxed);
    if (Gow3Copy::Idle()) {
        return;
    }
    Gow3Stats::WaitTimer timer{Gow3Stats::copy_threads_wait_ns};
    const auto start = std::chrono::steady_clock::now();
    Gow3Copy::WaitAsync();
    if (OrderWaitStatsEnabled()) {
        NoteOrderWait(2, start);
    }
}

void Scheduler::KickRecording(bool force) {
    if (!recording_threaded) {
        return;
    }
    // Callers kick where nobody holds the raw command buffer: deferral resumes.
    direct_mode = false;
    // Batches of tens of KiB keep the queue handoff cheap relative to the work it carries.
    if (!force && full_chunks.empty() && record_chunk->Size() < 32 * 1024) {
        return;
    }
    if (full_chunks.empty() && record_chunk->Empty()) {
        return;
    }
    bool wake;
    {
        std::scoped_lock lk{recorder_mutex};
        for (auto& chunk : full_chunks) {
            recorder_queue.push_back(std::move(chunk));
        }
        if (!record_chunk->Empty()) {
            recorder_queue.push_back(std::move(record_chunk));
        }
        wake = recorder_sleeping;
        queued_chunks.store(recorder_queue.size(), std::memory_order_release);
    }
    full_chunks.clear();
    // A busy recorder picks the new chunks up by itself: waking it is a syscall per draw.
    if (wake) {
        recorder_cv.notify_one();
    }
    if (!record_chunk) {
        record_chunk = AcquireChunk();
    }
}

void Scheduler::SyncRecording() {
    if (!recording_threaded) {
        return;
    }
    KickRecording(true);
    Gow3Stats::WaitTimer timer{Gow3Stats::sync_recording_ns};
    std::unique_lock lk{recorder_mutex};
    recorder_idle_cv.wait(lk, [this] { return recorder_queue.empty() && !recorder_busy; });
}

void Scheduler::RecorderThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("gow3:VkRecorder");
#ifdef _WIN32
    Gow3Profiler::Start(GetCurrentThreadId(), "Vulkan recording thread");
#endif
    Gow3Threads::ApplyGpuThreadPriority("Vulkan recording thread");
    while (true) {
        // Spin briefly before sleeping: the next chunk usually follows within microseconds,
        // and a sleeping recorder costs the GPU thread a wake-up syscall per kick. With few
        // hardware threads (Steam Deck: 8) the spin would take time from guest threads; on <=4
        // hardware threads (4C/4T) any spin directly starves a physical core.
        // gow3 26 Nov 2026: GOW3_RECORDER_SPIN_US overrides (a laptop's integrated GPU shares the
        // package's power with the cores: a spinning core can lower the GPU's clock).
        static const auto spin_time = std::chrono::microseconds([] {
            if (const char* env = std::getenv("GOW3_RECORDER_SPIN_US")) {
                return std::clamp(std::atoi(env), 0, 2000);
            }
            const unsigned hw = Gow3Threads::Available();
            return hw >= 12 ? 200 : (hw <= 4 ? 0 : 20);
        }());
        const auto spin_until = std::chrono::steady_clock::now() + spin_time;
        for (u32 spins = 1; queued_chunks.load(std::memory_order_acquire) == 0; ++spins) {
            __builtin_ia32_pause();
            // The clock is read every 256 pauses, not per iteration.
            if (!(spins & 255) &&
                (stoken.stop_requested() || std::chrono::steady_clock::now() >= spin_until)) {
                break;
            }
        }
        std::unique_ptr<RecordChunk> chunk;
        {
            std::unique_lock lk{recorder_mutex};
            recorder_sleeping = true;
            recorder_cv.wait(lk, stoken, [this] { return !recorder_queue.empty(); });
            recorder_sleeping = false;
            if (recorder_queue.empty()) {
                return; // stop requested
            }
            chunk = std::move(recorder_queue.front());
            recorder_queue.pop_front();
            queued_chunks.store(recorder_queue.size(), std::memory_order_release);
            recorder_busy = true;
        }
        // current_cmdbuf only changes after SyncRecording(), which waits for this thread.
        chunk->Execute(current_cmdbuf);
        {
            std::scoped_lock lk{recorder_mutex};
            free_chunks.push_back(std::move(chunk));
            recorder_busy = false;
            if (recorder_queue.empty()) {
                recorder_idle_cv.notify_all();
            }
        }
    }
}

void Scheduler::Flush(SubmitInfo& info) {
    // When flushing, we only send data to the driver; no waiting is necessary.
    SubmitExecution(info);
}

void Scheduler::Flush() {
    SubmitInfo info{};
    Flush(info);
}

#ifdef _WIN32
extern "C" char __ImageBase;
extern "C" __declspec(dllimport) unsigned short __stdcall RtlCaptureStackBackTrace(
    unsigned long frames_to_skip, unsigned long frames_to_capture, void** back_trace,
    unsigned long* back_trace_hash);
#endif
namespace {
// gow3 21 Oct 2026 (GPU worker): GOW3_SUBMIT_STATS=1 (diagnostics) - the draw scheduler's
// submissions per 5 s by call stack: image offsets of the callers above SubmitExecution
// (llvm-symbolizer --obj=gow3-probe.exe 0x140000000+offset). On integrated GPUs every
// submission leaves the GPU idle while the next one is scheduled.
constexpr unsigned long SubmitStackDepth = 6;
using SubmitStack = std::array<u64, SubmitStackDepth>;
bool SubmitStatsEnabled() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_SUBMIT_STATS");
        return env && env[0] == '1';
    }();
    return on;
}
/// The callers above SubmitExecution as image offsets (zeros where the stack ends).
SubmitStack NoteSubmitCaller() {
    SubmitStack key{};
#ifdef _WIN32
    if (!SubmitStatsEnabled()) {
        return key;
    }
    constexpr unsigned long Depth = SubmitStackDepth;
    void* frames[Depth]{};
    const unsigned n = RtlCaptureStackBackTrace(2, Depth, frames, nullptr);
    for (unsigned i = 0; i < n && i < Depth; ++i) {
        key[i] = reinterpret_cast<u64>(frames[i]) - reinterpret_cast<u64>(&__ImageBase);
    }
    static std::mutex mutex;
    static std::map<std::array<u64, Depth>, u32> counts;
    static u64 total = 0;
    static auto last = std::chrono::steady_clock::now();
    std::scoped_lock lock{mutex};
    ++counts[key];
    ++total;
    if (const auto now = std::chrono::steady_clock::now(); now - last >= std::chrono::seconds{5}) {
        last = now;
        std::vector<std::pair<u32, std::array<u64, Depth>>> order;
        for (const auto& [stack, count] : counts) {
            order.emplace_back(count, stack);
        }
        std::ranges::sort(order, std::greater{});
        std::printf("Submit stats (5 s): %llu draw-scheduler submissions\n",
                    static_cast<unsigned long long>(total));
        for (size_t i = 0; i < std::min<size_t>(order.size(), 8); ++i) {
            std::printf("  %u x", order[i].first);
            for (const u64 offset : order[i].second) {
                std::printf(" %#llx", static_cast<unsigned long long>(offset));
            }
            std::printf("\n");
        }
        std::fflush(stdout);
        counts.clear();
        total = 0;
    }
#endif
    return key;
}

struct GpuCheckpoint { const char* operation{}; u64 first{},second{},sequence{}; };
std::array<GpuCheckpoint,65536> gpu_checkpoints;
std::atomic<u64> checkpoint_index{};
}
void Scheduler::Checkpoint(const char* operation,u64 first,u64 second) {
    if (!instance.HasGpuCheckpoints()) return;
    const u64 sequence=checkpoint_index.fetch_add(1);
    auto* marker=&gpu_checkpoints[sequence%gpu_checkpoints.size()];
    *marker={operation,first,second,sequence};
    Record([marker](vk::CommandBuffer commands) { commands.setCheckpointNV(static_cast<const void*>(marker)); });
}
/// Set by the buffer cache: prints which arena and guest address a GPU address belongs to.
std::function<void(u64)> g_describe_gpu_address;
void DescribeBoundAddress(u64 address);
void DumpTracedDispatches(); // vk_rasterizer.cpp, GOW3_TRACE_DISPATCH
void DumpDeviceFault(const Instance& instance) {
    if (Gow3Profiler::gpu_state) {
        std::fprintf(stderr, "GPU state at the loss: %s\n", Gow3Profiler::gpu_state().c_str());
    }
    DumpTracedDispatches();
    if (!instance.HasDeviceFault()) return;
    const auto device=instance.GetDevice();
    vk::DeviceFaultCountsEXT counts{};
    if (device.getFaultInfoEXT(&counts,nullptr)!=vk::Result::eSuccess) {
        std::fprintf(stderr,"GPU fault: no report\n");
        return;
    }
    std::vector<vk::DeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<vk::DeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
    vk::DeviceFaultInfoEXT info{};
    info.pAddressInfos=addresses.data();
    info.pVendorInfos=vendors.data();
    counts.vendorBinarySize=0;
    const auto result=device.getFaultInfoEXT(&counts,&info);
    std::fprintf(stderr,"GPU fault (%s): %s\n",vk::to_string(result).c_str(),info.description);
    for (const auto& address:addresses) {
        std::fprintf(stderr,"GPU fault address: type=%s address=%016llx precision=%llx\n",
                     vk::to_string(address.addressType).c_str(),
                     (unsigned long long)address.reportedAddress,
                     (unsigned long long)address.addressPrecision);
        if (g_describe_gpu_address) g_describe_gpu_address(address.reportedAddress);
        DescribeBoundAddress(address.reportedAddress);
    }
    for (const auto& vendor:vendors) {
        std::fprintf(stderr,"GPU fault vendor: %s code=%llx data=%llx\n",vendor.description,
                     (unsigned long long)vendor.vendorFaultCode,
                     (unsigned long long)vendor.vendorFaultData);
    }
}
void DumpGpuCheckpoints(const Instance& instance) {
    if (!instance.HasGpuCheckpoints()) return;
    const auto checkpoints=instance.GetGraphicsQueue().getCheckpointDataNV();
    const u64 recorded=checkpoint_index.load();
    // gow3 11 Nov 2026: built whole and written at once (other threads' lines cut into it), and
    // also to GOW3_CHECKPOINT_FILE when set.
    std::string report;
    char line[256];
#ifdef _WIN32
    std::snprintf(line,sizeof(line),"GPU checkpoint records: %zu; markers recorded: %llu; image base %p\n",
                  checkpoints.size(),(unsigned long long)recorded,static_cast<void*>(&__ImageBase));
#else
    std::snprintf(line,sizeof(line),"GPU checkpoint records: %zu; markers recorded: %llu\n",
                  checkpoints.size(),(unsigned long long)recorded);
#endif
    report+=line;
    u64 last=0;
    for (const auto& checkpoint:checkpoints) {
        auto* marker=static_cast<GpuCheckpoint*>(checkpoint.pCheckpointMarker);
        const auto address=reinterpret_cast<uintptr_t>(marker);
        if (address<reinterpret_cast<uintptr_t>(gpu_checkpoints.data()) ||
            address>=reinterpret_cast<uintptr_t>(gpu_checkpoints.data()+gpu_checkpoints.size())) continue;
        last=std::max(last,marker->sequence);
        std::snprintf(line,sizeof(line),"GPU checkpoint: stage=%s sequence=%llu operation=%s shaders=%016llx,%016llx\n",
                      vk::to_string(checkpoint.stage).c_str(),(unsigned long long)marker->sequence,
                      marker->operation,(unsigned long long)marker->first,(unsigned long long)marker->second);
        report+=line;
    }
    // Operations recorded after the newest marker the GPU reached; the fault is in this range.
    for (u64 sequence=last>24 ? last-24 : 0; sequence<recorded && sequence<=last+40; ++sequence) {
        const auto& marker=gpu_checkpoints[sequence%gpu_checkpoints.size()];
        std::snprintf(line,sizeof(line),"GPU pending: sequence=%llu operation=%s values=%016llx,%016llx\n",
                      (unsigned long long)marker.sequence,marker.operation,
                      (unsigned long long)marker.first,(unsigned long long)marker.second);
        report+=line;
    }
    std::fflush(stdout);
    std::fwrite(report.data(),1,report.size(),stderr);
    std::fflush(stderr);
    if (const char* path=std::getenv("GOW3_CHECKPOINT_FILE")) {
        if (std::FILE* file=std::fopen(path,"wb")) {
            std::fwrite(report.data(),1,report.size(),file);
            std::fclose(file);
        }
    }
}
void Scheduler::ReportCheckpoints() const { DumpGpuCheckpoints(instance); }

void Scheduler::Finish(std::source_location caller) {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    const bool diagnose = WaitDiagnostics::Enabled();
    const auto start = diagnose ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    SubmitInfo info{};
    SubmitExecution(info);
    const u64 submit_ns = diagnose ? std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count() : 0;
    Wait(presubmit_tick, caller, submit_ns);
}

void Scheduler::WaitSubmitted(std::source_location caller) {
    const u64 tick = CurrentTick();
    if (tick > 1) {
        Wait(tick - 1, caller);
    }
}

void Scheduler::Wait(u64 tick, std::source_location caller, u64 submit_ns) {
    const bool diagnose = WaitDiagnostics::Enabled();
    auto start = diagnose ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        Flush(info);
    }
    Gow3Stats::WaitTimer timer{Gow3Stats::tick_wait_ns};
    const auto submitted = diagnose ? std::chrono::steady_clock::now() : start;
    work_semaphore.Wait(tick);
    if (diagnose) {
        const auto completed = std::chrono::steady_clock::now();
        WaitDiagnostics::Get().Add(caller.file_name(), caller.line(),
            submit_ns + std::chrono::duration_cast<std::chrono::nanoseconds>(submitted - start).count(),
            std::chrono::duration_cast<std::chrono::nanoseconds>(completed - submitted).count());
    }
}

void Scheduler::PopPendingOperations() {
    if (num_pending_ops.load(std::memory_order_acquire) == 0) {
        return; // every draw comes here
    }
    std::unique_lock lk(pending_ops_mutex);
    // gow3: this runs on every draw and dispatch. Querying the timeline semaphore is an
    // ioctl, so it is skipped when nothing waits and done once per 32 calls (~0.3 ms; reading
    // the clock per draw instead was itself a hot spot).
    if (pending_ops.empty()) {
        return;
    }
    if (!work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        if ((++pending_polls & 31) != 0 && !Gow3Toggle::Disabled(Gow3Toggle::PendingPollLimit)) {
            return;
        }
        work_semaphore.Refresh();
    }
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        pending_ops.front().callback();
        pending_ops.pop();
        num_pending_ops.fetch_sub(1, std::memory_order_release);
    }
}

void Scheduler::AllocateWorkerCommandBuffers() {
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };

    current_cmdbuf = command_pool.Commit();
    Check(current_cmdbuf.begin(begin_info));
    ++record_serial; // gow3: a new command buffer binds nothing (RecordSerial)

    // Invalidate dynamic state so it gets applied to the new command buffer.
    dynamic_state.Invalidate();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, current_cmdbuf, true};
    }
#endif
}

vk::Result Scheduler::SubmitCommands(vk::CommandBuffer main, SubmitInfo& info, u64 signal_value) {
    std::array<vk::PipelineStageFlags, 4> stages = {
        vk::PipelineStageFlagBits::eAllCommands,
        vk::PipelineStageFlagBits::eColorAttachmentOutput,
    };
    const vk::Semaphore work = work_semaphore.Handle();
    std::array<vk::CommandBuffer, 4> cmdbufs;
    const u32 count = TakeCommandBuffers(main, cmdbufs);
    const bool wait_first = std::exchange(main_after_ahead, false);
    // The lanes of the submission before this one have to be done, and this one's own if the main
    // command buffer uses their results.
    const bool split = async_pool && count > 1;
    const SubmitInfo asked = info;
    const u64 last_lanes = std::exchange(async_tick, split ? signal_value : 0);
    if (const u64 lanes = split && wait_first ? signal_value : last_lanes) {
        stages[info.num_wait_semas] = vk::PipelineStageFlagBits::eAllCommands;
        info.AddWait(async_semaphore.get(), lanes);
    }
    if (!split) {
        info.AddSignal(work, signal_value);
        const vk::TimelineSemaphoreSubmitInfo ticks = {
            .waitSemaphoreValueCount = info.num_wait_semas,
            .pWaitSemaphoreValues = info.wait_ticks.data(),
            .signalSemaphoreValueCount = info.num_signal_semas,
            .pSignalSemaphoreValues = info.signal_ticks.data(),
        };
        return instance.GetGraphicsQueue().submit(
            vk::SubmitInfo{
                .pNext = &ticks,
                .waitSemaphoreCount = info.num_wait_semas,
                .pWaitSemaphores = info.wait_semas.data(),
                .pWaitDstStageMask = stages.data(),
                .commandBufferCount = count,
                .pCommandBuffers = cmdbufs.data(),
                .signalSemaphoreCount = info.num_signal_semas,
                .pSignalSemaphores = info.signal_semas.data(),
            },
            info.fence);
    }

    // The lanes run on the compute queue, after all earlier submissions, while the main command
    // buffer runs on the graphics queue; the submission's tick comes when both are done.
    const vk::Semaphore async = async_semaphore.get();
    const vk::PipelineStageFlags all_commands = vk::PipelineStageFlagBits::eAllCommands;
    // What the submission waits for, they wait for as well: memory being bound to the buffers
    // (BufferCache::SubmitPendingArenaBinds), without which their results are lost.
    SubmitInfo ahead = asked;
    ahead.AddWait(work, signal_value - 1);
    async_binds += asked.num_wait_semas != 0;
    const std::array<vk::PipelineStageFlags, 4> ahead_stages = {all_commands, all_commands,
                                                                all_commands, all_commands};
    const vk::TimelineSemaphoreSubmitInfo ahead_ticks = {
        .waitSemaphoreValueCount = ahead.num_wait_semas,
        .pWaitSemaphoreValues = ahead.wait_ticks.data(),
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signal_value,
    };
    const auto result = instance.GetComputeQueue().submit(vk::SubmitInfo{
        .pNext = &ahead_ticks,
        .waitSemaphoreCount = ahead.num_wait_semas,
        .pWaitSemaphores = ahead.wait_semas.data(),
        .pWaitDstStageMask = ahead_stages.data(),
        .commandBufferCount = count - 1,
        .pCommandBuffers = cmdbufs.data(),
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &async,
    });
    if (result != vk::Result::eSuccess) {
        return result;
    }
    async_waits += wait_first;
    ++async_submits;
    const std::array ticks = {
        vk::TimelineSemaphoreSubmitInfo{
            .waitSemaphoreValueCount = info.num_wait_semas,
            .pWaitSemaphoreValues = info.wait_ticks.data(),
            .signalSemaphoreValueCount = info.num_signal_semas,
            .pSignalSemaphoreValues = info.signal_ticks.data(),
        },
        vk::TimelineSemaphoreSubmitInfo{
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &signal_value,
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &signal_value,
        },
    };
    const std::array submits = {
        vk::SubmitInfo{
            .pNext = &ticks[0],
            .waitSemaphoreCount = info.num_wait_semas,
            .pWaitSemaphores = info.wait_semas.data(),
            .pWaitDstStageMask = stages.data(),
            .commandBufferCount = 1,
            .pCommandBuffers = &cmdbufs[count - 1],
            .signalSemaphoreCount = info.num_signal_semas,
            .pSignalSemaphores = info.signal_semas.data(),
        },
        vk::SubmitInfo{
            .pNext = &ticks[1],
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &async,
            .pWaitDstStageMask = &all_commands,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &work,
        },
    };
    return instance.GetGraphicsQueue().submit(submits, info.fence);
}

vk::CommandBuffer Scheduler::AheadCommandBuffer(Lane at) {
    auto& cmdbuf = ahead_cmdbufs[static_cast<u32>(at) - 1];
    if (!cmdbuf) {
        if (!async_pool && instance.GetComputeQueue()) {
            async_pool.emplace(instance, &work_semaphore, instance.GetComputeQueueFamilyIndex());
            const vk::SemaphoreTypeCreateInfo timeline = {
                .semaphoreType = vk::SemaphoreType::eTimeline,
                .initialValue = 0,
            };
            async_semaphore = Check<"asynchronous compute timeline">(
                instance.GetDevice().createSemaphoreUnique({.pNext = &timeline}));
        }
        cmdbuf = async_pool ? async_pool->Commit() : command_pool.Commit();
        Check(cmdbuf.begin(vk::CommandBufferBeginInfo{
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        }));
        // After the submissions before this one and the lanes before this one.
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        };
        cmdbuf.pipelineBarrier2(
            vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    }
    return cmdbuf;
}

u32 Scheduler::TakeCommandBuffers(vk::CommandBuffer main, std::array<vk::CommandBuffer, 4>& out) {
    u32 count = 0;
    for (auto& cmdbuf : ahead_cmdbufs) {
        if (cmdbuf) {
            out[count++] = std::exchange(cmdbuf, vk::CommandBuffer{});
        }
    }
    if (count) {
        // Before everything in the main one, which began without knowing of them (on a queue of
        // their own: before the guest reads their results).
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask =
                vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite |
                             vk::AccessFlagBits2::eHostRead,
        };
        out[count - 1].pipelineBarrier2(
            vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &after});
        for (u32 i = 0; i < count; ++i) {
            Check(out[i].end());
        }
    }
    out[count++] = main;
    return count;
}

void Scheduler::SubmitExecution(SubmitInfo& info) {
    // What the submission itself records belongs to the main command buffer, whoever asked for it.
    struct MainLane {
        Lane& lane;
        const Lane caller = std::exchange(lane, Lane::Main);
        ~MainLane() {
            lane = caller;
        }
    } const main_lane{lane};
    // GOW3_ASYNC_SUBMIT: submissions recorded earlier take submit_mutex on the recording thread,
    // so a synchronous one lets the recorder finish before it takes the mutex (and waits for it
    // below while holding it).
    const bool async_submit = AsyncSubmitEligible();
    if (async_submits_queued && !async_submit) {
        SyncRecording();
        async_submits_queued = false;
    }
    std::unique_lock lk{submit_mutex, std::try_to_lock};
    if (!lk.owns_lock()) {
        if (count_lock_waits) {
            Gow3Stats::WaitTimer timer{Gow3Stats::submit_lock_ns};
            lk.lock();
        } else {
            lk.lock();
        }
    }
    const u64 signal_value = work_semaphore.NextTick();
    // the draw scheduler's callers (GOW3_SUBMIT_STATS)
    const SubmitStack submit_stack = count_lock_waits ? NoteSubmitCaller() : SubmitStack{};

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        TracyVkCollect(profiler_ctx, current_cmdbuf);
    }
#endif

    if (on_submit) {
        on_submit(info);
    }

    EndRendering();
    if (async_submit && SubmitOnRecorder(info, signal_value)) {
        lk.unlock();
        PopPendingOperations();
        return;
    }
    if (auto* profiler = GpuProfiler::Get(); profiler && profiler->Records(this)) {
        // Until the next submission's first timestamp: mostly the GPU waiting for it.
        // GOW3_SUBMIT_STATS=1: one label per submitting call stack (which submissions leave
        // the GPU idle).
        u64 key = 0x5B317ull;
        for (const u64 offset : submit_stack) {
            key = (key ^ offset) * 0x100000001B3ull;
        }
        profiler->Mark(key, [&] {
            std::string text{"(between submissions: GPU idle)"};
            if (submit_stack[0]) {
                text += " after";
                for (const u64 offset : submit_stack) {
                    text += fmt::format(" {:#x}", offset);
                }
            }
            return text;
        });
    }
    SyncRecording();
    // Guest memory copies into staging read by this submission (copy threads).
    WaitHostCopies();
    // gow3 12 Nov 2026: an occlusion query cannot span command buffers: an open one ends in this
    // one and goes on in a new slot in the next (EndOcclusionQuery returns both).
    std::unique_lock occlusion_lock{occlusion_mutex};
    const bool occlusion_continues = occlusion_active;
    if (occlusion_continues) {
        current_cmdbuf.endQuery(*occlusion_pool, occlusion_slots.back());
    }
    if (host_read_barrier) {
#pragma push_macro("MemoryBarrier")
#undef MemoryBarrier
        const vk::MemoryBarrier to_host = {
            .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
            .dstAccessMask = vk::AccessFlagBits::eHostRead,
        };
        current_cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                                       vk::PipelineStageFlagBits::eHost, {}, to_host, {}, {});
#pragma pop_macro("MemoryBarrier")
    }
    Check(current_cmdbuf.end());

    ImGui::Core::TextureManager::Submit();
    // gow3 diagnostics: a submit the driver held for more than 8 ms (hitch reports: 70 ms in the
    // NVIDIA driver, kernel calls), with the images registered since the previous slow one.
    const auto submit_start = std::chrono::steady_clock::now();
    auto submit_result = SubmitCommands(current_cmdbuf, info, signal_value);
    queue_order.Note(signal_value);
    submitted_tick.store(signal_value, std::memory_order_release);
    if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                   submit_start)
                              .count();
        ms > 8.0) {
        static u64 last_images = 0;
        const u64 images = Gow3Stats::images_registered.load(std::memory_order_relaxed);
        std::printf("Slow submit: %.1f ms in the driver (%u wait semaphores, %u signal); %llu images "
                    "registered since the last slow one\n",
                    ms, info.num_wait_semas, info.num_signal_semas,
                    static_cast<unsigned long long>(images - last_images));
        last_images = images;
    }
    if (submit_result==vk::Result::eErrorDeviceLost) { ReportCheckpoints(); DumpDeviceFault(instance); }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    work_semaphore.Refresh();
    AllocateWorkerCommandBuffers();
    if (occlusion_continues) {
        const u32 slot = AcquireOcclusionSlot();
        occlusion_slots.push_back(slot);
        Record([pool = *occlusion_pool, slot](vk::CommandBuffer cmdbuf) {
            cmdbuf.resetQueryPool(pool, slot, 1);
            cmdbuf.beginQuery(pool, slot, {});
        });
    }
    occlusion_lock.unlock();

    // Apply pending operations
    PopPendingOperations();
}

// gow3 28 Nov 2026 (GOW3_ASYNC_SUBMIT=0: off): with a Vulkan recording thread every submission
// waited for it to record everything queued so far (SyncRecording) and then submitted on the
// calling thread: at the university on horseback ~250 submissions a frame (most for compute
// fences whose results are read back), ~6% of the draw recording thread waiting or in the
// driver. The submission is recorded instead: the recording thread, reaching it, ends the
// command buffer, submits it and begins the next one, while the caller goes on recording into
// that next one. Synchronous as before for direct recording, open occlusion queries, the GPU
// profiler and Tracy. University at 720p (CPU-bound): 43.9/43.5 vs 43.0/42.6 FPS, the draw
// recording thread's ordered tasks 13.3% -> 9.1% of its time; walk route at 1080p (GPU-bound):
// equal.
bool Scheduler::AsyncSubmitEligible() {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_ASYNC_SUBMIT");
        const bool on = !(env && env[0] == '0');
        std::printf("Scheduler: submissions %s\n",
                    on ? "on the Vulkan recording thread (GOW3_ASYNC_SUBMIT=0: on the submitting thread)"
                       : "on the submitting thread (GOW3_ASYNC_SUBMIT=0)");
        return on;
    }();
#if TRACY_GPU_ENABLED
    return false;
#endif
    if (!enabled || !IsRecordingDeferred() || GpuProfiler::Get()) {
        return false;
    }
    std::scoped_lock occlusion_lock{occlusion_mutex};
    return !occlusion_active;
}

bool Scheduler::SubmitOnRecorder(SubmitInfo& info, u64 signal_value) {
    // Still eligible: on_submit and EndRendering ran since AsyncSubmitEligible (they record
    // through Record and open no occlusion query).
    if (!IsRecordingDeferred()) {
        return false;
    }
    Record([this, info, signal_value, copies = host_copies_issued](vk::CommandBuffer cmdbuf) mutable {
        RecorderSubmit(cmdbuf, info, signal_value, copies);
    });
    // Everything recorded from here on goes into the command buffer the recording thread begins
    // after the submission (a new chunk: a chunk runs with the command buffer current at its
    // start).
    ++record_serial;
    dynamic_state.Invalidate();
    KickRecording(true);
    async_submits_queued = true;
    return true;
}

void Scheduler::RecorderSubmit(vk::CommandBuffer cmdbuf, SubmitInfo& info, u64 signal_value,
                               u64 host_copies) {
    // The recorder's own copies before this point have run (in order, on this thread); the copy
    // threads' staging writes this submission reads must be done too.
    while (host_copies_done.load(std::memory_order_acquire) < host_copies) {
        std::this_thread::yield();
    }
    if (!Gow3Copy::Idle()) {
        Gow3Copy::WaitAsync();
    }
    if (host_read_barrier) {
#pragma push_macro("MemoryBarrier")
#undef MemoryBarrier
        const vk::MemoryBarrier to_host = {
            .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
            .dstAccessMask = vk::AccessFlagBits::eHostRead,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eHost,
                               {}, to_host, {}, {});
#pragma pop_macro("MemoryBarrier")
    }
    Check(cmdbuf.end());
    vk::Result submit_result;
    {
        std::scoped_lock lk{submit_mutex};
        submit_result = SubmitCommands(cmdbuf, info, signal_value);
        queue_order.Note(signal_value);
    }
    submitted_tick.store(signal_value, std::memory_order_release);
    if (submit_result == vk::Result::eErrorDeviceLost) {
        ReportCheckpoints();
        DumpDeviceFault(instance);
    }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
    work_semaphore.Refresh();
    // The next command buffer (the recorded commands that follow are for it).
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    current_cmdbuf = command_pool.Commit();
    Check(current_cmdbuf.begin(begin_info));
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuSchedPriorityPendingOpsRunner");

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            op = std::move(priority_pending_ops.front());
            priority_pending_ops.pop();
        }

        work_semaphore.Wait(op.gpu_tick);
        if (stoken.stop_requested()) {
            break;
        }

        op.callback();
    }
}

void DynamicState::Commit(const Instance& instance, const vk::CommandBuffer& cmdbuf) {
    // A null command buffer only updates the dirty flags, exactly as recording would.
    CommitWith(instance.IsDepthBoundsSupported(), instance.IsDynamicColorWriteMaskSupported(),
               instance.IsAttachmentFeedbackLoopLayoutSupported(), [&](auto&& command) {
                   if (cmdbuf) {
                       command(cmdbuf);
                   }
               });
}

} // namespace Vulkan
