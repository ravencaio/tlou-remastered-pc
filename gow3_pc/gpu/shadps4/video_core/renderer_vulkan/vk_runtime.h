// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_barrier_tracker.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class BlitHelper;
} // namespace VideoCore

namespace Vulkan {

/// gow3 diagnostics (GOW3_BARRIER_STATS=1): the shader of the draw/dispatch being recorded,
/// so barriers and copies can be counted per shader.
inline thread_local u64 g_barrier_stats_shader = 0;
bool BarrierStatsEnabled();
void NoteBarrierStat(int kind, u64 bytes = 0); // 0 barrier, 1 copy

class GpuProfiler;
class SceneTargets;

class Instance;
class Scheduler;

class Runtime {
public:
    explicit Runtime(const Instance& instance, Scheduler& scheduler);
    ~Runtime() = default;

    Scheduler& GetScheduler() {
        return scheduler;
    }

    const Instance& GetInstance() const {
        return instance;
    }

    StagingBufferPool& GetStagingPool() {
        return staging_pool;
    }

    void TickFrame();
    SceneTargets* scene_targets = nullptr;

    void CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                    std::span<const vk::BufferCopy> copies);

    void FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value);

    void InlineData(VideoCore::Buffer* dst, u64 offset, u32 value);

    bool Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                 vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                 std::optional<VideoCore::SubresourceRange> subres_range = {});

    /// GOW3_GPU_PROFILE: a profiler segment for a transfer of `image` while it lives; the
    /// segment it interrupted continues afterwards.
    class TransferMark {
    public:
        TransferMark(Runtime& runtime, const char* what, const VideoCore::Image& image);
        ~TransferMark();
        TransferMark(const TransferMark&) = delete;
        TransferMark& operator=(const TransferMark&) = delete;

    private:
        GpuProfiler* profiler = nullptr;
        u64 resume = 0;
    };
    void UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                     std::span<const vk::BufferImageCopy> upload_copies);
    void DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                       std::span<const vk::BufferImageCopy> download_copies);

    void CopyImage(VideoCore::Image* src, VideoCore::Image* dst);
    /// gow3: mip 0 of an image sharing guest memory with `dst` (texture_cache aliasing).
    void CopyAliasImage(VideoCore::Image* src, VideoCore::Image* dst, const vk::Extent3D& extent);
    void CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                             const VideoCore::Buffer* buffer, u64 offset);
    void CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice);

    void CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst);

    void CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                          const VideoCore::SubresourceRange& sub_range);
    /// gow3: the stencil aspect alone; the depth aspect and the images' flags stay as they are.
    void CopyStencil(VideoCore::Image* src, VideoCore::Image* dst);
    /// gow3: the stencil aspect into an 8-bit color image, through a buffer.
    void CopyStencilToColor(VideoCore::Image* src, VideoCore::Image* dst);

    void ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                      const VideoCore::SubresourceRange& src_range,
                      const VideoCore::SubresourceRange& dst_range);
    void ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                    const vk::ClearValue& clear_value);

    void SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing = true);

    /// `whole` (a shader reading an arena through the page table): only for the barriers, the
    /// caller notes what it can read (NoteRead).
    void AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                      vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                      bool whole = false);

    /// gow3 23 Dec 2026: compute recorded ahead of the submission's other commands
    /// (GOW3_COMPUTE_AHEAD=0: in order, as before). The Last of Us skins and simulates cloth for
    /// the next frame on the PS4's asynchronous compute queue, in parallel with this frame's
    /// draws. In order on the one graphics queue, ~70 of those jobs a frame each ended the render
    /// pass and waited for the GPU to go idle, twice, and ran alone: ~7 of 34 ms at 1440p on a
    /// GTX 1050 Ti. Between BeginAhead and EndAhead commands go to the submission's command
    /// buffers that run before the main one (Lane), where such jobs run together. Only what no
    /// command recorded in the main one touches may move: the caller names every guest range it
    /// reads or writes before using it (AddAhead), and one that conflicts brings the rest of the
    /// job back to the main command buffer.
    struct GuestRange {
        VAddr lo, hi;
    };
    bool BeginAhead();
    /// `uploads`: the guest bytes a use of [address, address + size) uploads first. False: the job
    /// is recorded in order from here on.
    bool AddAhead(VAddr address, u64 size, bool written, std::span<const GuestRange> uploads);
    [[nodiscard]] bool IsAhead() const;
    void EndAhead();
    /// Whether [address, address + size) was last written ahead, in this submission.
    [[nodiscard]] bool WrittenAhead(VAddr address, u64 size);
    /// A read by the main command buffer that AccessBuffer is not told about (vertices, indices).
    void NoteRead(const VideoCore::Buffer* buffer, u64 offset, u64 size) {
        if (ahead_enabled && buffer->is_guest_memory) {
            NoteMainRead(buffer->CpuAddr() + offset, size);
        }
    }
    static bool AheadEnabled();

    bool IsBufferAccessed(const VideoCore::Buffer* handle, u64 offset, u64 size,
                          bool check_read_access = false);

    void FlushBarriers();
    /// gow3: ranges the barrier tracker holds since the last barrier.
    size_t BarrierTrackerSize() const {
        return barrier_tracker.Size();
    }
    /// gow3: advances at every barrier flush that recorded a barrier.
    u32 AccessEpoch() const {
        return access_epoch;
    }

    /// gow3: runs before this thread changes image state (layouts, pending image
    /// barriers): the rasterizer joins its texture binding helper there (BindHelper).
    void SetImageAccessHook(void (*hook)(void*), void* context) {
        image_access_hook = hook;
        image_access_context = context;
    }
    void BeforeImageAccess() {
        if (image_access_hook) {
            image_access_hook(image_access_context);
        }
    }

private:
    void (*image_access_hook)(void*) = nullptr;
    void* image_access_context = nullptr;
    const Instance& instance;
    Scheduler& scheduler;
    std::unique_ptr<VideoCore::BlitHelper> blit_helper;
    StagingBufferPool staging_pool;
    void SyncAheadTick();
    void NoteMainRead(VAddr address, u64 size);
    void AccessAhead(const AddressRange& range, vk::PipelineStageFlags2 stage, bool read, bool write,
                     vk::AccessFlags2 write_access);
    void PrintAheadStats();
    const bool ahead_enabled = AheadEnabled();
    u64 ahead_tick = 0; ///< the submission the lists below are about
    std::vector<GuestRange> main_reads, main_writes;   ///< by the main command buffer
    std::vector<GuestRange> ahead_reads, ahead_writes; ///< by the jobs ahead of it
    std::vector<GuestRange> ahead_results; ///< copied by the results lane, after all of the jobs
    std::vector<GuestRange> late_pages;    ///< marked in ahead_pages after a read of them
    std::vector<GuestRange> job_reads, job_writes;     ///< by the job being recorded
    /// 16 KiB pages of guest memory a job ahead ever used: main_reads has the reads of these.
    std::vector<u64> ahead_pages;
    /// The pages the main command buffer read, modulo 2 GiB of addresses: what is known of the
    /// others.
    std::array<u64, 2048> main_pages{};
    /// The same, hashed, of what the main command buffer writes, of what the lanes write or
    /// upload and of all they use: the lists above are only searched where these are set.
    std::array<u64, 2048> main_write_pages{}, ahead_write_pages{}, ahead_used_pages{};
    u64 ahead_start = 0;        ///< the submission in which noting reads began
    bool upload_in_order = false; ///< the job's uploads go between the jobs, not before them
    std::vector<GuestRange> ahead_uploads; ///< before the jobs or between them
    bool main_uses_ahead = false; ///< Scheduler::MainUsesAhead for this submission
    void NoteMainUse(VAddr lo, VAddr hi, bool written);
    std::array<GuestRange, 256> main_read_memo{};
    struct AheadBarriers {
        BarrierTracker tracker;
        vk::MemoryBarrier2 barrier{};
    };
    std::array<AheadBarriers, 3> ahead_barriers; ///< by lane, but the main one
    enum AheadCount : u32 {
        Moved, LatePages, ReadsMainWrite, WritesMainRead, WritesResult, UploadConflict, NumAheadCounts
    };
    std::array<u64, NumAheadCounts> ahead_counts{};
    BarrierTracker barrier_tracker;
    VideoCore::Image::Barriers image_barriers;
    vk::MemoryBarrier2 memory_barrier{};
    // gow3: ranges inserted into barrier_tracker since its last Clear(); re-inserting a
    // contained range is a no-op, and draws re-bind the same ranges constantly.
    struct AccessMemo {
        u64 resource;
        u64 start;
        u64 end;
        u32 epoch;
        u32 access;
    };
    std::array<AccessMemo, 512> access_memo{};
    u32 access_epoch = 1;
    /// gow3 24 Dec 2026 (GOW3_READ_PAGES=0: off, all in barrier_tracker): the 4 KiB pages read
    /// since the last barrier, 64 to an entry; what barrier_tracker has of reads, as precise, for
    /// one table access instead of a tree insertion. An entry of an older epoch is free, one of
    /// other pages sends the new ones to barrier_tracker.
    struct ReadPages {
        u64 resource;
        u32 block; ///< offset / 256 KiB
        u32 epoch;
        u64 pages;
    };
    static constexpr u32 ReadPagesBits = 12;
    static constexpr u64 MaxReadPagesSize = 1024 * 1024;
    std::array<ReadPages, 1u << ReadPagesBits> read_pages{};
    static u32 ReadPagesIndex(u64 resource, u64 block) {
        return static_cast<u32>(((resource >> 4) + block) * 0x9E3779B97F4A7C15ull >>
                                (64 - ReadPagesBits));
    }
    /// The pages of `block` in the byte range [first, last].
    static u64 PagesOf(u64 block, u64 first, u64 last) {
        const u64 lo = first >> 18 == block ? first >> 12 & 63 : 0;
        const u64 hi = last >> 18 == block ? last >> 12 & 63 : 63;
        return ~u64{0} << lo & ~u64{0} >> (63 - hi);
    }
    bool ArePagesRead(const AddressRange& range) const;
    void MarkPagesRead(const AddressRange& range);
};

} // namespace Vulkan
