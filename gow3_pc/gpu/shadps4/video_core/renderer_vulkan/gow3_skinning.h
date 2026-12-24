// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// gow3 23 Dec 2026: The Last of Us's mesh skinning without translating its dispatches. The
// engine's deform jobs (0xab5090) write one compute dispatch per skinned mesh, ~1,500 a frame in
// the university, each with its own resource list and a label. Selecting its pipeline, walking its
// tables, copying its inputs, binding six to nine buffers and writing its label one by one took
// ~25% of the GPU command thread and ~35% of the draw recording thread, both busy all the time.
//
// Here the GPU command thread reads what the engine's Skin function (0xb6f1b0) wrote, the
// addresses of a mesh's vertices, weights, bones and result, and nothing else; the meshes of a
// command buffer go to the draw recording thread as one packet, which records one dispatch per
// kind (host_shaders/skinning.comp) and writes the labels together.
//
// GOW3_SKINNING=0: off (every dispatch translated). GOW3_SKINNING=verify: the engine's dispatches
// run, and this shader compares its results with theirs. GOW3_SKINNING_STATS=1: counts, every 5 s.
// GOW3_SKINNING_KNOWN=0: every buffer looked up for every batch (KnownMesh).

#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <vector>

#include "common/types.h"
#include "video_core/amdgpu/gow3_compute_release.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Rasterizer;
class Runtime;
class Scheduler;

class Skinning {
public:
    Skinning(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
             VideoCore::BufferCache& buffer_cache, Rasterizer& rasterizer);
    ~Skinning();

    /// Null when off or the device lacks buffer device addresses.
    static std::unique_ptr<Skinning> Create(const Instance& instance, Scheduler& scheduler,
                                            Runtime& runtime, VideoCore::BufferCache& buffer_cache,
                                            Rasterizer& rasterizer);

    // On the GPU command thread.

    /// Takes a compute dispatch into the open batch. False when it is no skinning dispatch this
    /// class knows, or it depends on one in the batch: Commit and run it as usual.
    bool Add(const AmdGpu::ComputeProgram& cs);
    /// A batch is open: its labels are taken too, and anything else commits it first.
    [[nodiscard]] bool Open() const noexcept {
        return open != nullptr;
    }
    /// GOW3_SKINNING=verify: what Add takes runs as usual too, and so do its labels.
    [[nodiscard]] bool Verifying() const noexcept {
        return verify;
    }
    void AddRelease(const AmdGpu::ComputeRelease& release);
    /// Hands the batch to the draw recording thread. Returns its labels if they are still to be
    /// written (valid until the next Add).
    std::span<const AmdGpu::ComputeRelease> Commit();
    /// Records a batch and writes its fences (Rasterizer::RunInOrder).
    static void RunTask(Rasterizer& rasterizer, const u8* data);

private:
    static constexpr u32 NumSlots = 9;
    static constexpr u32 NumKinds = 6; ///< (position, + normal, + tangent) x (previous frame)

    struct Range {
        VAddr address;
        u32 size;
    };
    struct Mesh {
        std::array<Range, NumSlots> slots; ///< in the engine's order, skinning.comp
        std::array<u32, 3> strides;
        u32 count;
        float speed_scale;
        u32 kind;
    };
    struct Batch {
        std::atomic<bool> busy{false}; ///< until the draw recording thread has run it
        std::vector<Mesh> meshes;
        std::vector<AmdGpu::ComputeRelease> releases;
        std::vector<Range> results; ///< the meshes' results, neighbours merged
    };
    struct GpuEntry { ///< skinning.comp's Entry
        std::array<u64, NumSlots> pointers;
        std::array<u32, NumSlots> sizes;
        std::array<u32, 3> strides;
        u32 count;
        float speed_scale;
        std::array<u32, 2> pad;
    };
    static_assert(sizeof(GpuEntry) == 136);
    struct Access {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u64 size;
    };
    struct Resolved {
        Range range{};
        u64 serial = 0;
        u64 pointer = 0;
        u32 size = 0;
    };
    /// What a mesh reads that never changes. The university draws ~1,500 meshes a frame, in 50
    /// batches, but only ~470 different ones: their addresses stay known between frames.
    struct KnownMesh {
        static constexpr u32 NumRanges = 5;
        std::array<Range, NumRanges> ranges{}; ///< KnownSlots; the first names the mesh
        std::array<u64, NumRanges> pointers{};
        const VideoCore::Buffer* buffer = nullptr;
        u64 epoch = 0;   ///< BufferCache::ArenaEpoch
        u64 serial = 0;  ///< the last batch that asked
        u32 changed = 0; ///< times the CPU had written it, or near it
        bool usable = false;
    };
    enum Refusal : u32 { Shape, Descriptor, Format, Stride, Overlap, NumRefusals };

    bool Refuse(Refusal reason);
    int KindOf(const AmdGpu::ComputeProgram& cs);
    bool Overlaps(const Mesh& mesh) const;
    void Run(const Batch& batch);
    u64 Resolve(const Range& range, u32& size, bool every_frame);
    const KnownMesh* Know(const Mesh& mesh);
    bool Learn(KnownMesh& known);
    void ReadKnown();
    vk::Pipeline PipelineFor(u32 kind);
    void PrintStats();

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::BufferCache& buffer_cache;
    Rasterizer& rasterizer;
    const bool verify;
    const bool stats;

    // The GPU command thread's.
    std::vector<std::unique_ptr<Batch>> batches;
    Batch* open = nullptr;
    const u32* last_code = nullptr;
    int last_kind = -1;
    std::array<u64, 128> input_filter{}; ///< the open batch's inputs, a bit per 16 KiB (hashed)

    // The draw recording thread's.
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout pipeline_layout;
    std::array<vk::UniquePipeline, NumKinds> pipelines;
    std::unique_ptr<VideoCore::Buffer> check_buffer; ///< verify's counters
    std::vector<GpuEntry> entries;
    std::array<std::vector<u32>, NumKinds> groups;
    std::vector<u32> all_groups;
    std::vector<Access> reads, writes;
    VideoCore::BufferCache::Inputs inputs; ///< BufferCache::StageInput
    std::array<Resolved, 1024> resolved{};
    u64 resolve_serial = 0;
    std::array<u8, 4096> written_again{}; ///< by range: times the CPU had written it, or near it
    static constexpr u32 KnownWays = 4;
    std::vector<KnownMesh> known_meshes; ///< KnownWays per hash of the first address
    const KnownMesh* last_known = nullptr;
    /// Of the known meshes the batch reads: their 16 KiB pages of guest memory, and the arenas.
    std::vector<u64> known_pages;
    std::array<u64, 4096> page_stamps{};
    std::vector<const VideoCore::Buffer*> known_buffers;

    std::atomic<u64> num_batches{0}, num_meshes{0}, num_groups{0}, num_ranges{0}, num_resolves{0},
        num_input_bytes{0}, num_known{0}, num_learned{0};
    std::array<std::atomic<u64>, NumRefusals> refused{};
};

} // namespace Vulkan
