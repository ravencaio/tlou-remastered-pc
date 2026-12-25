// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/gow3_skinning.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "core/memory.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/host_shaders/skinning_comp.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

namespace {
// The engine's resource list (0xb6f1b0), as in skinning.comp.
enum Slot : u32 { Result, Headers, Weights, Bones, OldBones, OldSpace, Position, Normal, Tangent };

/// A vertex attribute's descriptor the shader can read as plain floats.
bool IsFloats(const AmdGpu::Buffer& sharp, bool four) {
    return sharp.GetDataFmt() == (four ? AmdGpu::DataFormat::Format32_32_32_32
                                       : AmdGpu::DataFormat::Format32_32_32) &&
           sharp.GetNumberFmt() == AmdGpu::NumberFormat::Float && sharp.dst_sel_x == 4 &&
           sharp.dst_sel_y == 5 && sharp.dst_sel_z == 6 && (!four || sharp.dst_sel_w == 7);
}

/// What of it stays the same between frames (Skinning::KnownMesh).
constexpr std::array<u32, 5> KnownSlots{Headers, Weights, Position, Normal, Tangent};
constexpr u32 KnownPageBits = 14;
constexpr u32 PartVertices = 256; ///< skinning.comp's workgroup
constexpr u32 MaxMeshes = 4096;   ///< and its entry numbers fit 20 bits
} // namespace

std::unique_ptr<Skinning> Skinning::Create(const Instance& instance, Scheduler& scheduler,
                                           Runtime& runtime, VideoCore::BufferCache& buffer_cache,
                                           Rasterizer& rasterizer) {
    const char* env = std::getenv("GOW3_SKINNING");
    if (env && env[0] == '0') {
        return nullptr;
    }
    if (!buffer_cache.GetStreamBuffer().DeviceAddressOrZero() ||
        !instance.IsShaderInt64Supported()) {
        return nullptr;
    }
    return std::make_unique<Skinning>(instance, scheduler, runtime, buffer_cache, rasterizer);
}

Skinning::Skinning(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                   VideoCore::BufferCache& buffer_cache_, Rasterizer& rasterizer_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, buffer_cache{buffer_cache_},
      rasterizer{rasterizer_}, verify{[] {
          const char* env = std::getenv("GOW3_SKINNING");
          return env && std::string_view{env} == "verify";
      }()},
      stats{verify || [] {
          const char* env = std::getenv("GOW3_SKINNING_STATS");
          return env && env[0] == '1';
      }()} {
    const auto device = instance.GetDevice();
    std::array<vk::DescriptorSetLayoutBinding, 3> bindings{};
    for (u32 i = 0; i < bindings.size(); ++i) {
        bindings[i] = {.binding = i,
                       .descriptorType = vk::DescriptorType::eStorageBuffer,
                       .descriptorCount = 1,
                       .stageFlags = vk::ShaderStageFlagBits::eCompute};
    }
    set_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                      .offset = 0,
                                      .size = 2 * sizeof(u32)};
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    if (const char* env = std::getenv("GOW3_SKINNING_KNOWN"); !(env && env[0] == '0')) {
        known_meshes.resize(1024 * KnownWays);
    }
    if (verify) {
        check_buffer = std::make_unique<VideoCore::Buffer>(instance, 0, 64 * NumKinds * 4,
                                                           VideoCore::MemoryType::HostCached,
                                                           "Skinning check");
        std::memset(check_buffer->mapped_data.data(), 0, check_buffer->mapped_data.size());
    }
}

Skinning::~Skinning() = default;

vk::Pipeline Skinning::PipelineFor(u32 kind) {
    auto& pipeline = pipelines[kind];
    if (!pipeline) {
        const auto device = instance.GetDevice();
        const std::array<u32, 3> values{kind >> 1, kind & 1, u32(verify)};
        std::array<vk::SpecializationMapEntry, 3> map{};
        for (u32 i = 0; i < map.size(); ++i) {
            map[i] = vk::SpecializationMapEntry{
                .constantID = i, .offset = i * u32(sizeof(u32)), .size = sizeof(u32)};
        }
        const vk::SpecializationInfo specialization{
            .mapEntryCount = static_cast<u32>(map.size()),
            .pMapEntries = map.data(),
            .dataSize = sizeof(values),
            .pData = values.data(),
        };
        const auto module = CompileSPV(SKINNING_COMP, device);
        pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main",
                              .pSpecializationInfo = &specialization},
                    .layout = *pipeline_layout,
                }));
        device.destroyShaderModule(module);
    }
    return *pipeline;
}

bool Skinning::Refuse(Refusal reason) {
    refused[reason].fetch_add(1, std::memory_order_relaxed);
    return false;
}

/// The kind of a skinning shader, -1 for any other compute shader.
int Skinning::KindOf(const AmdGpu::ComputeProgram& cs) {
    const u32* code = cs.Address<const u32*>();
    if (code == last_code) {
        return last_kind;
    }
    last_code = code;
    last_kind = -1;
    // The engine's shaders start with the distance to their description.
    constexpr u32 MovVccHi = 0xBEEB03FF;
    if (!code || code[0] != MovVccHi) {
        return -1;
    }
    const auto* info = reinterpret_cast<const AmdGpu::BinaryInfo*>(code + (code[1] + 1) * 2);
    if (!info->Valid()) {
        return -1;
    }
    switch (info->shader_hash) {
    case 0x951b339e: // Cs_SkinningPosOnly, modes 2 and 3
        last_kind = 0;
        break;
    case 0x75b23a3e: // Cs_SkinningPosNormal, mode 2
        last_kind = 2;
        break;
    case 0x50d0bf57: // mode 3
        last_kind = 3;
        break;
    case 0x68306621: // Cs_SkinningPosNormalTangent, mode 2
        last_kind = 4;
        break;
    case 0x45df1f62: // mode 3
        last_kind = 5;
        break;
    default:
        break;
    }
    return last_kind;
}

bool Skinning::Overlaps(const Mesh& mesh) const {
    const auto overlap = [](const Range& a, const Range& b) {
        return a.address < b.address + b.size && b.address < a.address + a.size;
    };
    // The results of the batch: few ranges, each mesh's follows another's.
    const auto& result = mesh.slots[Result];
    for (const auto& written : open->results) {
        for (const auto& range : mesh.slots) {
            if (range.size && overlap(range, written)) {
                return true;
            }
        }
    }
    // What the batch reads: a filter first, the whole list only when it may be there.
    const u64 last = (result.address + result.size - 1) >> 14;
    for (u64 at = result.address >> 14; at <= last; ++at) {
        if (input_filter[(at >> 6) % input_filter.size()] >> (at & 63) & 1) {
            return std::ranges::any_of(open->meshes, [&](const Mesh& other) {
                return std::any_of(other.slots.begin() + 1, other.slots.end(), [&](const Range& r) {
                    return r.size && overlap(r, result);
                });
            });
        }
    }
    return false;
}

bool Skinning::Add(const AmdGpu::ComputeProgram& cs) {
    const int kind = KindOf(cs);
    if (kind < 0) {
        return false;
    }
    if (cs.dim_x == 0 || cs.dim_x > 1024 || cs.dim_y != 1 || cs.dim_z != 1 ||
        cs.num_thread_x.full != 1024 || cs.num_thread_y.full != 1 || cs.num_thread_z.full != 1 ||
        cs.settings.num_user_regs < 4) {
        return Refuse(Shape);
    }
    const auto pointer = [&](u32 i) {
        return ((u64(cs.user_data[i + 1]) << 32) | cs.user_data[i]) & 0xFFFFFFFFFFFFull;
    };
    const auto* sharps = reinterpret_cast<const AmdGpu::Buffer*>(pointer(0));
    const auto* constants = reinterpret_cast<const u32*>(pointer(2));
    const bool previous = kind & 1;
    const u32 num_attributes = 1 + (kind >> 1);

    Mesh mesh{.count = std::min(constants[0], cs.dim_x * 1024), .kind = static_cast<u32>(kind)};
    std::memcpy(&mesh.speed_scale, &constants[2], sizeof(float));
    const auto take = [&](u32 slot) {
        const auto& sharp = sharps[slot];
        if (sharp.swizzle_enable || sharp.add_tid_enable || sharp.base_address < 4096 ||
            sharp.base_address % 4 != 0 || sharp.GetSize() == 0) {
            return false;
        }
        mesh.slots[slot] = {sharp.base_address, sharp.GetSize()};
        return true;
    };
    for (const u32 slot : {Result, Headers, Weights, Bones}) {
        if (!take(slot)) {
            return Refuse(Descriptor);
        }
    }
    if (previous && (!take(OldBones) || !take(OldSpace))) {
        return Refuse(Descriptor);
    }
    if (sharps[Headers].GetStride() != 8) {
        return Refuse(Stride);
    }
    for (u32 i = 0; i < num_attributes; ++i) {
        const u32 slot = Position + i;
        if (!take(slot)) {
            return Refuse(Descriptor);
        }
        if (!IsFloats(sharps[slot], slot == Tangent)) {
            return Refuse(Format);
        }
        mesh.strides[i] = sharps[slot].GetStride();
        if (mesh.strides[i] % 4 != 0) {
            return Refuse(Stride);
        }
    }

    if (open && (open->meshes.size() >= MaxMeshes || Overlaps(mesh))) {
        // The caller commits the batch and comes back.
        return Refuse(Overlap);
    }
    if (!open) {
        const auto free = std::ranges::find_if(batches, [](const auto& batch) {
            return !batch->busy.load(std::memory_order_acquire);
        });
        open = free != batches.end() ? free->get()
                                     : batches.emplace_back(std::make_unique<Batch>()).get();
        open->meshes.clear();
        open->releases.clear();
        open->results.clear();
        input_filter.fill(0);
    }
    for (u32 slot = Headers; slot < NumSlots; ++slot) {
        const auto& range = mesh.slots[slot];
        if (!range.size) {
            continue;
        }
        const u64 last = (range.address + range.size - 1) >> 14;
        for (u64 at = range.address >> 14; at <= last; ++at) {
            input_filter[(at >> 6) % input_filter.size()] |= u64{1} << (at & 63);
        }
    }
    // The engine gives the results out one after another, 256 bytes apart at most.
    const auto& result = mesh.slots[Result];
    const auto merged = std::ranges::find_if(open->results, [&](Range& range) {
        const VAddr end = range.address + range.size;
        if (result.address >= end && result.address - end < 256) {
            range.size = static_cast<u32>(result.address + result.size - range.address);
            return true;
        }
        if (result.address < range.address &&
            range.address - (result.address + result.size) < 256) {
            range.size = static_cast<u32>(end - result.address);
            range.address = result.address;
            return true;
        }
        return false;
    });
    if (merged == open->results.end()) {
        open->results.push_back(result);
    }
    open->meshes.push_back(mesh);
    return true;
}

void Skinning::AddRelease(const AmdGpu::ComputeRelease& release) {
    open->releases.push_back(release);
}

std::span<const AmdGpu::ComputeRelease> Skinning::Commit() {
    last_code = nullptr;
    if (!open) {
        return {};
    }
    Batch* batch = open;
    open = nullptr;
    batch->busy.store(true, std::memory_order_relaxed);
    struct {
        Skinning* self;
        Batch* batch;
    } const packet{this, batch};
    const bool queued = rasterizer.RunInOrder(&RunTask, &packet, sizeof(packet));
    if (!verify) {
        // Pending until the draw recording thread is past the packet.
        for (const auto& range : batch->results) {
            rasterizer.NotePendingGpuWrite(range.address, range.size);
        }
    }
    // (That thread only reads the batch, and it is not used again before the next Add.)
    return queued ? std::span<const AmdGpu::ComputeRelease>{batch->releases}
                  : std::span<const AmdGpu::ComputeRelease>{};
}

void Skinning::RunTask(Rasterizer& rasterizer, const u8* data) {
    struct {
        Skinning* self;
        Batch* batch;
    } packet;
    std::memcpy(&packet, data, sizeof(packet));
    packet.self->Run(*packet.batch);
    AmdGpu::RunComputeReleases(rasterizer, packet.batch->releases);
    packet.batch->busy.store(false, std::memory_order_release);
}

/// The device address of what a mesh reads. Meshes share bones, and a mesh is drawn many times.
/// `every_frame`: the CPU writes it for every frame (bones), unlike the mesh itself.
u64 Skinning::Resolve(const Range& range, u32& size, bool every_frame) {
    if (!range.size) {
        size = 0;
        return 0;
    }
    const u64 key = range.address ^ u64(range.size) << 40;
    auto& known = resolved[(key * 0x9E3779B97F4A7C15ull) >> 54];
    if (known.range.address != range.address || known.range.size != range.size ||
        known.serial != resolve_serial) {
        num_resolves.fetch_add(1, std::memory_order_relaxed);
        if (every_frame && runtime.IsAhead() && range.size <= 64 * 1024) {
            if (const u64 copy = buffer_cache.StageInput(range.address, range.size, inputs)) {
                known = {range, resolve_serial, copy, range.size};
                size = range.size;
                return copy;
            }
        }
        const u32 bytes = static_cast<u32>(
            Core::Memory::Instance()->ClampRangeSize(range.address, range.size));
        if (runtime.IsAhead()) {
            // A mesh is uploaded once and stays. One the CPU keeps writing, or whose pages it
            // does, is read from a copy as bones are (its upload would make the draws wait).
            const auto written_often = [&] {
                auto& times = written_again[(key * 0x9E3779B97F4A7C15ull) >> 52];
                return buffer_cache.IsRegionCpuModified(range.address, bytes) && ++times % 64 > 3;
            };
            if (bytes <= 64 * 1024 && !every_frame && written_often()) {
                if (const u64 copy = buffer_cache.StageInput(range.address, bytes, inputs)) {
                    known = {range, resolve_serial, copy, bytes};
                    size = bytes;
                    return copy;
                }
            }
            buffer_cache.AddAhead(range.address, bytes, false);
        }
        const auto [buffer, offset] = buffer_cache.ObtainBuffer(range.address, bytes, false);
        const u64 base = buffer->DeviceAddressOrZero();
        known = {range, resolve_serial, base ? base + offset : 0, base ? bytes : 0};
        // Ranges that never change are tracked in 64 KiB pieces, as in BindBuffers.
        constexpr u64 Piece = 64 * 1024;
        const u64 lo = offset & ~(Piece - 1);
        const u64 hi = std::min<u64>((offset + bytes + Piece - 1) & ~(Piece - 1), buffer->SizeBytes());
        // (A mesh's buffers and the next meshes' lie close together.)
        const size_t recent = std::min<size_t>(reads.size(), 12);
        if (std::none_of(reads.end() - recent, reads.end(), [&](const Access& read) {
                return read.buffer == buffer && read.offset <= lo &&
                       hi <= read.offset + read.size;
            })) {
            reads.push_back({buffer, lo, hi - lo});
        }
    }
    size = known.size;
    return known.pointer;
}

/// The addresses of what `mesh` reads that never changes, null when they have to be looked up.
/// They hold until the CPU writes there, the arena gives the memory back (both show in
/// IsRegionCpuModified) or ArenaEpoch changes.
const Skinning::KnownMesh* Skinning::Know(const Mesh& mesh) {
    if (known_meshes.empty()) {
        return nullptr;
    }
    const auto same = [&](const KnownMesh& known) {
        for (u32 i = 0; i < KnownSlots.size(); ++i) {
            const auto& range = mesh.slots[KnownSlots[i]];
            if (known.ranges[i].address != range.address || known.ranges[i].size != range.size) {
                return false;
            }
        }
        return true;
    };
    // (The instances of a mesh follow one another.)
    if (last_known && last_known->serial == resolve_serial && same(*last_known)) {
        return last_known->usable ? last_known : nullptr;
    }
    KnownMesh* const set =
        &known_meshes[((mesh.slots[Headers].address * 0x9E3779B97F4A7C15ull) >> 54) * KnownWays];
    KnownMesh* known = std::find_if(set, set + KnownWays, same);
    if (known == set + KnownWays) {
        known = std::min_element(set, set + KnownWays, [](const KnownMesh& a, const KnownMesh& b) {
            return a.serial < b.serial;
        });
        *known = {};
        for (u32 i = 0; i < KnownSlots.size(); ++i) {
            known->ranges[i] = mesh.slots[KnownSlots[i]];
        }
    }
    last_known = known;
    if (known->serial == resolve_serial) {
        return known->usable ? known : nullptr;
    }
    known->serial = resolve_serial;
    const bool written = std::ranges::any_of(known->ranges, [&](const Range& range) {
        return range.size && buffer_cache.IsRegionCpuModified(range.address, range.size);
    });
    if (written || !known->usable || known->epoch != buffer_cache.ArenaEpoch()) {
        // One the CPU keeps writing, or whose pages it does, is looked up each time (Resolve).
        known->usable = !(written && known->changed++ % 64 > 3) && Learn(*known);
        if (!known->usable) {
            return nullptr;
        }
    }
    for (const auto& range : known->ranges) {
        if (!range.size) {
            continue;
        }
        const u64 last = (range.address + range.size - 1) >> KnownPageBits;
        for (u64 page = range.address >> KnownPageBits; page <= last; ++page) {
            auto& stamp = page_stamps[page % page_stamps.size()];
            const u64 value = resolve_serial << (40 - KnownPageBits) | page;
            if (stamp != value) {
                stamp = value;
                known_pages.push_back(page);
            }
        }
    }
    if (std::ranges::find(known_buffers, known->buffer) == known_buffers.end()) {
        known_buffers.push_back(known->buffer);
    }
    return known;
}

bool Skinning::Learn(KnownMesh& known) {
    num_learned.fetch_add(1, std::memory_order_relaxed);
    known.buffer = nullptr;
    for (u32 i = 0; i < KnownSlots.size(); ++i) {
        const auto& range = known.ranges[i];
        known.pointers[i] = 0;
        if (!range.size) {
            continue;
        }
        if (Core::Memory::Instance()->ClampRangeSize(range.address, range.size) != range.size) {
            return false;
        }
        if (runtime.IsAhead()) {
            buffer_cache.AddAhead(range.address, range.size, false);
        }
        const auto [buffer, offset] = buffer_cache.ObtainUnchanging(range.address, range.size);
        const u64 base = buffer ? buffer->DeviceAddressOrZero() : 0;
        if (!base || (known.buffer && known.buffer != buffer)) {
            return false;
        }
        known.buffer = buffer;
        known.pointers[i] = base + offset;
    }
    known.epoch = buffer_cache.ArenaEpoch();
    return known.buffer != nullptr;
}

/// Notes what the batch reads of the known meshes, neighbours together (a mesh's buffers follow
/// one another, and so do many meshes'): ~6 ranges a batch, not ~60.
void Skinning::ReadKnown() {
    std::ranges::sort(known_pages);
    for (size_t i = 0; i < known_pages.size();) {
        const VAddr lo = known_pages[i] << KnownPageBits;
        u64 end = known_pages[i] + 1;
        for (++i; i < known_pages.size() && known_pages[i] <= end; ++i) {
            end = known_pages[i] + 1;
        }
        const VAddr hi = end << KnownPageBits;
        if (runtime.IsAhead()) {
            runtime.AddAhead(lo, hi - lo, false, {});
        }
        for (const auto* buffer : known_buffers) {
            const VAddr from = std::max(lo, buffer->CpuAddr());
            const VAddr to = std::min<VAddr>(hi, buffer->CpuAddr() + buffer->SizeBytes());
            if (from < to) {
                reads.push_back({buffer, buffer->Offset(from), to - from});
            }
        }
    }
}

void Skinning::Run(const Batch& batch) {
    scheduler.PopPendingOperations();
    auto& stream = buffer_cache.GetStreamBuffer();
    const u64 align = instance.StorageMinAlignment();
    u64 entries_offset = 0, groups_offset = 0;
    std::array<u32, NumKinds> first_group{};
    bool ahead = false;
    for (u32 attempt = 0;; ++attempt) {
        // What is copied into the stream buffer stays there until this submission is done: one
        // that ends meanwhile (a full stream buffer) starts it over.
        const u64 tick = scheduler.CurrentTick();
        ++resolve_serial;
        reads.clear();
        writes.clear();
        inputs.Clear();
        known_pages.clear();
        known_buffers.clear();
        entries.clear();
        for (auto& list : groups) {
            list.clear();
        }
        // Together with the other batches, before the draws this submission recorded so far.
        ahead = !verify && runtime.BeginAhead();
        for (const auto& range : batch.results) {
            if (runtime.IsAhead()) {
                buffer_cache.AddAhead(range.address, range.size, true);
            }
            const auto [buffer, offset] =
                buffer_cache.ObtainBuffer(range.address, range.size, !verify);
            writes.push_back({buffer, offset, range.size});
        }
        size_t last = 0;
        for (const auto& mesh : batch.meshes) {
            const u32 index = static_cast<u32>(entries.size());
            auto& entry = entries.emplace_back();
            const auto& result = mesh.slots[Result];
            const auto within = [&](size_t i) {
                const auto& range = batch.results[i];
                return result.address >= range.address &&
                       result.address + result.size <= range.address + range.size;
            };
            if (!within(last)) {
                last = 0;
                while (last + 1 < batch.results.size() && !within(last)) {
                    ++last;
                }
            }
            const u64 base = writes[last].buffer->DeviceAddressOrZero();
            entry.pointers[Result] =
                base ? base + writes[last].offset + (result.address - batch.results[last].address) : 0;
            entry.sizes[Result] = base ? result.size : 0;
            const KnownMesh* known = Know(mesh);
            if (known) {
                num_known.fetch_add(1, std::memory_order_relaxed);
                for (u32 i = 0; i < KnownSlots.size(); ++i) {
                    entry.pointers[KnownSlots[i]] = known->pointers[i];
                    entry.sizes[KnownSlots[i]] = known->ranges[i].size;
                }
            } else {
                for (const u32 slot : KnownSlots) {
                    entry.pointers[slot] = Resolve(mesh.slots[slot], entry.sizes[slot], false);
                }
            }
            for (const u32 slot : {Bones, OldBones, OldSpace}) {
                entry.pointers[slot] = Resolve(mesh.slots[slot], entry.sizes[slot], true);
            }
            entry.strides = mesh.strides;
            entry.count = mesh.count;
            entry.speed_scale = mesh.speed_scale;
            const u32 parts = (mesh.count + PartVertices - 1) / PartVertices;
            for (u32 part = 0; part < parts; ++part) {
                groups[mesh.kind].push_back(index << 12 | part);
            }
        }
        ReadKnown();
        all_groups.clear();
        for (u32 kind = 0; kind < NumKinds; ++kind) {
            first_group[kind] = static_cast<u32>(all_groups.size());
            all_groups.insert(all_groups.end(), groups[kind].begin(), groups[kind].end());
        }
        if (all_groups.empty()) {
            if (ahead) {
                runtime.EndAhead();
            }
            return;
        }
        entries_offset = stream.Copy(entries.data(), entries.size() * sizeof(GpuEntry), align);
        groups_offset = stream.Copy(all_groups.data(), all_groups.size() * sizeof(u32), align);
        if (scheduler.CurrentTick() == tick || attempt == 3) {
            break;
        }
    }

    if (!inputs.copies.empty()) {
        const auto& buffer = buffer_cache.CopyInputs(inputs);
        for (const auto& copy : inputs.copies) {
            reads.push_back({&buffer, copy.dstOffset, copy.size});
            num_input_bytes.fetch_add(copy.size, std::memory_order_relaxed);
        }
    }
    bool hazard = false;
    for (const auto& access : writes) {
        hazard |= runtime.IsBufferAccessed(access.buffer, access.offset, access.size, !verify);
    }
    for (const auto& access : reads) {
        hazard |= runtime.IsBufferAccessed(access.buffer, access.offset, access.size, false);
    }
    if (hazard) {
        runtime.FlushBarriers();
    }
    scheduler.EndRendering();
    if (auto* profiler = GpuProfiler::Get()) {
        profiler->Mark(0x5B1BA7C4ull, [] { return std::string{"skinning (skinning.comp)"}; });
    }
    const u32 max_groups = instance.GetMaxComputeWorkGroupCountX();
    bool bound = false;
    for (u32 kind = 0; kind < NumKinds; ++kind) {
        const u32 total = static_cast<u32>(groups[kind].size());
        if (!total) {
            continue;
        }
        const vk::Pipeline pipeline = PipelineFor(kind);
        for (u32 at = 0; at < total; at += max_groups) {
            const std::array<u32, 2> push{first_group[kind] + at, std::min(total - at, max_groups)};
            const vk::Buffer check = check_buffer ? check_buffer->Handle() : stream.Handle();
            scheduler.Record([table = stream.Handle(), layout = *pipeline_layout, pipeline, push,
                              entries_offset, entries_size = entries.size() * sizeof(GpuEntry),
                              groups_offset, groups_size = all_groups.size() * sizeof(u32), check,
                              check_offset = check_buffer ? u64(kind) * 256 : entries_offset,
                              write_set = !bound || check_buffer](vk::CommandBuffer cmdbuf) {
                if (write_set) {
                    const std::array<vk::DescriptorBufferInfo, 3> infos{{
                        {table, entries_offset, entries_size},
                        {table, groups_offset, groups_size},
                        {check, check_offset, 32},
                    }};
                    std::array<vk::WriteDescriptorSet, 3> sets{};
                    for (u32 i = 0; i < sets.size(); ++i) {
                        sets[i] = {.dstBinding = i,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                   .pBufferInfo = &infos[i]};
                    }
                    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, sets);
                }
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
                cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                                     push.data());
                cmdbuf.dispatch(push[1], 1, 1);
            });
            bound = true;
        }
    }
    for (const auto& access : reads) {
        runtime.AccessBuffer(access.buffer, access.offset, access.size,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
    }
    for (const auto& access : writes) {
        runtime.AccessBuffer(access.buffer, access.offset, access.size,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             verify ? vk::AccessFlagBits2::eShaderRead
                                    : vk::AccessFlagBits2::eShaderRead |
                                          vk::AccessFlagBits2::eShaderWrite);
    }
    if (ahead) {
        runtime.EndAhead();
    }
    if (!verify) {
        for (const auto& range : batch.results) {
            rasterizer.NoteShaderWrite(range.address, range.size, 0x5B1BA7C4);
        }
    }
    num_batches.fetch_add(1, std::memory_order_relaxed);
    num_meshes.fetch_add(batch.meshes.size(), std::memory_order_relaxed);
    num_groups.fetch_add(all_groups.size(), std::memory_order_relaxed);
    num_ranges.fetch_add(batch.results.size(), std::memory_order_relaxed);
    if (stats) {
        PrintStats();
    }
}

void Skinning::PrintStats() {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds{5}) {
        return;
    }
    last = now;
    std::printf("Skinning (5 s): %llu batches, %llu meshes, %llu groups, %llu result ranges, %llu "
                "meshes known (%llu learned), %llu buffers looked up, %llu KiB of bones; refused: shape %llu, descriptor %llu, "
                "format %llu, stride %llu, "
                "overlap %llu\n",
                (unsigned long long)num_batches.exchange(0), (unsigned long long)num_meshes.exchange(0),
                (unsigned long long)num_groups.exchange(0), (unsigned long long)num_ranges.exchange(0),
                (unsigned long long)num_known.exchange(0),
                (unsigned long long)num_learned.exchange(0),
                (unsigned long long)num_resolves.exchange(0),
                (unsigned long long)num_input_bytes.exchange(0) / 1024,
                (unsigned long long)refused[Shape].exchange(0),
                (unsigned long long)refused[Descriptor].exchange(0),
                (unsigned long long)refused[Format].exchange(0),
                (unsigned long long)refused[Stride].exchange(0),
                (unsigned long long)refused[Overlap].exchange(0));
    if (check_buffer) {
        static constexpr const char* names[] = {"position", "position (move)", "normal",
                                                "normal, move", "tangent", "tangent, move"};
        for (u32 kind = 0; kind < NumKinds; ++kind) {
            // The GPU's running totals (they wrap; what matters is whether any differ).
            u32 v[8];
            std::memcpy(v, check_buffer->mapped_data.data() + kind * 256, sizeof(v));
            if (v[0]) {
                std::printf("  check %-16s %u dwords, %u differ, %u by more than 1/65536 (first: "
                            "mesh %u vertex %u dword %u ours %08x engine %08x)\n",
                            names[kind], v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
            }
        }
    }
    std::fflush(stdout);
}

} // namespace Vulkan
