// SPDX-License-Identifier: GPL-2.0-or-later
// gow3 12 Dec 2026: NDGI shadow draw, the step-2 mini-backend of tlou-renderer/ndgi/FEASIBILITY.md
// (record layout: shim/gow3_ndgi_shadow.h). A draw captured from the engine's render API by the
// game-side hooks is redrawn here, apart from the PM4 path:
//  - its VS and PS are translated from the Gnmx shader structs' code and registers;
//  - every resource the translator finds is matched to the NDGI API slot it came from through the
//    shader's input usage slots (tagged user data), and bound from that slot's captured
//    descriptor and contents (constants and geometry are copies taken at the NDGI call);
//  - pipeline state comes from the NDGI state objects and the render target registers.
// Only the sampled images come from the current renderer (render targets the GPU wrote, looked up
// by T#). After the original draw of the same pass the shadow draw renders into its own image,
// both are read back, compared, and written to GOW3_NDGI_SHADOW_DIR (a stall: diagnostics only).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "gow3_ndgi_shadow.h"
#include "gow3_toggles.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"

extern thread_local bool gow3_assert_throws; // shim/common/assert.cpp

namespace {

std::mutex jobs_mutex;
// Records are variable-size (header + the used part of the pool): malloc'd copies.
struct JobFree {
    void operator()(NdgiShadowJob* job) const {
        std::free(job);
    }
};
using JobPtr = std::unique_ptr<NdgiShadowJob, JobFree>;
JobPtr CopyJob(const NdgiShadowJob* job) {
    const size_t bytes = NDGI_SHADOW_JOB_BYTES(job);
    auto* copy = static_cast<NdgiShadowJob*>(std::malloc(bytes));
    std::memcpy(copy, job, bytes);
    return JobPtr(copy);
}
std::deque<JobPtr> jobs;

u64 TargetHash() {
    static const u64 hash = [] {
        const char* env = std::getenv("GOW3_NDGI_SHADOW");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    return hash;
}

// Gnm input usage slot (4 bytes): usage type, API slot, start register, flags (bit 0: 8 dwords).
struct UsageSlot {
    u8 type, api_slot, start, flags;
    u32 Dwords() const {
        switch (type) {
        case 0x12: // fetch shader pointer
        case 0x13: case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1a:
        case 0x1b: // pointers
            return 2;
        default:
            return (flags & 1) ? 8 : 4;
        }
    }
};

struct StageView {
    const NdgiShadowShader* shader;
    const NdgiShadowStage* res;
    bool pixel;
    std::vector<UsageSlot> slots;
    u32 RegsOffset() const { return 8; }
    u32 SlotsOffset() const { return pixel ? 0x3c : 0x28; }
};

StageView MakeStage(const NdgiShadowShader& shader, const NdgiShadowStage& res, bool pixel) {
    StageView v{&shader, &res, pixel, {}};
    const u32 count = shader.gnmx[3];
    for (u32 i = 0; i < count && v.SlotsOffset() + i * 4 + 4 <= NDGI_SHADOW_SHADER_BYTES; ++i) {
        UsageSlot s;
        std::memcpy(&s, shader.gnmx + v.SlotsOffset() + i * 4, 4);
        v.slots.push_back(s);
    }
    return v;
}

// A stage's user data as the game's binder (Gnmx) lays it out from the input usage slots:
// registers 0-15 in `ud`, 16 and up in the extended user data table `ext`.
struct UserData {
    std::array<u32, 16> ud{};
    std::array<u32, 256> ext{};
    std::array<u32, 64> vb_table{};
    std::vector<u8> srt_block; // the record's block copy, its buffer addresses pointing at copies
    std::string error;
};

void Put(UserData& out, u32 reg, const u32* src, u32 dwords) {
    for (u32 i = 0; i < dwords; ++i) {
        const u32 r = reg + i;
        if (r < 16) {
            out.ud[r] = src[i];
        } else if (r - 16 < out.ext.size()) {
            out.ext[r - 16] = src[i];
        }
    }
}

void PutPointer(UserData& out, u32 reg, const void* p) {
    const u64 v = reinterpret_cast<u64>(p);
    const u32 words[2] = {u32(v), u32(v >> 32)};
    Put(out, reg, words, 2);
}

// `tagged`: every non-pointer register holds 0xA5000000 | register (a map from flattened user
// data positions back to registers, and so to usage slots).
void BuildUserData(const StageView& st, const NdgiShadowJob& job, UserData& out, bool tagged) {
    for (const auto& slot : st.slots) {
        const u32 dwords = slot.Dwords();
        std::array<u32, 8> src{};
        bool pointer = false;
        switch (slot.type) {
        case 0x00: // resource: image T# or buffer V#
            std::memcpy(src.data(), st.res->textures[slot.api_slot % NDGI_SHADOW_SLOTS], 32);
            break;
        case 0x01: // sampler
            std::memcpy(src.data(), st.res->samplers[slot.api_slot % NDGI_SHADOW_SLOTS], 16);
            break;
        case 0x02: // constant buffer V#
            std::memcpy(src.data(), st.res->cbs[slot.api_slot % NDGI_SHADOW_SLOTS].words, 16);
            break;
        case 0x12: // fetch shader
            PutPointer(out, slot.start, reinterpret_cast<const void*>(st.shader->fetch_shader));
            pointer = true;
            break;
        case 0x17: // vertex buffer table
            for (u32 e = 0; e < job.element_count; ++e) {
                const u32 at = job.elements[e].user_data_slot * 4;
                if (at + 4 <= out.vb_table.size()) {
                    std::memcpy(&out.vb_table[at], job.elements[e].vsharp, 16);
                }
            }
            PutPointer(out, slot.start, out.vb_table.data());
            pointer = true;
            break;
        case 0x1b: // extended user data
            PutPointer(out, slot.start, out.ext.data());
            pointer = true;
            break;
        case 0x0a: { // user SRT: the record's copy of the resource block and what it points at
            // (the frame memory the game built them in holds other data by DrawRecord time)
            static const bool srt_on = std::getenv("GOW3_NDGI_SRT") != nullptr;
            if (!srt_on) {
                out.error = "user SRT (GOW3_NDGI_SRT=1 takes it)";
                return;
            }
            const u32 s = st.pixel ? 1 : 0;
            const NdgiSrtCopy& c = job.srt_copy[s];
            if (!job.srt_dwords[s] || !c.block_bytes) {
                out.error = "SRT slot without a copied resource block in the record";
                return;
            }
            if (c.truncated) {
                out.error = fmt::format("SRT: {} block buffers larger than the copy", c.truncated);
                return;
            }
            out.srt_block.assign(job.pool + c.block_offset, job.pool + c.block_offset + c.block_bytes);
            for (u32 i = 0; i < c.buffers; ++i) {
                const u32 at = c.constants * 16 + i * 8;
                if (c.buffer_bytes[i] && at + 8 <= out.srt_block.size()) {
                    const u64 host = reinterpret_cast<u64>(job.pool + c.buffer_offset[i]);
                    std::memcpy(out.srt_block.data() + at, &host, 8);
                }
            }
            // (0xdd3670 writes from register 0: the record's copies are of that layout)
            if (slot.start != 0) {
                out.error = fmt::format("SRT slot at register {}", slot.start);
                return;
            }
            u32 words[16];
            std::memcpy(words, job.srt[s], sizeof(words));
            const u32 at = 0;
            const u64 block = reinterpret_cast<u64>(out.srt_block.data());
            words[at] = u32(block), words[at + 1] = u32(block >> 32);
            if (c.extra_bytes) {
                const u64 extra = reinterpret_cast<u64>(job.pool + c.extra_offset);
                words[at + 2] = u32(extra), words[at + 3] = u32(extra >> 32);
            }
            // The registers from the slot to the next slot (V#s after the pointers, past the
            // slot's own size), from the record's user data mirror.
            u32 end = 16;
            for (const auto& other : st.slots) {
                if (other.start > slot.start && other.start < end) end = other.start;
            }
            if (slot.start < end) {
                Put(out, slot.start, words + slot.start, std::min<u32>(job.srt_dwords[s], end) - slot.start);
            }
            pointer = true; // (the walker reads through it in both user data builds)
            break;
        }
        default:
            out.error = fmt::format("usage type {:#x} (api slot {}) not handled", slot.type, slot.api_slot);
            return;
        }
        if (pointer) {
            continue;
        }
        if (tagged) {
            for (u32 i = 0; i < dwords; ++i) {
                src[i] = 0xA5000000u | (slot.start + i);
            }
        }
        Put(out, slot.start, src.data(), dwords);
    }
}

const UsageSlot* SlotOfRegister(const StageView& st, u32 reg) {
    for (const auto& slot : st.slots) {
        if (reg >= slot.start && reg < slot.start + slot.Dwords()) {
            return &slot;
        }
    }
    return nullptr;
}

u32 CodeWords(const u32* code) {
    constexpr u32 token_mov_vcchi = 0xBEEB03FF;
    const AmdGpu::BinaryInfo* info = nullptr;
    if (code[0] == token_mov_vcchi) {
        const auto* candidate = std::bit_cast<const AmdGpu::BinaryInfo*>(code + (code[1] + 1) * 2);
        if (candidate->Valid()) {
            info = candidate;
        }
    }
    for (const u32* it = code; !info && it < code + 0x4000; ++it) {
        if (const auto* candidate = std::bit_cast<const AmdGpu::BinaryInfo*>(it); candidate->Valid()) {
            info = candidate;
        }
    }
    return info ? info->length / 4 : 0;
}

// The OrbShdr hash of the shader whose code starts at `code` (0: none found).
u64 ShaderHashAt(u64 code) {
    if (!code) {
        return 0;
    }
    const u32* words = reinterpret_cast<const u32*>(code);
    const u32 n = CodeWords(words);
    if (!n) {
        return 0;
    }
    const auto* info = std::bit_cast<const AmdGpu::BinaryInfo*>(words + n - sizeof(AmdGpu::BinaryInfo) / 4);
    for (const u32* it = words; it < words + 0x4000; ++it) {
        if (const auto* c = std::bit_cast<const AmdGpu::BinaryInfo*>(it); c->Valid()) {
            return c->shader_hash;
        }
    }
    (void)info;
    return 0;
}

// Host-visible buffer for constants, geometry and read-backs.
struct HostBuffer {
    vk::Device device;
    vk::Buffer buffer;
    vk::DeviceMemory memory;
    u8* data{};
    vk::DeviceSize size{};
    ~HostBuffer() {
        if (memory) {
            device.unmapMemory(memory);
            device.freeMemory(memory);
        }
        if (buffer) {
            device.destroyBuffer(buffer);
        }
    }
};

u32 MemoryType(const Vulkan::Instance& instance, u32 bits, vk::MemoryPropertyFlags flags) {
    const auto props = instance.GetPhysicalDevice().getMemoryProperties();
    for (u32 i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    return ~0u;
}

std::unique_ptr<HostBuffer> MakeHostBuffer(const Vulkan::Instance& instance, vk::DeviceSize size,
                                           vk::BufferUsageFlags usage) {
    auto b = std::make_unique<HostBuffer>();
    b->device = instance.GetDevice();
    b->size = std::max<vk::DeviceSize>(size, 256);
    b->buffer = b->device.createBuffer({.size = b->size, .usage = usage}).value;
    const auto req = b->device.getBufferMemoryRequirements(b->buffer);
    b->memory = b->device
                    .allocateMemory({.allocationSize = req.size,
                                     .memoryTypeIndex = MemoryType(instance, req.memoryTypeBits,
                                                                   vk::MemoryPropertyFlagBits::eHostVisible |
                                                                       vk::MemoryPropertyFlagBits::eHostCoherent)})
                    .value;
    (void)b->device.bindBufferMemory(b->buffer, b->memory, 0);
    b->data = static_cast<u8*>(b->device.mapMemory(b->memory, 0, b->size).value);
    std::memset(b->data, 0, b->size);
    return b;
}

// Reused host buffers and descriptor pools of NDGI draws (one allocation each per draw cost
// ~0.8 ms of the recording thread per draw).
std::mutex reuse_mutex;
std::array<std::vector<std::unique_ptr<HostBuffer>>, 24> free_buffer_classes;
vk::DeviceSize free_buffer_bytes = 0;
// Per-draw CPU profile of the takeover (GPU thread only): ns per phase, new buffers and pools.
struct NdgiProfile {
    std::array<u64, 12> ns{};
    u64 new_buffers = 0, new_pools = 0;
    std::chrono::steady_clock::time_point last;
    void Start() { last = std::chrono::steady_clock::now(); }
    void Mark(u32 phase) {
        const auto now = std::chrono::steady_clock::now();
        ns[phase] += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count());
        last = now;
    }
};
NdgiProfile ndgi_profile;
std::vector<vk::DescriptorPool> free_pools;

// Size classes: powers of two from 4 KiB. A buffer goes back to its class until the free ones
// hold 256 MiB (a frame of mesh draws keeps a few hundred in flight; creating one costs ~50 us).
u32 HostBufferClass(vk::DeviceSize size) {
    u32 c = 0;
    while ((vk::DeviceSize(4096) << c) < size) {
        ++c;
    }
    return c;
}

std::unique_ptr<HostBuffer> AcquireHostBuffer(const Vulkan::Instance& instance, vk::DeviceSize size) {
    const u32 c = HostBufferClass(size);
    {
        std::scoped_lock lk{reuse_mutex};
        if (c < free_buffer_classes.size() && !free_buffer_classes[c].empty()) {
            auto buffer = std::move(free_buffer_classes[c].back());
            free_buffer_classes[c].pop_back();
            free_buffer_bytes -= buffer->size;
            return buffer;
        }
    }
    ++ndgi_profile.new_buffers;
    return MakeHostBuffer(instance, vk::DeviceSize(4096) << c,
                          vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
                              vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eIndexBuffer);
}

void ReleaseHostBuffer(std::unique_ptr<HostBuffer> b) {
    if (!b) {
        return;
    }
    const u32 c = HostBufferClass(b->size);
    std::scoped_lock lk{reuse_mutex};
    if (c < free_buffer_classes.size() && (vk::DeviceSize(4096) << c) == b->size &&
        free_buffer_bytes + b->size <= 256ull << 20) {
        free_buffer_bytes += b->size;
        free_buffer_classes[c].push_back(std::move(b));
    }
}

// Packed float formats for the comparison.
float Float11(u32 v) {
    const u32 e = (v >> 6) & 0x1f, m = v & 0x3f;
    if (e == 0) return std::ldexp(float(m) / 64.0f, -14);
    if (e == 31) return m ? NAN : INFINITY;
    return std::ldexp(1.0f + float(m) / 64.0f, int(e) - 15);
}
float Float10(u32 v) {
    const u32 e = (v >> 5) & 0x1f, m = v & 0x1f;
    if (e == 0) return std::ldexp(float(m) / 32.0f, -14);
    if (e == 31) return m ? NAN : INFINITY;
    return std::ldexp(1.0f + float(m) / 32.0f, int(e) - 15);
}

float Half(u16 h) {
    const u32 e = (h >> 10) & 0x1f, m = h & 0x3ff;
    const float s = (h & 0x8000) ? -1.0f : 1.0f;
    if (e == 0) return s * std::ldexp(float(m) / 1024.0f, -14);
    if (e == 31) return m ? NAN : s * INFINITY;
    return s * std::ldexp(1.0f + float(m) / 1024.0f, int(e) - 15);
}

u32 BytesPerPixel(vk::Format format) {
    switch (format) {
    case vk::Format::eR16G16B16A16Sfloat:
        return 8;
    case vk::Format::eR8G8Unorm:
    case vk::Format::eR16Sfloat:
        return 2;
    case vk::Format::eR8Unorm:
        return 1;
    case vk::Format::eB10G11R11UfloatPack32:
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eR32Sfloat:
    case vk::Format::eR16G16Sfloat:
        return 4;
    default:
        return 0;
    }
}

bool DecodePixel(vk::Format format, const u8* p, float rgb[3]) {
    u32 v = 0;
    std::memcpy(&v, p, std::min<u32>(BytesPerPixel(format), 4));
    switch (format) {
    case vk::Format::eR16G16B16A16Sfloat: {
        u16 h[3];
        std::memcpy(h, p, 6);
        rgb[0] = Half(h[0]), rgb[1] = Half(h[1]), rgb[2] = Half(h[2]);
        return true;
    }
    case vk::Format::eR16G16Sfloat:
        rgb[0] = Half(u16(v)), rgb[1] = Half(u16(v >> 16)), rgb[2] = 0;
        return true;
    case vk::Format::eR16Sfloat:
        rgb[0] = Half(u16(v)), rgb[1] = rgb[2] = 0;
        return true;
    case vk::Format::eR32Sfloat:
        std::memcpy(&rgb[0], p, 4);
        rgb[1] = rgb[2] = 0;
        return true;
    case vk::Format::eR8G8Unorm:
        rgb[0] = p[0] / 255.0f, rgb[1] = p[1] / 255.0f, rgb[2] = 0;
        return true;
    case vk::Format::eR8Unorm:
        rgb[0] = p[0] / 255.0f, rgb[1] = rgb[2] = 0;
        return true;
    case vk::Format::eB10G11R11UfloatPack32:
        rgb[0] = Float11(v & 0x7ff);
        rgb[1] = Float11((v >> 11) & 0x7ff);
        rgb[2] = Float10(v >> 22);
        return true;
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
        rgb[0] = p[0] / 255.0f, rgb[1] = p[1] / 255.0f, rgb[2] = p[2] / 255.0f;
        return true;
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
        rgb[0] = p[2] / 255.0f, rgb[1] = p[1] / 255.0f, rgb[2] = p[0] / 255.0f;
        return true;
    default:
        return false;
    }
}

void WritePpm(const std::string& path, vk::Format format, const u8* data, u32 w, u32 h, float scale) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    std::vector<u8> row(w * 3);
    for (u32 y = 0; y < h; ++y) {
        for (u32 x = 0; x < w; ++x) {
            float rgb[3]{};
            DecodePixel(format, data + (size_t(y) * w + x) * BytesPerPixel(format), rgb);
            for (u32 c = 0; c < 3; ++c) {
                const float v = std::pow(std::clamp(rgb[c] * scale, 0.0f, 1.0f), 1.0f / 2.2f);
                row[x * 3 + c] = u8(v * 255.0f + 0.5f);
            }
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

// Pixel comparison of two read-backs of `format` (the formats DecodePixel knows, 4 bytes each).
struct Comparison {
    std::string text;
    u64 decoded = 0;
    float peak = 0;
};
Comparison ComparePixels(vk::Format format, const u8* a_data, const u8* b_data, u64 pixels) {
    Comparison c;
    double sum = 0, worst = 0;
    u64 differing = 0, words_differing = 0;
    const u32 bpp = BytesPerPixel(format);
    for (u64 p = 0; bpp && p < pixels; ++p) {
        float a[3], o[3];
        if (!DecodePixel(format, a_data + p * bpp, a) || !DecodePixel(format, b_data + p * bpp, o)) {
            break;
        }
        ++c.decoded;
        words_differing += std::memcmp(a_data + p * bpp, b_data + p * bpp, bpp) != 0;
        double d = 0;
        for (u32 ch = 0; ch < 3; ++ch) {
            if (std::isnan(a[ch]) && std::isnan(o[ch])) {
                continue;
            }
            d = std::max<double>(d, std::fabs(double(a[ch]) - double(o[ch])));
            c.peak = std::max(c.peak, o[ch]);
        }
        sum += d;
        worst = std::max(worst, d);
        differing += d > 1e-3;
    }
    if (c.decoded) {
        c.text = fmt::format("compared {} pixels: {} not bit-identical, mean |diff| {:.6f}, max {:.6f}, "
                             "{:.3f}% over 0.001 (peak {:.3f})",
                             c.decoded, words_differing, sum / c.decoded, worst, 100.0 * differing / c.decoded, c.peak);
    } else {
        c.text = fmt::format("format {} not compared", vk::to_string(format));
    }
    return c;
}

} // namespace
namespace Vulkan {
struct NdgiProgram;
}
namespace {

std::mutex programs_mutex;
std::map<std::tuple<u64, u64, u32, u64, u32, u64>, std::unique_ptr<Vulkan::NdgiProgram>> programs;

// GOW3_NDGI_TAKEOVER: records waiting for their PM4 draw packet (by cmdptr; command buffer memory
// is reused every frame, so one address may hold several frames' records, oldest first), and the
// ones a packet claimed, in PM4 order, for the recording thread.
std::mutex takeover_mutex;
std::map<u64, std::deque<JobPtr>> takeover_waiting;
size_t takeover_waiting_count = 0, takeover_waiting_bytes = 0;
std::deque<std::pair<u64, u64>> takeover_arrival; // (cmdptr, sequence), oldest first
std::atomic<u64> takeover_evicted{0};
std::atomic<u64> takeover_submitted{0}, takeover_claimed{0}, takeover_far{0}, takeover_mismatch{0};
std::deque<JobPtr> takeover_ready;
// SetTargets calls waiting for the PM4 stream to pass their first packet (by address, oldest
// first), in arrival order for dropping ones never passed; the last one passed. A per-address
// counter lets every other packet skip the lock.
std::map<u64, std::deque<std::pair<u64, NdgiTakeoverTargets>>> takeover_targets_at; // (arrival, call)
std::deque<std::pair<u64, u64>> takeover_targets_order;                            // (address, arrival)
u64 takeover_targets_arrival = 0;
std::optional<NdgiTakeoverTargets> takeover_stream_targets;
std::array<std::atomic<u32>, 4096> takeover_targets_buckets{};
std::atomic<u64> takeover_targets_passed{0}, takeover_targets_dropped{0};
u32 TargetsBucket(u64 address) {
    return u32((address >> 2) ^ (address >> 14)) & 4095;
}

struct TakeoverConfig {
    std::vector<u32> hashes;
    bool all = false;   // "*": every draw
    bool check = false; // ":check": compare with the PM4 draw every 5 s
    bool list = false;  // ":list": prepare only, report what could be taken over
    bool Wants(u32 ps) const {
        return all || std::find(hashes.begin(), hashes.end(), ps) != hashes.end();
    }
};
const TakeoverConfig& Takeover() {
    static const TakeoverConfig config = [] {
        TakeoverConfig c;
        const char* env = std::getenv("GOW3_NDGI_TAKEOVER");
        if (!env || !*env) {
            return c;
        }
        const char* p = env;
        c.all = *p == '*';
        while (!c.all && *p && *p != ':') {
            char* end = nullptr;
            c.hashes.push_back(u32(std::strtoull(p, &end, 16)));
            if (!end || end == p) {
                break;
            }
            p = *end == ',' ? end + 1 : end;
        }
        c.check = std::strstr(env, ":check") != nullptr;
        c.list = std::strstr(env, ":list") != nullptr;
        return c;
    }();
    return config;
}

// Takeover counters, printed every 10 s.
struct TakeoverListed {
    u64 count = 0;
    std::string what;
};
struct TakeoverStats {
    u64 drawn = 0, no_record = 0, other_shader = 0, failed = 0, checked = 0, stale = 0, listed = 0;
    u64 srt_gpu_written = 0; // block V#s the GPU wrote: read from the buffer cache, not the copy
    u64 no_address = 0;      // draws without their packet's address
    u64 inherited_viewport = 0; // records without a viewport (taken from the registers)
    u64 other_viewport = 0;     // records with a viewport other than the registers' (leftovers)
    u64 jittered = 0;           // draws given the upscaler's jitter (scene depth)
    std::map<std::string, u64> failures;
    std::map<std::pair<u32, u32>, TakeoverListed> list; // ":list": draws that could be taken over
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    double prepare_ms = 0;
} takeover_stats;

} // namespace

namespace Vulkan {

// A translated NDGI program: both stages, the descriptor layout the translator's bindings give
// and the pipeline (fixed state from the first job: the key holds what may change it).
struct NdgiBuilt {
    std::unique_ptr<Shader::Info> info;
    Shader::RuntimeInfo runtime{};
    std::vector<u32> spv;
    std::optional<Shader::Gcn::FetchShaderData> fetch;
};

struct NdgiProgram {
    Shader::Pools pools;
    std::array<NdgiBuilt, 2> st;
    std::vector<vk::DescriptorSetLayoutBinding> layout_bindings;
    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout layout;
    vk::ShaderModule vs_module, ps_module;
    vk::Pipeline pipeline;
    std::vector<vk::VertexInputAttributeDescription> attributes;
    std::vector<vk::VertexInputBindingDescription> vbindings;
    std::vector<u32> attribute_slots; // vertex buffer table slot of each attribute
    vk::PrimitiveTopology topology{};
    bool blending = false;
    u32 write_mask = 0;
    std::string error; // set once: every later draw of this program falls back
};

// One draw: its user data, resources, descriptor set and geometry.
struct NdgiDraw {
    vk::Device device;
    NdgiProgram* program{};
    std::array<StageView, 2> views;
    std::array<UserData, 2> ud, tags;
    vk::DescriptorPool pool;
    vk::DescriptorSet set;
    std::vector<std::unique_ptr<HostBuffer>> buffers;
    std::unique_ptr<HostBuffer> vertex, index;
    u32 index_count{}, instance_count{1};
    std::vector<vk::DeviceSize> voffsets;
    Shader::PushData push{};
    vk::Viewport viewport{};
    vk::Rect2D scissor{};
    std::array<float, 4> blend_factor{};
    std::string mapping; // resources as found (printed with a differing check)
    bool trace = true;   // build `mapping` (a few us per draw)
    std::vector<VideoCore::ImageId> sampled; // texture cache images the draw samples
    // Their ranges, transitioned for reading only when the draw is recorded (a draw that falls
    // back to PM4 must leave no barrier behind: one flushed later in the PM4 stream could hit an
    // image bound as a target).
    std::vector<std::pair<VideoCore::ImageId, VideoCore::SubresourceRange>> reads;
    ~NdgiDraw() {
        for (auto& b : buffers) {
            ReleaseHostBuffer(std::move(b));
        }
        ReleaseHostBuffer(std::move(vertex));
        ReleaseHostBuffer(std::move(index));
        if (pool) {
            (void)device.resetDescriptorPool(pool);
            std::scoped_lock lk{reuse_mutex};
            if (free_pools.size() < 64) {
                free_pools.push_back(pool);
            } else {
                device.destroyDescriptorPool(pool);
            }
        }
    }
};

} // namespace Vulkan

namespace {

// Records the draw (inside rendering, with the target bound).
void RecordNdgiDraw(vk::CommandBuffer cmd, const Vulkan::NdgiDraw& d) {
    const Vulkan::NdgiProgram& p = *d.program;
    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, p.pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, p.layout, 0, d.set, {});
    cmd.pushConstants(p.layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0,
                      sizeof(d.push), &d.push);
    for (u32 i = 0; i < p.vbindings.size(); ++i) {
        cmd.bindVertexBuffers(p.vbindings[i].binding, d.vertex->buffer, d.voffsets[i]);
    }
    cmd.bindIndexBuffer(d.index->buffer, 0, vk::IndexType::eUint32);
    cmd.setViewport(0, d.viewport);
    cmd.setScissor(0, d.scissor);
    cmd.setBlendConstants(d.blend_factor.data());
    cmd.drawIndexed(d.index_count, d.instance_count, 0, 0, 0);
}

// A checked takeover draw, waiting for the PM4 draw after it.
struct TakeoverCheck {
    std::shared_ptr<Vulkan::NdgiDraw> draw;
    std::shared_ptr<HostBuffer> saved, ndgi;
    VideoCore::ImageId image_id;
    VideoCore::SubresourceRange range;
    vk::BufferImageCopy region;
    vk::Format format;
    u32 width, height;
    u64 sequence;
    std::chrono::steady_clock::time_point started;
    u32 vs, ps;
    std::string pm4_key;
    std::string blocks; // the VS block pointer: record / PM4 user data
};
std::optional<TakeoverCheck> takeover_check;

} // namespace

extern "C" void gow3_ndgi_takeover_targets(const NdgiTakeoverTargets* targets) {
    std::scoped_lock lk{takeover_mutex};
    if (takeover_targets_order.size() > 4096) { // never passed (a dropped segment)
        const auto [old, arrival] = takeover_targets_order.front();
        takeover_targets_order.pop_front();
        if (const auto it = takeover_targets_at.find(old);
            it != takeover_targets_at.end() && it->second.front().first == arrival) {
            it->second.pop_front();
            takeover_targets_buckets[TargetsBucket(old)].fetch_sub(1, std::memory_order_relaxed);
            takeover_targets_dropped.fetch_add(1, std::memory_order_relaxed);
            if (it->second.empty()) {
                takeover_targets_at.erase(it);
            }
        }
    }
    takeover_targets_at[targets->cmdptr].emplace_back(++takeover_targets_arrival, *targets);
    takeover_targets_order.emplace_back(targets->cmdptr, takeover_targets_arrival);
    takeover_targets_buckets[TargetsBucket(targets->cmdptr)].fetch_add(1, std::memory_order_release);
}

extern "C" void gow3_ndgi_shadow_submit(const NdgiShadowJob* job) {
    auto copy = CopyJob(job);
    if (!Takeover().hashes.empty() || Takeover().all) {
        std::scoped_lock lk{takeover_mutex};
        // Records whose packet never came (a dropped segment, or the GPU too far behind): the
        // oldest go first. ~2 frames of every draw fit.
        // (the arrival list keeps claimed entries until they reach its front)
        while (takeover_waiting_count > 16384 || takeover_waiting_bytes > (256u << 20) ||
               takeover_arrival.size() > 65536) {
            const auto [address, sequence] = takeover_arrival.front();
            takeover_arrival.pop_front();
            const auto it = takeover_waiting.find(address);
            if (it == takeover_waiting.end() || it->second.front()->sequence != sequence) {
                continue; // claimed already
            }
            takeover_waiting_bytes -= NDGI_SHADOW_JOB_BYTES(it->second.front().get());
            it->second.pop_front();
            --takeover_waiting_count;
            takeover_evicted.fetch_add(1, std::memory_order_relaxed);
            if (it->second.empty()) {
                takeover_waiting.erase(it);
            }
        }
        takeover_submitted.fetch_add(1, std::memory_order_relaxed);
        takeover_waiting_bytes += NDGI_SHADOW_JOB_BYTES(copy.get());
        takeover_arrival.emplace_back(job->cmdptr, job->sequence);
        takeover_waiting[job->cmdptr].push_back(std::move(copy));
        ++takeover_waiting_count;
        return;
    }
    std::scoped_lock lk{jobs_mutex};
    jobs.push_back(std::move(copy));
    while (jobs.size() > 4) {
        jobs.pop_front();
    }
}

namespace AmdGpu {
// The draw packet NdgiTakeoverPacket last saw on this (PM4) thread: PostDraw puts it in the
// stage B packet, so the draw takes the record that packet claimed (not a neighbour's).
thread_local u64 takeover_packet_address = 0;
u64 NdgiTakeoverTakeAddress() {
    const u64 a = takeover_packet_address;
    takeover_packet_address = 0;
    return a;
}
bool NdgiTakeoverWanted() {
    return !Takeover().hashes.empty() || Takeover().all;
}
// PM4 thread, at every draw packet: the record whose cmdptr is the nearest at or before it is this
// draw's when its shaders are the bound ones (PGM_LO/HI as the registers hold them).
// PM4 thread, at every type-3 packet: passing a SetTargets call's first packet makes its targets
// the current ones.
void NdgiTakeoverStreamPacket(u64 address) {
    auto& bucket = takeover_targets_buckets[TargetsBucket(address)];
    if (bucket.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::scoped_lock lk{takeover_mutex};
    const auto it = takeover_targets_at.find(address);
    if (it == takeover_targets_at.end()) {
        return;
    }
    takeover_stream_targets = it->second.front().second;
    it->second.pop_front();
    bucket.fetch_sub(1, std::memory_order_relaxed);
    takeover_targets_passed.fetch_add(1, std::memory_order_relaxed);
    // (its entry in takeover_targets_order stays: the drop above checks the arrival number)
    if (it->second.empty()) {
        takeover_targets_at.erase(it);
    }
}

void NdgiTakeoverPacket(u64 address, u64 vs_program, u64 ps_program) {
    takeover_packet_address = address;
    std::scoped_lock lk{takeover_mutex};
    if (takeover_waiting.empty()) {
        return;
    }
    auto it = takeover_waiting.upper_bound(address);
    if (it == takeover_waiting.begin()) {
        return;
    }
    --it;
    if (address - it->first > 64 * 1024) {
        takeover_far.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto& job = it->second.front();
    u64 vs_pgm, ps_pgm;
    std::memcpy(&vs_pgm, job->vs.gnmx + 8, 8);
    std::memcpy(&ps_pgm, job->ps.gnmx + 8, 8);
    // (an unbound PS leaves its registers stale: only the VS tells)
    if (vs_pgm != vs_program || (!job->ps_disabled && ps_pgm != ps_program)) {
        takeover_mismatch.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    takeover_claimed.fetch_add(1, std::memory_order_relaxed);
    job->claimed_at = address;
    if (takeover_stream_targets) {
        job->rt_count = takeover_stream_targets->rt_count;
        std::memcpy(job->rt, takeover_stream_targets->rt, sizeof(job->rt));
        job->has_depth = takeover_stream_targets->has_depth;
        std::memcpy(job->depth_target, takeover_stream_targets->depth, sizeof(job->depth_target));
    } else {
        job->rt_count = 0;
        job->has_depth = 0;
    }
    takeover_waiting_bytes -= NDGI_SHADOW_JOB_BYTES(job.get());
    takeover_ready.push_back(std::move(job));
    while (takeover_ready.size() > 4096) { // draws that never asked for theirs
        takeover_ready.pop_front();
    }
    it->second.pop_front();
    --takeover_waiting_count;
    if (it->second.empty()) {
        takeover_waiting.erase(it);
    }
}
} // namespace AmdGpu

namespace Vulkan {

// A depth test that can reject (DB_DEPTH_CONTROL test enabled with a function other than ALWAYS).
bool NdgiDepthTest(const NdgiShadowJob& job) {
    AmdGpu::DepthControl control;
    std::memcpy(&control, &job.depth[0], 4);
    return control.depth_enable && control.depth_func != AmdGpu::CompareFunc::Always;
}

// The program of `job` for a target of `format` (translated and built on first use).
NdgiProgram* Rasterizer::NdgiGetProgram(const NdgiShadowJob& job, vk::Format format, vk::Format depth_format,
                                        bool stencil) {
    // (depth: the attachment format, whether it has stencil, DB_DEPTH_CONTROL)
    const u64 depth_key = depth_format == vk::Format::eUndefined
                              ? 0
                              : u64(depth_format) << 33 | u64(stencil) << 32 | job.depth[0];
    const auto key = std::make_tuple(job.vs.hash, job.ps.hash, u32(format), u64(job.blend[1]) << 32 | job.blend[0],
                                     job.primitive_type | (job.raster[0] & 0x7) << 16, depth_key);
    std::scoped_lock lk{programs_mutex};
    auto& slot = programs[key];
    if (slot) {
        return slot.get();
    }
    slot = std::make_unique<NdgiProgram>();
    NdgiProgram& p = *slot;
    const vk::Device device = instance.GetDevice();
    const auto& profile = pipeline_cache.GetProfile();
    const auto fail = [&](std::string why) {
        p.error = std::move(why);
        return &p;
    };
    // A GPU library assertion on a shader the translator does not handle throws here instead of
    // stopping the game (the draw then stays on the PM4 path).
    const bool assert_throws_before = gow3_assert_throws;
    gow3_assert_throws = true;
    struct AssertReset {
        bool before;
        ~AssertReset() { gow3_assert_throws = before; }
    } assert_reset{assert_throws_before};
    try {
    Shader::Backend::Bindings binding{};
    for (u32 s = 0; s < 2; ++s) {
        auto& b = p.st[s];
        const bool pixel = s == 1;
        const StageView view = pixel ? MakeStage(job.ps, job.ps_res, true) : MakeStage(job.vs, job.vs_res, false);
        UserData ud;
        BuildUserData(view, job, ud, false);
        if (!ud.error.empty()) {
            return fail(fmt::format("{}: {}", pixel ? "PS" : "VS", ud.error));
        }
        AmdGpu::ShaderProgram program{};
        std::memcpy(&program, view.shader->gnmx + 8, 16); // PGM_LO/HI, RSRC1/RSRC2
        const auto* code = reinterpret_cast<const u32*>(view.shader->code);
        const u32 words = CodeWords(code);
        if (!words) {
            return fail("no binary info after the shader code");
        }
        const Shader::ShaderParams params{
            .user_data = std::span<const u32, 16>{ud.ud},
            .code = std::span<const u32>{code, words},
            .hash = view.shader->hash,
        };
        const auto hw = pixel ? Shader::HwStage::Fragment : Shader::HwStage::Vertex;
        const auto sw = pixel ? Shader::SwStage::Fragment : Shader::SwStage::Vertex;
        b.info = std::make_unique<Shader::Info>(hw, sw, params);
        auto& rt = b.runtime;
        rt.Initialize(hw, sw);
        rt.props.num_user_data = program.settings.num_user_regs;
        rt.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        rt.props.num_allocated_vgprs = program.NumVgprs();
        rt.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        rt.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        rt.props.fp_round_mode32 = program.settings.fp_round_mode32;
        rt.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
        const u8* g = view.shader->gnmx;
        const auto reg = [&](u32 offset) {
            u32 v;
            std::memcpy(&v, g + offset, 4);
            return v;
        };
        if (!pixel) {
            // VsStageRegisters: +0x18 SPI_VS_OUT_CONFIG, +0x1c SPI_SHADER_POS_FORMAT,
            // +0x20 PA_CL_VS_OUT_CNTL (no clip/cull/misc outputs handled here).
            if (reg(0x20) != 0) {
                return fail(fmt::format("PA_CL_VS_OUT_CNTL {:#x} not handled", reg(0x20)));
            }
            rt.hw.vs.num_outputs = 0;
        } else {
            // PsStageRegisters: +0x18 Z format, +0x1c COL format, +0x20/+0x24 input ena/addr,
            // +0x28 SPI_PS_IN_CONTROL, +0x30 DB_SHADER_CONTROL; input semantics after the slots.
            std::memcpy(&rt.hw.fs.en_flags, g + 0x20, 4);
            std::memcpy(&rt.hw.fs.addr_flags, g + 0x24, 4);
            rt.hw.fs.num_inputs = reg(0x28) & 0x3f;
            rt.hw.fs.z_export_format = AmdGpu::ShaderExportFormat(reg(0x18) & 0xf);
            const u32 db_shader_control = reg(0x30);
            rt.hw.fs.mrtz_mask = (db_shader_control & 1) | ((db_shader_control >> 1) & 2) |
                                 ((db_shader_control >> 6) & 4) | ((db_shader_control >> 4) & 8);
            // SPI_PS_INPUT_CNTL: each PS input semantic reads the VS export of the same semantic
            // (VS export semantics: u16 each after its slots and input semantics).
            const u8* vg = job.vs.gnmx;
            const u32 vs_slots = vg[3], vs_inputs = vg[0x24], vs_exports = vg[0x25];
            const u8* exports = vg + 0x28 + vs_slots * 4 + vs_inputs * 4;
            const u8* inputs = g + 0x3c + view.slots.size() * 4;
            for (u32 i = 0; i < rt.hw.fs.num_inputs && i < 32; ++i) {
                u16 sem; // Gnm PixelInputSemantic: 16 bits
                std::memcpy(&sem, inputs + i * 2, 2);
                auto& in = rt.hw.fs.inputs[i];
                in.is_flat = (sem >> 10) & 1;
                in.default_value = u8((sem >> 8) & 3); // without a VS export: 0000, 0001, 1110, 1111
                in.is_default = true;
                for (u32 e = 0; e < vs_exports; ++e) {
                    u16 ex;
                    std::memcpy(&ex, exports + e * 2, 2);
                    if ((ex & 0xff) == (sem & 0xff)) {
                        in.param_index = u8((ex >> 8) & 0x1f);
                        in.is_default = false;
                    }
                }
            }
            // Color target 0..n from the render target registers.
            for (u32 cb = 0; cb < job.rt_count && cb < 8; ++cb) {
                AmdGpu::ColorBuffer col{};
                std::memcpy(&col, job.rt[cb], sizeof(col));
                auto& out = rt.hw.fs.color_buffers[cb];
                out.data_format = col.GetDataFmt();
                out.num_format = col.GetNumberFmt();
                out.num_conversion = col.GetNumberConversion();
                out.export_format = AmdGpu::ShaderExportFormat((reg(0x1c) >> (cb * 4)) & 0xf);
                out.swizzle = col.Swizzle();
            }
        }
        static const bool trace_builds = std::getenv("GOW3_NDGI_TRACE_BUILDS") != nullptr;
        if (trace_builds) {
            std::fprintf(stderr, "NDGI build: vs %08x ps %08x format %u: translating %s\n", job.vs.hash, job.ps.hash,
                         u32(format), pixel ? "PS" : "VS");
        }
        const auto program_ir = Shader::TranslateProgram(params.code, p.pools, *b.info, rt, profile);
        b.spv = Shader::Backend::SPIRV::EmitSPIRV(profile, rt, program_ir, binding);
        if (!pixel) {
            b.info->user_data = std::span<const u32>{ud.ud};
            b.fetch = Shader::Gcn::ParseFetchShader(*b.info);
        }
        b.info->user_data = {};
    }

    // Descriptor set layout in the translator's binding order (per stage: buffers, images,
    // samplers).
    u32 next = 0;
    for (u32 s = 0; s < 2; ++s) {
        const auto& info = *p.st[s].info;
        const auto stage_bit = s == 0 ? vk::ShaderStageFlagBits::eVertex : vk::ShaderStageFlagBits::eFragment;
        for (const auto& desc : info.buffers) {
            p.layout_bindings.push_back({.binding = next++, .descriptorType = BufferDescriptorType(desc),
                                         .descriptorCount = 1, .stageFlags = stage_bit});
        }
        for (u32 i = 0; i < info.images.size(); ++i) {
            p.layout_bindings.push_back({.binding = next++, .descriptorType = vk::DescriptorType::eSampledImage,
                                         .descriptorCount = 1, .stageFlags = stage_bit});
        }
        for (u32 i = 0; i < info.samplers.size(); ++i) {
            p.layout_bindings.push_back({.binding = next++, .descriptorType = vk::DescriptorType::eSampler,
                                         .descriptorCount = 1, .stageFlags = stage_bit});
        }
    }
    p.set_layout = device
                       .createDescriptorSetLayout({.bindingCount = u32(p.layout_bindings.size()),
                                                   .pBindings = p.layout_bindings.data()})
                       .value;
    const vk::PushConstantRange push_range{.stageFlags = vk::ShaderStageFlagBits::eVertex |
                                                         vk::ShaderStageFlagBits::eFragment,
                                           .offset = 0,
                                           .size = sizeof(Shader::PushData)};
    p.layout = device
                   .createPipelineLayout({.setLayoutCount = 1,
                                          .pSetLayouts = &p.set_layout,
                                          .pushConstantRangeCount = 1,
                                          .pPushConstantRanges = &push_range})
                   .value;
    p.vs_module = CompileSPV(p.st[0].spv, device);
    p.ps_module = CompileSPV(p.st[1].spv, device);
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = p.vs_module, .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = p.ps_module, .pName = "main"},
    };
    // Vertex input: every fetch shader attribute from the V# of its vertex buffer table slot.
    if (p.st[0].fetch) {
        for (const auto& attrib : p.st[0].fetch->attributes) {
            if (attrib.GetStepRate() != Shader::Gcn::VertexAttribute::None) {
                return fail(fmt::format("vertex attribute {}: instance rate", attrib.semantic));
            }
            const u32 table_slot = attrib.dword_offset / 4;
            const NdgiShadowElement* element = nullptr;
            for (u32 e = 0; e < job.element_count; ++e) {
                if (job.elements[e].user_data_slot == table_slot) {
                    element = &job.elements[e];
                }
            }
            if (!element) {
                return fail(fmt::format("vertex attribute {}: no element for table slot {}", attrib.semantic, table_slot));
            }
            AmdGpu::Buffer vsharp;
            std::memcpy(&vsharp, element->vsharp, 16);
            p.attributes.push_back({.location = attrib.semantic, .binding = attrib.semantic,
                                    .format = LiverpoolToVK::SurfaceFormat(vsharp.GetDataFmt(), vsharp.GetNumberFmt()),
                                    .offset = 0});
            p.vbindings.push_back({.binding = attrib.semantic, .stride = vsharp.GetStride(),
                                   .inputRate = vk::VertexInputRate::eVertex});
            p.attribute_slots.push_back(table_slot);
        }
    }
    const vk::PipelineVertexInputStateCreateInfo vertex_input{
        .vertexBindingDescriptionCount = u32(p.vbindings.size()), .pVertexBindingDescriptions = p.vbindings.data(),
        .vertexAttributeDescriptionCount = u32(p.attributes.size()), .pVertexAttributeDescriptions = p.attributes.data()};
    // Gnm primitive types: 4 triangle list, 6 triangle strip; a quad list (0x13) becomes a list.
    p.topology = job.primitive_type == 0x13 ? vk::PrimitiveTopology::eTriangleList
                                            : LiverpoolToVK::PrimitiveType(AmdGpu::PrimitiveType(job.primitive_type));
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{.topology = p.topology};
    const vk::PipelineViewportStateCreateInfo viewport_state{.viewportCount = 1, .scissorCount = 1};
    // Culling and winding from PA_SU_SC_MODE_CNTL, as the PM4 path sets them.
    AmdGpu::PolygonControl polygon{};
    std::memcpy(&polygon, &job.raster[0], 4);
    const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = vk::PolygonMode::eFill,
                                                          .cullMode = LiverpoolToVK::CullMode(polygon.CullingMode()),
                                                          .frontFace = LiverpoolToVK::FrontFace(polygon.front_face),
                                                          .lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    // Depth test from DB_DEPTH_CONTROL (read only: writes, stencil and bounds stay on PM4).
    AmdGpu::DepthControl depth_control;
    std::memcpy(&depth_control, &job.depth[0], 4);
    const bool depth_test = depth_format != vk::Format::eUndefined;
    const vk::PipelineDepthStencilStateCreateInfo depth_state{
        .depthTestEnable = depth_test,
        .depthWriteEnable = false,
        .depthCompareOp = depth_test ? LiverpoolToVK::CompareOp(depth_control.depth_func) : vk::CompareOp::eAlways};
    // Blend state object: CB_BLEND_CONTROL and CB_TARGET_MASK (a nibble per target) pairs.
    AmdGpu::BlendControl control;
    std::memcpy(&control, &job.blend[0], 4);
    p.blending = control.enable;
    const u32 cb_shader_mask = [&] {
        u32 v;
        std::memcpy(&v, job.ps.gnmx + 0x34, 4);
        return v;
    }();
    const bool separate = control.separate_alpha_blend;
    const vk::PipelineColorBlendAttachmentState blend_attachment{
        .blendEnable = bool(control.enable),
        .srcColorBlendFactor = LiverpoolToVK::BlendFactor(control.color_src_factor),
        .dstColorBlendFactor = LiverpoolToVK::BlendFactor(control.color_dst_factor),
        .colorBlendOp = LiverpoolToVK::BlendOp(control.color_func),
        .srcAlphaBlendFactor = LiverpoolToVK::BlendFactor(separate ? control.alpha_src_factor : control.color_src_factor),
        .dstAlphaBlendFactor = LiverpoolToVK::BlendFactor(separate ? control.alpha_dst_factor : control.color_dst_factor),
        .alphaBlendOp = LiverpoolToVK::BlendOp(separate ? control.alpha_func : control.color_func),
        // (no blend object: both words 0, every channel written)
        .colorWriteMask = vk::ColorComponentFlags(cb_shader_mask & (job.blend[0] || job.blend[1] ? job.blend[1] : 0xf) & 0xf)};
    p.write_mask = u32(blend_attachment.colorWriteMask);
    const vk::PipelineColorBlendStateCreateInfo blend_state{.attachmentCount = 1, .pAttachments = &blend_attachment};
    const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor,
                                    vk::DynamicState::eBlendConstants};
    const vk::PipelineDynamicStateCreateInfo dynamic{.dynamicStateCount = u32(dynamic_states.size()),
                                                     .pDynamicStates = dynamic_states.data()};
    const vk::PipelineRenderingCreateInfo rendering_info{.colorAttachmentCount = 1,
                                                         .pColorAttachmentFormats = &format,
                                                         .depthAttachmentFormat = depth_format,
                                                         .stencilAttachmentFormat =
                                                             stencil ? depth_format : vk::Format::eUndefined};
    const vk::GraphicsPipelineCreateInfo pipeline_ci{.pNext = &rendering_info,
                                                     .stageCount = u32(stages.size()),
                                                     .pStages = stages.data(),
                                                     .pVertexInputState = &vertex_input,
                                                     .pInputAssemblyState = &input_assembly,
                                                     .pViewportState = &viewport_state,
                                                     .pRasterizationState = &raster,
                                                     .pMultisampleState = &multisample,
                                                     .pDepthStencilState = &depth_state,
                                                     .pColorBlendState = &blend_state,
                                                     .pDynamicState = &dynamic,
                                                     .layout = p.layout};
    if (std::getenv("GOW3_NDGI_TRACE_BUILDS")) {
        std::fprintf(stderr, "NDGI build: vs %08x ps %08x format %u: creating the pipeline\n", job.vs.hash, job.ps.hash,
                     u32(format));
    }
    const auto [pipe_result, pipeline] = device.createGraphicsPipeline({}, pipeline_ci);
    if (pipe_result != vk::Result::eSuccess) {
        return fail("pipeline creation failed: " + vk::to_string(pipe_result));
    }
    p.pipeline = pipeline;
    return &p;
    } catch (const std::exception& e) {
        return fail(std::string("translation threw: ") + e.what());
    } catch (...) {
        return fail("translation threw");
    }
}

// Everything of one draw but the target: user data, resources from their API slots, descriptor
// set, geometry, viewport. Sampled images are transitioned (on the scheduler) for reading.
// `width`/`height`: the renderer's target size; `hint`: the guest's.
void Rasterizer::NdgiTransitReads(const NdgiDraw& d) {
    for (const auto& [id, range] : d.reads) {
        runtime.Transit(&texture_cache.GetImage(id), vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead, range);
    }
}

bool Rasterizer::NdgiPrepareDraw(const NdgiShadowJob& job, vk::Format format, u32 width, u32 height,
                                 const AmdGpu::CbDbExtent& hint, NdgiDraw& d, std::string& why,
                                 vk::Format depth_format, bool stencil) {
    if (!job.vs.code || !job.ps.code || job.rt_count == 0) {
        why = "no shaders or no render target in the record";
        return false;
    }
    if (job.rt_count != 1) {
        why = fmt::format("{} render targets", job.rt_count);
        return false;
    }
    // Depth: a read-only test only (DB_DEPTH_CONTROL bit 0 stencil, 1 test, 2 write, 3 bounds).
    if (job.depth[0] & 0x1) {
        why = "stencil test";
        return false;
    }
    if (job.depth[0] & 0x8) {
        why = "depth bounds";
        return false;
    }
    if (job.depth[0] & 0x4) {
        why = "depth writes";
        return false;
    }
    if (NdgiDepthTest(job) && depth_format == vk::Format::eUndefined) {
        why = "depth test without a depth target";
        return false;
    }
    // Gnm primitive types handled: 4 triangle list, 6 triangle strip, 0x13 quad list.
    if (job.primitive_type != 4 && job.primitive_type != 6 && job.primitive_type != 0x13) {
        why = fmt::format("primitive type {:#x}", job.primitive_type);
        return false;
    }
    ndgi_profile.Mark(1);
    NdgiProgram* p = NdgiGetProgram(job, format, depth_format, stencil);
    ndgi_profile.Mark(2);
    if (!p->error.empty()) {
        why = p->error;
        return false;
    }
    d.device = instance.GetDevice();
    d.program = p;
    d.views = {MakeStage(job.vs, job.vs_res, false), MakeStage(job.ps, job.ps_res, true)};

    // User data, untagged and tagged (the map from flattened user data back to API slots).
    std::array<std::vector<u32>, 2> tag_flat;
    for (u32 s = 0; s < 2; ++s) {
        BuildUserData(d.views[s], job, d.ud[s], false);
        BuildUserData(d.views[s], job, d.tags[s], true);
        if (!d.ud[s].error.empty()) {
            why = d.ud[s].error;
            return false;
        }
        auto& info = *p->st[s].info;
        info.user_data = std::span<const u32>{d.tags[s].ud};
        info.RefreshFlatBuf();
        tag_flat[s] = info.flattened_ud_buf;
        info.user_data = std::span<const u32>{d.ud[s].ud};
        info.RefreshFlatBuf();
    }
    struct Resolved {
        const UsageSlot* slot{};
        bool immediate{};
        bool srt{}; // read through a pointer (the resource block): the sharp is in the flat buffer
    };
    const auto resolve = [&](u32 s, const auto& fetch) -> Resolved {
        if (!(fetch.load_mask & 1)) {
            return {nullptr, true};
        }
        const u32 loc = fetch.offsets[0];
        if (loc >= tag_flat[s].size()) {
            return {};
        }
        const u32 v = tag_flat[s][loc];
        if ((v >> 24) != 0xA5) {
            // Not a tag: read through the SRT pointer (past the user data registers) or a V# of
            // the user SRT in the registers themselves.
            const bool has_srt = std::any_of(d.views[s].slots.begin(), d.views[s].slots.end(),
                                             [](const UsageSlot& u) { return u.type == 0x0a; });
            return {nullptr, false, has_srt};
        }
        return {SlotOfRegister(d.views[s], v & 0xffff), false};
    };

    ndgi_profile.Mark(3);
    // Resources in the layout's order, every one from its API slot.
    std::vector<vk::DescriptorBufferInfo> buffer_infos;
    std::vector<vk::DescriptorImageInfo> image_infos;
    struct Write {
        u32 binding;
        vk::DescriptorType type;
        u32 info_index;
        bool image;
    };
    std::vector<Write> writes;
    buffer_infos.reserve(64);
    image_infos.reserve(64);
    u32 next = 0;
    u32 buffer_index = 0; // the translator's buffer numbering (buffer offsets in the push data)
    const auto failed = [&](std::string text) {
        why = std::move(text);
        for (auto& b : p->st) {
            b.info->user_data = {};
        }
        return false;
    };
    for (u32 s = 0; s < 2; ++s) {
        const auto& view = d.views[s];
        const auto& info = *p->st[s].info;
        const char* sname = s == 0 ? "vs" : "ps";
        for (u32 i = 0; i < info.buffers.size(); ++i) {
            const auto& desc = info.buffers[i];
            const auto type = BufferDescriptorType(desc);
            const u8* data = nullptr;
            u32 bytes = 0;
            const VideoCore::Buffer* gpu_buffer = nullptr; // GPU-resident contents (buffer cache)
            u64 gpu_offset = 0;
            if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                data = reinterpret_cast<const u8*>(info.flattened_ud_buf.data());
                bytes = u32(info.flattened_ud_buf.size() * 4);
                if (d.trace) d.mapping += fmt::format(" {}:buffer{}=flat user data", sname, i);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // User clip planes: none enabled here (the lowering reads nothing then).
                static const std::array<u32, 24> no_planes{};
                data = reinterpret_cast<const u8*>(no_planes.data());
                bytes = sizeof(no_planes);
                if (d.trace) d.mapping += fmt::format(" {}:buffer{}=clip planes (none)", sname, i);
            } else if (desc.IsSpecial()) {
                return failed(fmt::format("{} buffer {}: special type {} not handled", sname, i, u32(desc.buffer_type)));
            } else {
                const auto r = resolve(s, desc.sharp_fetch);
                if (r.srt) {
                    // From the resource block: the V# as the shader reads it, contents from the
                    // buffer cache (as the PM4 path).
                    const AmdGpu::Buffer vsharp = desc.GetSharp(info);
                    if (!vsharp.base_address) {
                        return failed(fmt::format("{} buffer {}: null V# in the resource block", sname, i));
                    }
                    const u32 size = u32(std::max<u64>(vsharp.GetSize(), 4));
                    const auto* host = reinterpret_cast<const u8*>(vsharp.base_address);
                    if (host >= job.pool && host < job.pool + job.pool_bytes) {
                        // A buffer address of the block: its copy in the record.
                        data = host;
                        bytes = u32(std::min<u64>(size, job.pool + job.pool_bytes - host));
                        if (d.trace) d.mapping += fmt::format(" {}:buffer{}=block copy ({} B)", sname, i, bytes);
                    } else if (const auto copy = [&]() -> std::pair<const u8*, u32> {
                                   // A V# of the block's constants: its data copied at the draw call.
                                   const auto& c = job.srt_copy[s];
                                   // Written by the GPU (a compute pass before the draw): the
                                   // CPU copy holds older data; the buffer cache has the result.
                                   if (buffer_cache.IsRegionGpuModified(vsharp.base_address, size)) {
                                       ++takeover_stats.srt_gpu_written;
                                       return {nullptr, 0};
                                   }
                                   for (u32 k = 0; k < c.vsharps; ++k) {
                                       const u64 base = c.vsharp_base[k];
                                       if (vsharp.base_address >= base &&
                                           vsharp.base_address + size <= base + c.vsharp_bytes[k]) {
                                           const u64 at = vsharp.base_address - base;
                                           return {job.pool + c.vsharp_offset[k] + at,
                                                   u32(c.vsharp_bytes[k] - at)}; // (with the slack)
                                       }
                                   }
                                   return {nullptr, 0};
                               }();
                               copy.first) {
                        data = copy.first;
                        bytes = copy.second;
                        if (d.trace) {
                            // (check: the copy against guest memory now)
                            const auto* guest = reinterpret_cast<const u8*>(vsharp.base_address);
                            u32 differ = 0;
                            for (u32 k = 0; k < bytes; ++k) differ += data[k] != guest[k];
                            d.mapping += fmt::format(" {}:buffer{}=block V# copy {:#x} ({} B, {} differ from guest "
                                                     "now)",
                                                     sname, i, vsharp.base_address, bytes, differ);
                        }
                    } else {
                        std::tie(gpu_buffer, gpu_offset) =
                            buffer_cache.ObtainBuffer(vsharp.base_address, size, false);
                        bytes = size;
                        if (d.trace) d.mapping += fmt::format(" {}:buffer{}=block {:#x}", sname, i,
                                                              vsharp.base_address);
                    }
                } else if (!r.slot) {
                    return failed(fmt::format("{} buffer {}: no API slot found", sname, i));
                } else {
                const NdgiShadowBuffer* src = r.slot->type == 0x02
                                                  ? &view.res->cbs[r.slot->api_slot % 16]
                                                  : &view.res->texture_buffers[r.slot->api_slot % 16];
                data = job.pool + src->offset;
                bytes = src->bytes;
                // Buffers may be written by the GPU (exposure, histograms, constants a compute pass
                // fills): the guest memory copy is stale for those, the renderer's buffer cache
                // holds them. Resource buffers always come from it; constant buffers when the GPU
                // wrote their range.
                AmdGpu::Buffer vsharp;
                std::memcpy(&vsharp, src->words, 16);
                const u32 size = u32(std::max<u64>(vsharp.GetSize(), 4));
                if (r.slot->type == 0x00 ||
                    (vsharp.base_address && buffer_cache.IsRegionGpuModified(vsharp.base_address, size))) {
                    std::tie(gpu_buffer, gpu_offset) = buffer_cache.ObtainBuffer(vsharp.base_address, size, false);
                    bytes = size;
                }
                // Check: the descriptor the slot gave = the one the PM4-style fetch reads.
                const auto sharp = desc.GetSharp(info);
                if (std::memcmp(&sharp, src->words, 16) != 0) {
                    if (d.trace) d.mapping += "(V# differs!)";
                }
                if (d.trace) d.mapping += fmt::format(" {}:buffer{}={} api{}", sname, i,
                                         r.slot->type == 0x02 ? "cb" : "resource", r.slot->api_slot);
                }
            }
            if (gpu_buffer) {
                const u64 align = type == vk::DescriptorType::eUniformBuffer ? instance.UniformMinAlignment()
                                                                              : instance.StorageMinAlignment();
                if (type == vk::DescriptorType::eUniformBuffer && gpu_offset % align != 0) {
                    // (its data starts at the descriptor's offset, as in Rasterizer::BindBuffers)
                    bytes = std::min<u32>(bytes, Shader::FlatbufUniformBytes);
                    std::tie(gpu_buffer, gpu_offset) = buffer_cache.CopyAligned(gpu_buffer, gpu_offset, bytes, align);
                }
                const u64 aligned = gpu_offset & ~(align - 1);
                buffer_infos.push_back({gpu_buffer->Handle(), aligned, bytes + (gpu_offset - aligned)});
                d.push.AddOffset(buffer_index++, u32(gpu_offset - aligned));
                if (d.trace) d.mapping += fmt::format("(GPU buffer, {} B)", bytes);
                writes.push_back({next++, type, u32(buffer_infos.size() - 1), false});
                continue;
            }
            if (d.trace) d.mapping += fmt::format("({} B{})", bytes, bytes >= 16 ? fmt::format(" {:.3g} {:.3g} {:.3g} {:.3g}",
                                     reinterpret_cast<const float*>(data)[0], reinterpret_cast<const float*>(data)[1],
                                     reinterpret_cast<const float*>(data)[2], reinterpret_cast<const float*>(data)[3]) : "");
            const u32 range = std::max((bytes + 255) & ~255u, 256u);
            auto hb = AcquireHostBuffer(instance, range);
            std::memcpy(hb->data, data, bytes);
            std::memset(hb->data + bytes, 0, range - bytes);
            buffer_infos.push_back({hb->buffer, 0, range});
            d.buffers.push_back(std::move(hb));
            d.push.AddOffset(buffer_index++, 0);
            writes.push_back({next++, type, u32(buffer_infos.size() - 1), false});
        }
        for (u32 i = 0; i < info.images.size(); ++i) {
            const auto& desc = info.images[i];
            const auto r = resolve(s, desc.sharp_fetch);
            AmdGpu::Image tsharp;
            if (r.srt) {
                tsharp = desc.GetSharp(info); // from the resource block
                if (!tsharp.Valid() || u32(tsharp.GetDataFmt()) > u32(AmdGpu::DataFormat::FormatBc7)) {
                    return failed(fmt::format("{} image {}: the resource block's T# is not an image", sname, i));
                }
            } else if (!r.slot || r.slot->type != 0x00 || view.res->texture_kind[r.slot->api_slot % 16] != 2) {
                return failed(fmt::format("{} image {}: no texture API slot found", sname, i));
            } else {
                std::memcpy(&tsharp, view.res->textures[r.slot->api_slot % 16], sizeof(tsharp));
            }
            if (!tsharp.Address()) {
                return failed(fmt::format("{} image {}: null texture", sname, i));
            }
            if (r.srt) {
                if (d.trace) d.mapping += fmt::format(" {}:image{}=block {:#x}", sname, i, tsharp.Address());
            } else {
                const auto check = desc.GetSharp(info);
                if (std::memcmp(&check, &tsharp, sizeof(tsharp)) != 0) {
                    if (d.trace) d.mapping += "(T# differs!)";
                }
                if (d.trace) d.mapping += fmt::format(" {}:image{}=texture api{} {:#x}", sname, i, r.slot->api_slot,
                                                      tsharp.Address());
            }
            VideoCore::TextureCache::ImageDesc image_desc(tsharp, desc);
            const auto id = texture_cache.FindImage(image_desc);
            d.sampled.push_back(id);
            auto& image_view = texture_cache.FindTexture(id, image_desc);
            d.reads.emplace_back(id, image_desc.view_info.range);
            image_infos.push_back({VK_NULL_HANDLE, *image_view.image_view, vk::ImageLayout::eShaderReadOnlyOptimal});
            writes.push_back({next++, vk::DescriptorType::eSampledImage, u32(image_infos.size() - 1), true});
        }
        for (u32 i = 0; i < info.samplers.size(); ++i) {
            const auto& desc = info.samplers[i];
            const auto r = resolve(s, desc.sharp_fetch);
            AmdGpu::Sampler ssharp = desc.GetSharp(info);
            if (r.immediate) {
                if (d.trace) d.mapping += fmt::format(" {}:sampler{}=literal", sname, i);
            } else if (r.srt) {
                if (d.trace) d.mapping += fmt::format(" {}:sampler{}=block", sname, i);
            } else if (!r.slot || r.slot->type != 0x01) {
                return failed(fmt::format("{} sampler {}: no sampler API slot found", sname, i));
            } else {
                AmdGpu::Sampler from_slot;
                std::memcpy(&from_slot, view.res->samplers[r.slot->api_slot % 16], sizeof(from_slot));
                if (desc.post_op == Shader::SharpFetchPostOp::None) {
                    if (std::memcmp(&from_slot, &ssharp, sizeof(ssharp)) != 0) {
                        if (d.trace) d.mapping += "(S# differs!)";
                    }
                    ssharp = from_slot;
                }
                if (d.trace) d.mapping += fmt::format(" {}:sampler{}=sampler api{}", sname, i, r.slot->api_slot);
            }
            // As the PM4 path: the border color table and the scene mip bias (not for depth).
            const auto& sregs = stage_regs ? *stage_regs : liverpool->regs;
            const auto sampler = texture_cache.GetSampler(ssharp, sregs.ta_bc_base, desc.is_depth,
                                                          desc.is_depth ? 0.0f : ndgi_sampler_lod_bias);
            image_infos.push_back({sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral});
            writes.push_back({next++, vk::DescriptorType::eSampler, u32(image_infos.size() - 1), true});
        }
    }
    ndgi_profile.Mark(4);
    if (next != p->layout_bindings.size()) {
        return failed(fmt::format("{} bindings, the layout has {}", next, p->layout_bindings.size()));
    }
    // User data registers the shaders read directly (push constants, in stage order).
    {
        Shader::Backend::Bindings ud_binding{};
        p->st[0].info->PushUd(ud_binding, d.push);
        p->st[1].info->PushUd(ud_binding, d.push);
    }
    for (auto& b : p->st) {
        b.info->user_data = {}; // the draw's user data dies with it
    }

    ndgi_profile.Mark(5);
    // Descriptor set from a pool of its own.
    std::array<vk::DescriptorPoolSize, 4> pool_sizes{{{vk::DescriptorType::eUniformBuffer, 32},
                                                      {vk::DescriptorType::eStorageBuffer, 32},
                                                      {vk::DescriptorType::eSampledImage, 32},
                                                      {vk::DescriptorType::eSampler, 32}}};
    {
        std::scoped_lock lk{reuse_mutex};
        if (!free_pools.empty()) {
            d.pool = free_pools.back();
            free_pools.pop_back();
        }
    }
    if (!d.pool) {
        ++ndgi_profile.new_pools;
        d.pool = d.device
                     .createDescriptorPool({.maxSets = 1, .poolSizeCount = u32(pool_sizes.size()),
                                            .pPoolSizes = pool_sizes.data()})
                     .value;
    }
    d.set = d.device.allocateDescriptorSets({.descriptorPool = d.pool, .descriptorSetCount = 1,
                                             .pSetLayouts = &p->set_layout})
                .value[0];
    std::vector<vk::WriteDescriptorSet> set_writes;
    for (const auto& w : writes) {
        set_writes.push_back({.dstSet = d.set, .dstBinding = w.binding, .descriptorCount = 1, .descriptorType = w.type,
                              .pImageInfo = w.image ? &image_infos[w.info_index] : nullptr,
                              .pBufferInfo = w.image ? nullptr : &buffer_infos[w.info_index]});
    }
    d.device.updateDescriptorSets(set_writes, {});

    ndgi_profile.Mark(6);
    // Geometry: vertex attributes as the program laid them out (same formats and strides).
    for (u32 a = 0; a < p->attributes.size(); ++a) {
        const NdgiShadowElement* element = nullptr;
        for (u32 e = 0; e < job.element_count; ++e) {
            if (job.elements[e].user_data_slot == p->attribute_slots[a]) {
                element = &job.elements[e];
            }
        }
        AmdGpu::Buffer vsharp{};
        if (element) {
            std::memcpy(&vsharp, element->vsharp, 16);
        }
        if (!element || vsharp.GetStride() != p->vbindings[a].stride ||
            LiverpoolToVK::SurfaceFormat(vsharp.GetDataFmt(), vsharp.GetNumberFmt()) != p->attributes[a].format) {
            why = fmt::format("vertex attribute {} differs from the program's", a);
            return false;
        }
        d.voffsets.push_back(vsharp.base_address - job.vertex_base);
    }
    // (the record's indices start at the draw's first index)
    if (job.index_size && u64(job.index_count) * job.index_size > job.indices_bytes) {
        why = fmt::format("{} indices of {} bytes, {} copied", job.index_count, job.index_size, job.indices_bytes);
        return false;
    }
    std::vector<u32> indices;
    for (u32 i = 0; i < job.index_count; ++i) {
        u32 v = 0;
        if (job.index_size == 2) {
            u16 v16;
            std::memcpy(&v16, job.pool + job.indices_offset + i * 2, 2);
            v = v16;
        } else if (job.index_size == 4) {
            std::memcpy(&v, job.pool + job.indices_offset + i * 4, 4);
        } else {
            v = job.first_index + i;
        }
        indices.push_back(v);
    }
    if (job.primitive_type == 0x13) { // quad list: 0 1 2 3 -> 0 1 2, 0 2 3
        std::vector<u32> tris;
        for (size_t q = 0; q + 3 < indices.size(); q += 4) {
            tris.insert(tris.end(), {indices[q], indices[q + 1], indices[q + 2], indices[q], indices[q + 2], indices[q + 3]});
        }
        indices = std::move(tris);
    }
    if (d.trace) {
        d.mapping += fmt::format(" vertices {} B ({} elements", job.vertex_bytes, job.element_count);
        for (u32 e = 0; e < job.element_count; ++e) {
            AmdGpu::Buffer v;
            std::memcpy(&v, job.elements[e].vsharp, 16);
            d.mapping += fmt::format(", slot {} at +{:#x} stride {} x {}", job.elements[e].user_data_slot,
                                     v.base_address - job.vertex_base, u32(v.GetStride()), u32(v.num_records));
        }
        d.mapping += ")";
    }
    d.vertex = AcquireHostBuffer(instance, std::max<u32>(job.vertex_bytes, 16));
    std::memcpy(d.vertex->data, job.pool + job.vertex_offset, job.vertex_bytes);
    d.index = AcquireHostBuffer(instance, std::max<size_t>(indices.size() * 4, 16));
    std::memcpy(d.index->data, indices.data(), indices.size() * 4);
    d.index_count = u32(indices.size());
    d.instance_count = std::max(job.instance_count, 1u);
    ndgi_profile.Mark(7);
    const float sx = job.viewport[0], sy = job.viewport[1], ox = job.viewport[3], oy = job.viewport[4];
    d.push.xoffset = ox, d.push.yoffset = oy, d.push.xscale = sx, d.push.yscale = sy;
    // The renderer may run at another size than the guest's (render scale): scale the viewport.
    const float rx = hint.width ? float(width) / hint.width : 1.0f;
    const float ry = hint.height ? float(height) / hint.height : 1.0f;
    // Depth range as the PM4 path sets it (clip space 0..w): zoffset .. zoffset + zscale.
    float min_depth = job.viewport[5], max_depth = job.viewport[5] + job.viewport[2];
    if (!instance.IsDepthRangeUnrestrictedSupported()) {
        min_depth = std::max(min_depth, 0.0f);
        max_depth = std::min(max_depth, 1.0f);
    }
    d.viewport = vk::Viewport{(ox - sx) * rx, (oy - sy) * ry, sx * 2.0f * rx, sy * 2.0f * ry, min_depth, max_depth};
    d.scissor = vk::Rect2D{{0, 0}, {width, height}};
    std::memcpy(d.blend_factor.data(), job.blend_factor, sizeof(d.blend_factor));
    if (d.trace) d.mapping += fmt::format(" blend {:08x} {:08x} factor {} {} {} {} depth {:08x} raster {:08x} viewport {} {} {} {}",
                             job.blend[0], job.blend[1], job.blend_factor[0], job.blend_factor[1],
                             job.blend_factor[2], job.blend_factor[3], job.depth[0], job.raster[0], job.viewport[0],
                             job.viewport[1], job.viewport[3], job.viewport[4]);
    return true;
}

void Rasterizer::NdgiShadowDraw(u64 ps_hash) {
    const u64 target = TargetHash();
    if (!target || u32(ps_hash) != u32(target)) {
        return;
    }
    JobPtr job_ptr;
    {
        std::scoped_lock lk{jobs_mutex};
        if (jobs.empty()) {
            return;
        }
        job_ptr = std::move(jobs.front());
        jobs.pop_front();
    }
    const NdgiShadowJob& job = *job_ptr;
    const auto started = std::chrono::steady_clock::now();
    std::string report = fmt::format("NDGI shadow #{}: vs {:08x} ps {:08x}", job.sequence, u32(job.vs.hash),
                                     u32(job.ps.hash));
    const auto fail = [&](const std::string& why) {
        std::printf("%s: %s\n", report.c_str(), why.c_str());
        std::fflush(stdout);
    };
    const vk::Device device = instance.GetDevice();

    // Render target: the original (for the comparison) and the shadow one of its format.
    AmdGpu::ColorBuffer col{};
    std::memcpy(&col, job.rt[0], sizeof(col));
    const AmdGpu::CbDbExtent hint{.width = u16(job.rt[0][15] & 0xffff), .height = u16(job.rt[0][15] >> 16)};
    VideoCore::TextureCache::ImageDesc rt_desc(col, hint);
    const auto original_id = texture_cache.FindImage(rt_desc);
    auto& original = texture_cache.GetImage(original_id);
    const vk::Format format = original.info.pixel_format;
    const u32 width = original.info.size.width, height = original.info.size.height;
    NdgiDraw draw;
    std::string why;
    if (!NdgiPrepareDraw(job, format, width, height, hint, draw, why)) {
        return fail(why);
    }
    if (draw.program->blending) {
        report += " (blending on: drawn over a cleared target)";
    }
    NdgiTransitReads(draw);
    runtime.Transit(&original, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eTransferRead);
    const vk::Image original_image = original.GetImage();
    report += fmt::format(" rt {:#x} {}x{} {} primitive {:#x} indices {}", col.Address(), width, height,
                          vk::to_string(format), job.primitive_type, job.index_count);
    scheduler.EndRendering();
    scheduler.Finish(); // inputs, the original draw and the transitions are done

    // Shadow target and read-back buffers.
    vk::Image shadow = device
                           .createImage({.imageType = vk::ImageType::e2D,
                                         .format = format,
                                         .extent = {width, height, 1},
                                         .mipLevels = 1,
                                         .arrayLayers = 1,
                                         .samples = vk::SampleCountFlagBits::e1,
                                         .tiling = vk::ImageTiling::eOptimal,
                                         .usage = vk::ImageUsageFlagBits::eColorAttachment |
                                                  vk::ImageUsageFlagBits::eTransferSrc})
                           .value;
    const auto image_req = device.getImageMemoryRequirements(shadow);
    vk::DeviceMemory shadow_memory =
        device
            .allocateMemory({.allocationSize = image_req.size,
                             .memoryTypeIndex = MemoryType(instance, image_req.memoryTypeBits,
                                                           vk::MemoryPropertyFlagBits::eDeviceLocal)})
            .value;
    (void)device.bindImageMemory(shadow, shadow_memory, 0);
    const vk::ImageSubresourceRange color_range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    vk::ImageView shadow_view = device
                                    .createImageView({.image = shadow,
                                                      .viewType = vk::ImageViewType::e2D,
                                                      .format = format,
                                                      .subresourceRange = color_range})
                                    .value;
    const vk::DeviceSize pixel_bytes = 4; // the formats DecodePixel knows
    auto readback_shadow = MakeHostBuffer(instance, vk::DeviceSize(width) * height * pixel_bytes,
                                          vk::BufferUsageFlagBits::eTransferDst);
    auto readback_original = MakeHostBuffer(instance, vk::DeviceSize(width) * height * pixel_bytes,
                                            vk::BufferUsageFlagBits::eTransferDst);

    // Record and submit on a command buffer of its own.
    vk::CommandPool cmd_pool = device
                                   .createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eTransient,
                                                       .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex()})
                                   .value;
    vk::CommandBuffer cmd = device
                                .allocateCommandBuffers({.commandPool = cmd_pool,
                                                         .level = vk::CommandBufferLevel::ePrimary,
                                                         .commandBufferCount = 1})
                                .value[0];
    (void)cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    const auto barrier = [&](vk::Image image, vk::ImageLayout from, vk::ImageLayout to) {
        const vk::ImageMemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                        .oldLayout = from,
                                        .newLayout = to,
                                        .image = image,
                                        .subresourceRange = color_range};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };
    {
        // Everything the renderer's submissions wrote is visible to this one.
        const vk::MemoryBarrier2 all{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                     .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                     .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                     .dstAccessMask = vk::AccessFlagBits2::eMemoryRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &all});
    }
    barrier(shadow, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal);
    const vk::RenderingAttachmentInfo color_attachment{.imageView = shadow_view,
                                                       .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                                                       .loadOp = vk::AttachmentLoadOp::eClear,
                                                       .storeOp = vk::AttachmentStoreOp::eStore,
                                                       .clearValue = vk::ClearValue{vk::ClearColorValue{std::array{0.0f, 0.0f, 0.0f, 0.0f}}}};
    cmd.beginRendering({.renderArea = draw.scissor, .layerCount = 1, .colorAttachmentCount = 1,
                        .pColorAttachments = &color_attachment});
    RecordNdgiDraw(cmd, draw);
    cmd.endRendering();
    barrier(shadow, vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eTransferSrcOptimal);
    const vk::BufferImageCopy region{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                     .imageExtent = {width, height, 1}};
    cmd.copyImageToBuffer(shadow, vk::ImageLayout::eTransferSrcOptimal, readback_shadow->buffer, region);
    cmd.copyImageToBuffer(original_image, vk::ImageLayout::eTransferSrcOptimal, readback_original->buffer, region);
    (void)cmd.end();
    vk::Fence fence = device.createFence({}).value;
    {
        std::scoped_lock lk{Scheduler::submit_mutex};
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &cmd};
        (void)instance.GetGraphicsQueue().submit(submit, fence);
    }
    (void)device.waitForFences(fence, true, ~0ull);

    // Compare and write both images.
    const auto cmp = ComparePixels(format, readback_shadow->data, readback_original->data, u64(width) * height);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    report += "; " + cmp.text + fmt::format("; {:.1f} ms", ms);
    std::printf("%s\n  resources:%s\n", report.c_str(), draw.mapping.c_str());
    std::fflush(stdout);
    const char* dir = std::getenv("GOW3_NDGI_SHADOW_DIR");
    if (dir && *dir && cmp.decoded) {
        const float scale = cmp.peak > 1.0f ? 1.0f / cmp.peak : 1.0f;
        WritePpm(fmt::format("{}/ndgi-shadow-{}.ppm", dir, job.sequence), format, readback_shadow->data, width, height, scale);
        WritePpm(fmt::format("{}/ndgi-original-{}.ppm", dir, job.sequence), format, readback_original->data, width, height, scale);
    }

    device.destroyFence(fence);
    device.destroyCommandPool(cmd_pool);
    device.destroyImageView(shadow_view);
    device.destroyImage(shadow);
    device.freeMemory(shadow_memory);
}

// GOW3_NDGI_TAKEOVER: the mini-backend draws the NDGI record of this draw into the real target in
// place of the PM4 draw (false: the PM4 path draws it). With ":check", every 5 s the PM4 draw runs
// as well, on the target as it was before, and the two results are compared (read back: a stall).
// GOW3_NDGI_TAKEOVER=*:list, draws with a depth/stencil test: what the record holds against the
// PM4 registers of the same draw (the depth target from the stream's SetTargets, the depth state
// object), and which other depth state the PM4 draw uses. Printed with the 10 s report.
struct DepthParityStats {
    u64 draws = 0, no_target = 0;
    std::array<u64, 13> target_word_differs{};
    std::array<u64, 8> object_word_matches_control{}, object_word_matches_stencil{};
    u64 poly_offset = 0, stencil_test = 0, depth_clear = 0, stencil_clear = 0, z_export = 0, depth_bounds = 0;
    std::map<std::string, u64> samples;
};
DepthParityStats depth_parity;

void Rasterizer::NdgiDepthParity(const NdgiShadowJob& job) {
    const auto& regs = stage_regs ? *stage_regs : liverpool->regs;
    auto& s = depth_parity;
    ++s.draws;
    if (!job.has_depth) {
        ++s.no_target;
    } else {
        u32 pm4[13]{};
        std::memcpy(pm4, &regs.depth_buffer, 8 * 4);
        std::memcpy(&pm4[8], &regs.depth_view, 4);
        std::memcpy(&pm4[9], &regs.depth_htile_data_base, 4);
        for (u32 i = 0; i < 10; ++i) {
            if (job.depth_target[i] != pm4[i]) {
                ++s.target_word_differs[i];
            }
        }
        if (s.samples.size() < 6) {
            std::string a, b;
            for (u32 i = 0; i < 13; ++i) {
                a += fmt::format(" {:08x}", job.depth_target[i]);
            }
            for (u32 i = 0; i < 10; ++i) {
                b += fmt::format(" {:08x}", pm4[i]);
            }
            s.samples.try_emplace(fmt::format("record target{}\n      PM4 (8 DB + view + htile){}", a, b), 0);
        }
    }
    u32 control, stencil;
    std::memcpy(&control, &regs.depth_control, 4);
    std::memcpy(&stencil, &regs.stencil_control, 4);
    for (u32 i = 0; i < 8; ++i) {
        s.object_word_matches_control[i] += job.depth[i] == control;
        s.object_word_matches_stencil[i] += job.depth[i] == stencil;
    }
    if (s.samples.size() < 12) {
        std::string a;
        for (u32 i = 0; i < 8; ++i) {
            a += fmt::format(" {:08x}", job.depth[i]);
        }
        s.samples.try_emplace(fmt::format("depth object{}; PM4 DB_DEPTH_CONTROL {:08x} DB_STENCIL_CONTROL {:08x}", a,
                                          control, stencil),
                              0);
    }
    s.poly_offset += regs.poly_offset.front_scale != 0.0f || regs.poly_offset.front_offset != 0.0f ||
                     regs.poly_offset.back_scale != 0.0f || regs.poly_offset.back_offset != 0.0f;
    s.stencil_test += regs.depth_control.stencil_enable;
    s.depth_clear += regs.depth_render_control.depth_clear_enable;
    s.stencil_clear += regs.depth_render_control.stencil_clear_enable;
    s.z_export += regs.depth_shader_control.z_export_enable;
    s.depth_bounds += regs.depth_control.depth_bounds_enable;
}

std::string DepthParityReport() {
    auto& s = depth_parity;
    if (!s.draws) {
        return {};
    }
    std::string text = fmt::format("  depth parity: {} draws, {} without a depth target in the record; target words "
                                   "differing from PM4:",
                                   s.draws, s.no_target);
    for (u32 i = 0; i < 10; ++i) {
        text += fmt::format(" w{}={}", i, s.target_word_differs[i]);
    }
    text += "\n  depth object words equal to DB_DEPTH_CONTROL:";
    for (u32 i = 0; i < 8; ++i) {
        text += fmt::format(" {}", s.object_word_matches_control[i]);
    }
    text += "; to DB_STENCIL_CONTROL:";
    for (u32 i = 0; i < 8; ++i) {
        text += fmt::format(" {}", s.object_word_matches_stencil[i]);
    }
    text += fmt::format("\n  PM4 state the record lacks: polygon offset {}, stencil test {}, depth clear {}, stencil "
                        "clear {}, z export {}, depth bounds {}\n",
                        s.poly_offset, s.stencil_test, s.depth_clear, s.stencil_clear, s.z_export, s.depth_bounds);
    for (const auto& [sample, n] : s.samples) {
        text += fmt::format("    {}\n", sample);
    }
    s = DepthParityStats{};
    return text;
}

bool Rasterizer::NdgiTakeoverDraw(const GraphicsPipeline* pipeline) {
    const auto& config = Takeover();
    const auto* fragment = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const u32 ps_hash = fragment ? u32(fragment->pgm_hash) : 0;
    const u32 vs_hash = u32(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
    if (!config.Wants(ps_hash)) {
        return false;
    }
    auto& stats = takeover_stats;
    const auto report = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now - stats.last < std::chrono::seconds(10)) {
            return;
        }
        std::string text = fmt::format("NDGI takeover (10 s): {} drawn ({:.3f} ms CPU each), {} checked, {} listed, {} PM4 "
                                       "draws without a record, {} with another record's shaders, {} stale records, "
                                       "{} failed; records {} submitted, {} claimed by a packet, {} far packets, {} "
                                       "shader mismatches, {} never claimed; SetTargets {} passed, {} never passed; {} block "
                                       "buffers written by the GPU; {} draws without a packet address; viewports: {} inherited, {} others "
                                       "replaced, {} jittered",
                                       stats.drawn, stats.drawn ? stats.prepare_ms / stats.drawn : 0.0, stats.checked,
                                       stats.listed, stats.no_record, stats.other_shader, stats.stale, stats.failed,
                                       takeover_submitted.exchange(0), takeover_claimed.exchange(0),
                                       takeover_far.exchange(0), takeover_mismatch.exchange(0), takeover_evicted.exchange(0),
                                       takeover_targets_passed.exchange(0), takeover_targets_dropped.exchange(0),
                                       stats.srt_gpu_written, stats.no_address, stats.inherited_viewport,
                                       stats.other_viewport, stats.jittered);
        std::vector<std::pair<u64, std::string>> failures;
        for (const auto& [why, n] : stats.failures) {
            failures.emplace_back(n, why);
        }
        std::sort(failures.rbegin(), failures.rend());
        for (size_t i = 0; i < failures.size() && i < 40; ++i) {
            text += fmt::format("\n  failed x{}: {}", failures[i].first, failures[i].second);
        }
        std::vector<std::pair<u64, std::string>> listed;
        for (const auto& [key, l] : stats.list) {
            listed.emplace_back(l.count, fmt::format("vs {:08x} ps {:08x}: {}", key.first, key.second, l.what));
        }
        std::sort(listed.rbegin(), listed.rend());
        for (size_t i = 0; i < listed.size() && i < 60; ++i) {
            text += fmt::format("\n  can take x{}: {}", listed[i].first, listed[i].second);
        }
        if (stats.drawn) {
            auto& pr = ndgi_profile;
            text += fmt::format("\n  per drawn draw, us: target {:.1f}, prepare start {:.1f}, program {:.1f}, user data "
                                "{:.1f}, resources {:.1f}, (bindings) {:.1f}, descriptor set {:.1f}, geometry {:.1f}, "
                                "(rest of prepare + checks) {:.1f}, barriers + target view {:.1f}, record {:.1f}, "
                                "defer {:.1f}; new host buffers {}, new descriptor pools {}",
                                pr.ns[0] / 1e3 / stats.drawn, pr.ns[1] / 1e3 / stats.drawn, pr.ns[2] / 1e3 / stats.drawn,
                                pr.ns[3] / 1e3 / stats.drawn, pr.ns[4] / 1e3 / stats.drawn, pr.ns[5] / 1e3 / stats.drawn,
                                pr.ns[6] / 1e3 / stats.drawn, pr.ns[7] / 1e3 / stats.drawn, pr.ns[8] / 1e3 / stats.drawn,
                                pr.ns[9] / 1e3 / stats.drawn, pr.ns[10] / 1e3 / stats.drawn,
                                pr.ns[11] / 1e3 / stats.drawn, pr.new_buffers, pr.new_pools);
            pr = NdgiProfile{};
        }
        std::printf("%s\n%s", text.c_str(), DepthParityReport().c_str());
        std::fflush(stdout);
        stats = TakeoverStats{};
        stats.last = now;
    };
    JobPtr job_ptr;
    {
        std::scoped_lock lk{takeover_mutex};
        if (!ndgi_draw_address) ++stats.no_address;
        // Records are in PM4 order: the one this draw's packet claimed is this draw's; any before
        // it belong to draws that passed without one (dropped draws).
        // (the whole queue: records whose draws never come must not hide later ones)
        for (size_t i = 0; ndgi_draw_address && i < takeover_ready.size(); ++i) {
            const auto& r = *takeover_ready[i];
            if (r.claimed_at == ndgi_draw_address) {
                job_ptr = std::move(takeover_ready[i]);
                stats.stale += i;
                takeover_ready.erase(takeover_ready.begin(), takeover_ready.begin() + i + 1);
                break;
            }
        }
    }
    if (!job_ptr) {
        ++stats.no_record;
        report();
        return false;
    }
    // The viewport of the registers the PM4 path draws this packet with. A context that never
    // set one inherits it (as its render targets), and its record holds what the context's field
    // held before: zeros, or leftovers (the grass pass 1ffff7ad drew with "8.8e-44 0 0 0" in some
    // frames, a degenerate viewport that lit a band of the screen white).
    {
        const auto& vregs = stage_regs ? *stage_regs : liverpool->regs;
        const auto& vp = vregs.viewports[0];
        const auto& ctl = vregs.viewport_control;
        const std::array<float, 6> pm4{ctl.xscale_enable ? vp.xscale : 1.0f,   ctl.yscale_enable ? vp.yscale : 1.0f,
                                       ctl.zscale_enable ? vp.zscale : 1.0f,   ctl.xoffset_enable ? vp.xoffset : 0.0f,
                                       ctl.yoffset_enable ? vp.yoffset : 0.0f, ctl.zoffset_enable ? vp.zoffset : 0.0f};
        if (std::memcmp(job_ptr->viewport, pm4.data(), sizeof(job_ptr->viewport)) != 0) {
            const bool zeros = job_ptr->viewport[0] == 0.0f && job_ptr->viewport[1] == 0.0f;
            ++(zeros ? stats.inherited_viewport : stats.other_viewport);
            std::memcpy(job_ptr->viewport, pm4.data(), sizeof(job_ptr->viewport));
        }
    }
    const NdgiShadowJob& job = *job_ptr;
    if ((!job.ps_disabled && u32(job.ps.hash) != ps_hash) || u32(job.vs.hash) != vs_hash) {
        ++stats.other_shader;
        report();
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    ndgi_profile.Start();
    if (config.list && (job.depth[0] & 0x7)) {
        NdgiDepthParity(job);
    }
    // The target, as the PM4 path binds it (the texture cache's image of the NDGI target).
    AmdGpu::ColorBuffer col{};
    std::memcpy(&col, job.rt[0], sizeof(col));
    const AmdGpu::CbDbExtent hint{.width = u16(job.rt[0][15] & 0xffff), .height = u16(job.rt[0][15] >> 16)};
    if (job.rt_count != 1 || !col.Address()) {
        ++stats.failed;
        ++stats.failures[fmt::format("vs {:08x} ps {:08x}: {} render targets, target 0 at {:#x}", vs_hash, ps_hash,
                                     job.rt_count, col.Address())];
        report();
        return false;
    }
    VideoCore::TextureCache::ImageDesc rt_desc(col, hint);
    const auto image_id = texture_cache.FindImage(rt_desc);
    auto& image = texture_cache.GetImage(image_id);
    const u32 slice = rt_desc.view_info.range.base.layer;
    const u32 mip = rt_desc.view_info.range.base.level;
    const u32 width = std::max(image.info.size.width >> mip, 1u);
    const u32 height = std::max(image.info.size.height >> mip, 1u);
    auto draw = std::make_shared<NdgiDraw>();
    draw->trace = config.check;
    std::string why;
    ndgi_profile.Mark(0);
    // The depth target, from the record's DepthRenderTarget, as the PM4 path binds it.
    VideoCore::ImageId depth_id{};
    std::optional<VideoCore::TextureCache::ImageDesc> depth_desc;
    vk::Format depth_format = vk::Format::eUndefined;
    bool depth_stencil = false;
    AmdGpu::DepthBuffer db{};
    if (NdgiDepthTest(job) && job.has_depth && !(job.depth[0] & 0xd)) {
        std::memcpy(&db, job.depth_target, sizeof(db));
        AmdGpu::DepthView view;
        AmdGpu::DepthControl control;
        std::memcpy(&view, &job.depth_target[8], 4);
        std::memcpy(&control, &job.depth[0], 4);
        const VAddr htile = VAddr(job.depth_target[9]) << 8;
        const AmdGpu::CbDbExtent db_hint{.width = u16(job.depth_target[12] & 0xffff),
                                         .height = u16(job.depth_target[12] >> 16)};
        if (!db.DepthValid()) {
            why = "depth test without a valid depth buffer";
        } else {
            depth_desc.emplace(db, view, control, htile, db_hint);
            depth_id = texture_cache.FindImage(*depth_desc);
            auto& depth_image = texture_cache.GetImage(depth_id);
            if (texture_cache.IsMetaCleared(htile, depth_desc->view_info.range.base.layer)) {
                why = "depth target with a pending clear";
            } else if (depth_image.info.num_samples > 1) {
                why = "multisampled depth target";
            } else {
                depth_format = depth_desc->view_info.format;
                depth_stencil = db.StencilValid() && depth_image.info.props.has_stencil;
            }
        }
    }
    if (!why.empty()) {
    } else if (image.info.num_samples > 1) {
        why = "multisampled target";
    } else if ([&] {
                   // A broken descriptor (an assertion in the texture cache or the format tables)
                   // fails the draw: it stays on PM4.
                   const bool before = gow3_assert_throws;
                   gow3_assert_throws = true;
                   bool ok = false;
                   try {
                       ndgi_sampler_lod_bias =
                           !Gow3Toggle::Disabled(Gow3Toggle::SceneMipBias) && SceneMaterialDraw(*pipeline)
                               ? upscaler->SceneMipBias()
                               : 0.0f;
                       ok = NdgiPrepareDraw(job, rt_desc.view_info.format, width, height, hint, *draw, why,
                                            depth_format, depth_stencil);
                   } catch (const std::exception& e) {
                       why = std::string("prepare threw: ") + e.what();
                   } catch (...) {
                       why = "prepare threw";
                   }
                   gow3_assert_throws = before;
                   return ok;
               }() &&
               std::find(draw->sampled.begin(), draw->sampled.end(), image_id) != draw->sampled.end()) {
        why = "samples its own target (another mip or slice)";
    } else if (why.empty() && depth_id &&
               std::find(draw->sampled.begin(), draw->sampled.end(), depth_id) != draw->sampled.end()) {
        why = "samples its depth target";
    } else if (why.empty() && draw->program &&
               draw->program->write_mask != u32(pipeline->GetGraphicsKey().write_masks[0])) {
        // The blend object is not the only source of CB_TARGET_MASK (fa5be240 runs with the
        // whole target masked off while its blend object writes every channel).
        why = fmt::format("write mask {:#x}, PM4 {:#x}", draw->program->write_mask,
                          u32(pipeline->GetGraphicsKey().write_masks[0]));
    }
    if (!why.empty()) {
        ++stats.failed;
        ++stats.failures[fmt::format("vs {:08x} ps {:08x}: {}", u32(job.vs.hash), ps_hash, why)];
        report();
        return false;
    }
    // The temporal upscaler's sub-pixel jitter, as the PM4 path gives geometry drawn with the
    // scene depth (DrawRecord): passes that test depth EQUAL must land where the jittered depth
    // pass drew.
    if (depth_id && upscaler->Enabled() && depth_id == camera_motion->Depth() &&
        (job.index_count > 6 || job.instance_count > 1)) {
        const auto jitter = upscaler->Jitter();
        auto& vp = draw->viewport;
        vp.x += jitter[0];
        vp.y += jitter[1];
        static const bool pad = [] { // as GOW3_JITTER_VIEWPORT_PAD in UpdateViewportScissorState
            const char* env = std::getenv("GOW3_JITTER_VIEWPORT_PAD");
            return !(env && env[0] == '0');
        }();
        if (pad && (jitter[0] != 0.0f || jitter[1] != 0.0f)) {
            const float sx = vp.width < 0.0f ? -1.0f : 1.0f;
            const float sy = vp.height < 0.0f ? -1.0f : 1.0f;
            vp.x -= 0.5f * sx;
            vp.width += sx;
            vp.y -= 0.5f * sy;
            vp.height += sy;
        }
        ++stats.jittered;
    }
    if (config.list) {
        auto& l = stats.list[{vs_hash, ps_hash}];
        if (!l.count++) {
            l.what = fmt::format("{}x{} {} blend {:08x} depth {:08x} raster {:08x} primitive {:#x} indices {}{}", width,
                                 height, vk::to_string(rt_desc.view_info.format), job.blend[0], job.depth[0],
                                 job.raster[0], job.primitive_type, job.index_count,
                                 draw->program->blending ? " (blends)" : "");
        }
        ++stats.listed;
        report();
        return false;
    }
    // Checked: each pixel shader's first draws, then one every 20 s (a stall each).
    static std::map<u32, std::pair<u32, std::chrono::steady_clock::time_point>> checks;
    auto& [check_count, last_check] = checks[ps_hash];
    // (GOW3_NDGI_CHECK_SECONDS: the interval after the first two checks, default 20)
    static const auto check_interval = std::chrono::duration<double>(
        std::getenv("GOW3_NDGI_CHECK_SECONDS") ? std::atof(std::getenv("GOW3_NDGI_CHECK_SECONDS")) : 20.0);
    const bool check = config.check && BytesPerPixel(rt_desc.view_info.format) &&
                       (check_count < 2 ? started - last_check > std::chrono::seconds(2)
                                        : started - last_check > check_interval);
    if (check) {
        ++check_count;
        last_check = started;
    }

    const bool is_clear = texture_cache.IsMetaCleared(col.CmaskAddress(), slice);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, rt_desc);
    texture_cache.TouchMeta(col.CmaskAddress(), slice, false);
    const vk::DeviceSize pixels = vk::DeviceSize(width) * height;
    const vk::BufferImageCopy region{.imageSubresource = {vk::ImageAspectFlagBits::eColor, mip, slice, 1},
                                     .imageExtent = {width, height, 1}};
    std::shared_ptr<HostBuffer> saved, ndgi_result;
    if (check) {
        // The target before the draw, to put back for the PM4 draw.
        const u32 bpp = BytesPerPixel(rt_desc.view_info.format);
        saved = MakeHostBuffer(instance, pixels * bpp, vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc);
        ndgi_result = MakeHostBuffer(instance, pixels * bpp, vk::BufferUsageFlagBits::eTransferDst);
        scheduler.EndRendering();
        runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                        vk::AccessFlagBits2::eTransferRead, rt_desc.view_info.range);
        runtime.FlushBarriers();
        scheduler.Record([img = image.GetImage(), buf = saved->buffer, region](vk::CommandBuffer cmd) {
            cmd.copyImageToBuffer(img, vk::ImageLayout::eTransferSrcOptimal, buf, region);
        });
    }
    ndgi_profile.Mark(8);
    NdgiTransitReads(*draw);
    runtime.Transit(&image, vk::ImageLayout::eColorAttachmentOptimal, vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                    vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eColorAttachmentRead,
                    rt_desc.view_info.range);
    runtime.FlushBarriers();
    RenderState state{};
    state.width = u16(width);
    state.height = u16(height);
    state.num_layers = 1;
    state.num_color_attachments = 1;
    if (depth_id) {
        const auto& depth_view = texture_cache.FindDepthTarget(depth_id, *depth_desc);
        auto& depth_image = texture_cache.GetImage(depth_id);
        const auto layout = depth_image.info.props.has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                               : vk::ImageLayout::eDepthReadOnlyOptimal;
        runtime.Transit(&depth_image, layout,
                        vk::PipelineStageFlagBits2::eEarlyFragmentTests | vk::PipelineStageFlagBits2::eLateFragmentTests,
                        vk::AccessFlagBits2::eDepthStencilAttachmentRead, depth_desc->view_info.range);
        runtime.FlushBarriers();
        state.width = std::min<u32>(state.width, depth_image.info.size.width);
        state.height = std::min<u32>(state.height, depth_image.info.size.height);
        auto& ds = state.depth_stencil_attachment;
        ds.image_view = *depth_view.image_view;
        ds.image_layout = depth_image.backing->state.layout;
        ds.clear_value = {};
        ds.is_clear = 0;
        ds.has_depth = true;
        ds.has_stencil = depth_stencil;
        depth_image.usage.depth_target = true;
    }
    auto& attachment = state.color_attachments[0];
    attachment.image_view = *image_view.image_view;
    attachment.image_layout = image.backing->state.layout;
    attachment.clear_value = (is_clear ? LiverpoolToVK::ColorBufferClearValue(col) : vk::ClearValue{}).color.uint32;
    attachment.is_clear = is_clear;
    ndgi_profile.Mark(9);
    scheduler.BeginRendering(state);
    scheduler.Record([draw](vk::CommandBuffer cmd) { RecordNdgiDraw(cmd, *draw); });
    scheduler.GetDynamicState().Invalidate(); // the PM4 path's dynamic state is unknown now
    ++stats.drawn;
    ndgi_profile.Mark(10);
    if (!check) {
        scheduler.DeferOperation([draw] {}); // released once the GPU is past this draw
        ndgi_profile.Mark(11);
        stats.prepare_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        report();
        return true;
    }
    // Check: read the NDGI result back, put the target back, let the PM4 path draw, read it back.
    scheduler.EndRendering();
    runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eTransferRead, rt_desc.view_info.range);
    runtime.FlushBarriers();
    scheduler.Record([img = image.GetImage(), buf = ndgi_result->buffer, region](vk::CommandBuffer cmd) {
        cmd.copyImageToBuffer(img, vk::ImageLayout::eTransferSrcOptimal, buf, region);
    });
    runtime.Transit(&image, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eTransferWrite, rt_desc.view_info.range);
    runtime.FlushBarriers();
    scheduler.Record([img = image.GetImage(), buf = saved->buffer, region](vk::CommandBuffer cmd) {
        cmd.copyBufferToImage(buf, img, vk::ImageLayout::eTransferDstOptimal, region);
    });
    if (is_clear) {
        // The target is put back as it was before the clear the NDGI render pass made: the PM4
        // draw makes it again.
        texture_cache.TouchMeta(col.CmaskAddress(), slice, true);
    }
    ++stats.checked;
    takeover_check = TakeoverCheck{draw, saved, ndgi_result, image_id, rt_desc.view_info.range, region,
                                   rt_desc.view_info.format, width, height, job.sequence, started, vs_hash, ps_hash};
    {
        const auto& key = pipeline->GetGraphicsKey();
        u32 blend0, shader_mask;
        std::memcpy(&blend0, &key.blend_controls[0], 4);
        std::memcpy(&shader_mask, &key.cb_shader_mask, 4);
        takeover_check->pm4_key = fmt::format("PM4 key: {} attachments, mrt mask {:#x}, write mask 0 {:#x}, blend 0 {:08x}, "
                                              "cb shader mask {:08x}; NDGI program write mask {:#x}",
                                              key.num_color_attachments, key.mrt_mask, u32(key.write_masks[0]), blend0,
                                              shader_mask, draw->program->write_mask);
        const auto& regs = stage_regs ? *stage_regs : liverpool->regs;
        const auto word = [](const auto& r) {
            u32 v;
            std::memcpy(&v, &r, 4);
            return v;
        };
        takeover_check->pm4_key += fmt::format(
            "\n  PM4 clip: clamp {} clip {} PA_CL_CLIP_CNTL {:08x} DB_RENDER_OVERRIDE {:08x} polygon {:08x} poly "
            "offset bias {} PA_CL_VTE {:08x} PA_SU_SC_MODE {:08x}; record raster {:08x} {:08x} {:08x} {:08x} {:08x} "
            "{:08x} {:08x} {:08x}",
            u32(key.depth_clamp_enable), u32(key.depth_clip_enable), word(regs.clipper_control),
            word(regs.depth_render_override), word(regs.polygon_control), regs.polygon_control.NeedsBias(),
            word(regs.viewport_control), word(regs.polygon_control), job.raster[0], job.raster[1], job.raster[2],
            job.raster[3], job.raster[4], job.raster[5], job.raster[6], job.raster[7]);
        {
            const auto* vs_info = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
            const auto* snap = vs_info ? vs_info->Snapshot() : nullptr;
            takeover_check->blocks = fmt::format(
                "; VS block record {:x}{:08x} PM4 {:x}{:08x}", job.srt[0][1], job.srt[0][0],
                snap && snap->user_data_size > 1 ? snap->user_data[1] : 0,
                snap && snap->user_data_size > 1 ? snap->user_data[0] : 0);
            if (is_clear) {
                takeover_check->blocks += "; the target had a pending clear";
            }
            takeover_check->blocks += fmt::format(
                "; topology record {:#x} index {} B, PM4 {:#x} index {} restart {} ({:#x})", job.primitive_type,
                job.index_size, u32(regs.primitive_type), u32(regs.index_buffer_type.index_type),
                u32(regs.enable_primitive_restart), u32(regs.primitive_restart_index));
        }
        // The flat user data each path gives the stages (PM4: the packet's snapshot).
        for (u32 s = 0; s < 2; ++s) {
            const auto* pm4_info = pipeline->GetStages()[s == 0 ? u32(Shader::SwStage::Vertex)
                                                                : u32(Shader::SwStage::Fragment)];
            const auto* snap = pm4_info ? pm4_info->Snapshot() : nullptr;
            const auto& mine = draw->program->st[s].info->flattened_ud_buf;
            if (!snap) {
                takeover_check->pm4_key += fmt::format("\n  {} flat: no PM4 snapshot", s ? "ps" : "vs");
                continue;
            }
            std::string text = fmt::format("\n  {} flat: NDGI {} dwords, PM4 {} (user data {})", s ? "ps" : "vs",
                                           mine.size(), snap->flat_size, snap->user_data_size);
            u32 differ = 0;
            for (u32 k = 0; k < std::min<u32>(u32(mine.size()), snap->flat_size); ++k) {
                if (mine[k] != snap->flat[k] && differ++ < 12) {
                    text += fmt::format(" [{}] {:08x}/{:08x}", k, mine[k], snap->flat[k]);
                }
            }
            takeover_check->pm4_key += text + fmt::format("; {} differ; record user data ({}):", differ,
                                                          job.srt_dwords[s]);
            for (u32 k = 0; k < 16; ++k) takeover_check->pm4_key += fmt::format(" {:08x}", job.srt[s][k]);
            takeover_check->pm4_key += "; slots";
            for (const auto& u : draw->views[s].slots) {
                takeover_check->pm4_key += fmt::format(" {:02x}@{}x{}#{}", u.type, u.start, u.Dwords(), u.api_slot);
            }
        }
        takeover_check->pm4_key += fmt::format("; instances PM4 {} record {}; indices PM4 {} record {}",
                                               regs.num_instances.NumInstances(), job.instance_count,
                                               regs.num_indices, job.index_count);
    }
    report();
    return false;
}

// After the PM4 draw of a checked takeover draw: read its result back and compare.
void Rasterizer::NdgiTakeoverCheckAfter() {
    if (!takeover_check) {
        return;
    }
    auto c = std::move(*takeover_check);
    takeover_check.reset();
    auto& image = texture_cache.GetImage(c.image_id);
    scheduler.EndRendering();
    runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eTransferRead, c.range);
    runtime.FlushBarriers();
    std::shared_ptr<HostBuffer> pm4_result =
        MakeHostBuffer(instance, vk::DeviceSize(c.width) * c.height * BytesPerPixel(c.format),
                       vk::BufferUsageFlagBits::eTransferDst);
    scheduler.Record([img = image.GetImage(), buf = pm4_result->buffer, region = c.region](vk::CommandBuffer cmd) {
        cmd.copyImageToBuffer(img, vk::ImageLayout::eTransferSrcOptimal, buf, region);
    });
    scheduler.Finish();
    const auto cmp = ComparePixels(c.format, c.ndgi->data, pm4_result->data, u64(c.width) * c.height);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c.started).count();
    std::printf("NDGI takeover check #%llu vs %08x ps %08x: %ux%u %s; NDGI vs PM4 in the real target: %s; %.1f ms%s\n",
                static_cast<unsigned long long>(c.sequence), c.vs, c.ps, c.width, c.height, vk::to_string(c.format).c_str(),
                cmp.text.c_str(), ms, c.blocks.c_str());
    const bool differs = cmp.text.find(" 0 not bit-identical") == std::string::npos;
    if (differs) {
        std::printf("  resources:%s\n  %s\n", c.draw->mapping.c_str(), c.pm4_key.c_str());
    }
    std::fflush(stdout);
    const char* dir = std::getenv("GOW3_NDGI_SHADOW_DIR");
    if (dir && *dir && cmp.decoded && differs) {
        const float scale = cmp.peak > 1.0f ? 1.0f / cmp.peak : 1.0f;
        WritePpm(fmt::format("{}/ndgi-takeover-{}.ppm", dir, c.sequence), c.format, c.ndgi->data, c.width, c.height, scale);
        WritePpm(fmt::format("{}/ndgi-pm4-{}.ppm", dir, c.sequence), c.format, pm4_result->data, c.width, c.height, scale);
    }
}

} // namespace Vulkan

// ---- NDGI/PM4 parity (GOW3_NDGI_PARITY) ----------------------------------------------------

namespace {

std::mutex parity_mutex;
std::map<u64, std::unique_ptr<NdgiParityJob>> parity_jobs; // by command buffer write pointer

struct ParityCheck {
    u64 match{}, mismatch{};
    std::vector<std::string> examples;
};
std::map<std::string, ParityCheck> parity_checks;
std::map<std::string, u64> parity_usage; // usage slot type sets per stage and binding model
u64 parity_draws{}, parity_matched{}, parity_unmatched{}, parity_far{}, parity_stale{};
std::map<std::pair<u64, u64>, u64> parity_unmatched_shaders; // PM4 draws without a record: VS, PS code
std::map<u64, std::pair<u32, u64>> parity_calls;              // cmdptr -> NDGI entry, caller
std::map<std::pair<u32, u64>, u64> parity_unmatched_calls;    // last NDGI call before such draws
struct BlockStats {
    u64 buffers{}, gpu_written{}, textures{}, constants_bytes{};
    std::map<u64, u64> unique_buffers;        // data address -> bytes (from the V#)
    std::map<u64, u64> unique_gpu_buffers;
    std::map<std::string, u64> buffer_shapes; // stride of the buffer objects
    // Constants that decode as buffer descriptors (V#: guest base, stride, records).
    u64 const_vsharps{}, const_other{}, const_gpu{};
    std::map<u64, u64> const_buffers, const_gpu_buffers; // base -> bytes
    std::map<u32, u64> const_strides;
};
std::map<std::string, BlockStats> block_stats; // per stage

// Compute dispatches: NDGI records by command buffer write pointer, checked against PM4.
std::map<u64, std::unique_ptr<NdgiParityDispatch>> parity_dispatches;
struct DispatchCheck {
    u64 match{}, mismatch{};
    std::vector<std::string> examples;
};
std::map<std::string, DispatchCheck> dispatch_checks;
u64 dispatch_packets{}, dispatch_matched{}, dispatch_unmatched{};
std::map<u64, u64> dispatch_unmatched_programs; // PM4 dispatches without a record: program address
std::map<std::pair<u32, u64>, u64> dispatch_kinds;  // NDGI entry, program address
thread_local NdgiParityDispatch current_dispatch;
thread_local bool current_dispatch_valid = false;

// The GPU address -> writer registry: the buffers each dispatch writes, from its shader.
struct RegistryWrite {
    u64 lo, hi, hash;
    u32 serial;
    bool recorded; // the dispatch matched an NDGI record
    bool in_srt;   // the written V# is one of the NDGI SRT's
};
std::vector<RegistryWrite> registry;
bool registry_open = false;
u32 registry_dispatches = 0;
bool parity_final_printed = false;
// Render target and depth surfaces the PM4 draws of the window bind, and storage images
// dispatches write: address -> draws / dispatches.
std::map<u64, u64> rt_color_writes, rt_depth_writes, image_writes;
// Textures the matched draws read: stage ("ps block", "ps api", ...) -> address -> NDGI kind.
std::map<std::string, std::map<u64, u32>> texture_reads;
// Submit list segments and SetTargets calls, by the address their first packet is at (their own
// lock: NdgiParityPacket runs for every PM4 packet).
std::mutex stream_mutex;
std::map<u64, NdgiParitySegment> segments;          // begin -> segment
std::map<u64, NdgiParityTargets> targets_at;         // cmdptr -> SetTargets call
std::vector<NdgiParitySegment> gpu_order;            // segments as the PM4 stream enters them
std::optional<NdgiParityTargets> stream_targets;     // last SetTargets the PM4 stream passed
u64 draws_after_empty = 0;

void ParityNote(const std::string& name, bool ok, const std::function<std::string()>& detail) {
    auto& c = parity_checks[name];
    if (ok) {
        ++c.match;
        return;
    }
    ++c.mismatch;
    if (c.examples.size() < 3) {
        c.examples.push_back(detail());
    }
}

u32 Word(const void* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return v;
}

void PrintParity(const char* why) {
    std::string out = fmt::format("NDGI parity ({}): {} PM4 draws while records were pending, {} matched, "
                                  "{} without a record ({} of them paired with another frame's record), {} "
                                  "records left\n",
                                  why, parity_draws, parity_matched, parity_unmatched, parity_stale,
                                  parity_jobs.size());
    for (const auto& [name, c] : parity_checks) {
        out += fmt::format("  {:24s} {:6} match {:6} differ\n", name, c.match, c.mismatch);
        for (const auto& e : c.examples) {
            out += fmt::format("      {}\n", e);
        }
    }
    {
        std::vector<std::pair<u64, std::pair<u32, u64>>> calls;
        for (const auto& [k, n] : parity_unmatched_calls) {
            calls.emplace_back(n, k);
        }
        std::sort(calls.rbegin(), calls.rend());
        out += "  PM4 draws without an NDGI record, by the last NDGI call before them (entry, caller):\n";
        for (size_t i = 0; i < calls.size() && i < 16; ++i) {
            out += fmt::format("    {:6}  {:#x} from {:#x}\n", calls[i].first, calls[i].second.first, calls[i].second.second);
        }
        std::vector<std::pair<u64, std::pair<u64, u64>>> top;
        for (const auto& [k, n] : parity_unmatched_shaders) {
            top.emplace_back(n, k);
        }
        std::sort(top.rbegin(), top.rend());
        out += "  PM4 draws without an NDGI record, by VS / PS code address:\n";
        for (size_t i = 0; i < top.size() && i < 12; ++i) {
            out += fmt::format("    {:6}  vs {:08x} ps {:08x}\n", top[i].first, u32(ShaderHashAt(top[i].second.first)),
                               u32(ShaderHashAt(top[i].second.second)));
        }
    }
    for (const auto& [stage, s] : block_stats) {
        u64 bytes = 0, gpu_bytes = 0;
        for (const auto& [a, n] : s.unique_buffers) {
            bytes += n;
        }
        for (const auto& [a, n] : s.unique_gpu_buffers) {
            gpu_bytes += n;
        }
        out += fmt::format("  {} resource blocks: {} buffer refs ({} GPU-written), {} unique buffers {:.1f} MiB "
                           "({} GPU-written, {:.1f} MiB), {} texture refs, {:.1f} KiB of constants\n",
                           stage, s.buffers, s.gpu_written, s.unique_buffers.size(), bytes / 1048576.0,
                           s.unique_gpu_buffers.size(), gpu_bytes / 1048576.0, s.textures, s.constants_bytes / 1024.0);
        std::vector<std::pair<u64, std::string>> shapes;
        for (const auto& [k, n] : s.buffer_shapes) {
            shapes.emplace_back(n, k);
        }
        std::sort(shapes.rbegin(), shapes.rend());
        out += "      buffer objects by stride (stride xrefs):";
        for (size_t i = 0; i < shapes.size() && i < 10; ++i) {
            out += fmt::format(" {} x{}", shapes[i].second, shapes[i].first);
        }
        out += "\n";
        u64 cbytes = 0, cgpu = 0;
        for (const auto& [a, n] : s.const_buffers) {
            cbytes += n;
        }
        for (const auto& [a, n] : s.const_gpu_buffers) {
            cgpu += n;
        }
        out += fmt::format("      constants that are V#s: {} ({} other), {} unique buffers {:.1f} MiB, {} refs / {} "
                           "unique GPU-written ({:.1f} MiB); strides:",
                           s.const_vsharps, s.const_other, s.const_buffers.size(), cbytes / 1048576.0, s.const_gpu,
                           s.const_gpu_buffers.size(), cgpu / 1048576.0);
        std::vector<std::pair<u64, u32>> strides;
        for (const auto& [k, n] : s.const_strides) {
            strides.emplace_back(n, k);
        }
        std::sort(strides.rbegin(), strides.rend());
        for (size_t i = 0; i < strides.size() && i < 10; ++i) {
            out += fmt::format(" {} x{}", strides[i].second, strides[i].first);
        }
        out += "\n";
    }
    out += fmt::format("  dispatches: {} PM4 dispatches while records were pending, {} matched, {} without a "
                       "record, {} records left\n",
                       dispatch_packets, dispatch_matched, dispatch_unmatched, parity_dispatches.size());
    for (const auto& [name, c] : dispatch_checks) {
        out += fmt::format("    {:28s} {:6} match {:6} differ\n", name, c.match, c.mismatch);
        for (const auto& e : c.examples) {
            out += fmt::format("        {}\n", e);
        }
    }
    {
        std::vector<std::pair<u64, std::pair<u32, u64>>> kinds;
        for (const auto& [k, n] : dispatch_kinds) {
            kinds.emplace_back(n, k);
        }
        std::sort(kinds.rbegin(), kinds.rend());
        out += "    matched by NDGI entry and program:";
        for (size_t i = 0; i < kinds.size() && i < 8; ++i) {
            out += fmt::format(" {:#x}/{:#x} x{}", kinds[i].second.first, kinds[i].second.second, kinds[i].first);
        }
        out += "\n    without a record (program):";
        std::vector<std::pair<u64, u64>> progs;
        for (const auto& [k, n] : dispatch_unmatched_programs) {
            progs.emplace_back(n, k);
        }
        std::sort(progs.rbegin(), progs.rend());
        for (size_t i = 0; i < progs.size() && i < 6; ++i) {
            out += fmt::format(" {:#x} x{}", progs[i].second, progs[i].first);
        }
        out += "\n";
    }
    if (std::strcmp(why, "progress") != 0) {
        // Registry summary and the VS vertex streams resolved through it.
        u64 bytes = 0, recorded = 0, in_srt = 0;
        std::map<u64, u64> writers;
        for (const auto& w : registry) {
            bytes += w.hi - w.lo;
            recorded += w.recorded;
            in_srt += w.in_srt;
            writers[w.hash]++;
        }
        out += fmt::format("  registry: {} dispatches, {} written ranges ({:.1f} MiB), {} from a matched NDGI "
                           "dispatch, {} with the written V# in the NDGI SRT; writers:",
                           registry_dispatches, registry.size(), bytes / 1048576.0, recorded, in_srt);
        std::vector<std::pair<u64, u64>> wr;
        for (const auto& [h, n] : writers) {
            wr.emplace_back(n, h);
        }
        std::sort(wr.rbegin(), wr.rend());
        for (size_t i = 0; i < wr.size() && i < 8; ++i) {
            out += fmt::format(" {:08x} x{}", wr[i].second, wr[i].first);
        }
        out += "\n";
        auto sorted = registry;
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.lo < b.lo; });
        std::vector<u64> max_hi(sorted.size());
        for (size_t i = 0; i < sorted.size(); ++i) {
            max_hi[i] = std::max(sorted[i].hi, i ? max_hi[i - 1] : 0);
        }
        const auto vs = block_stats.find("vs");
        if (vs != block_stats.end()) {
            u64 n_whole = 0, b_whole = 0, n_part = 0, n_gpu_other = 0, b_gpu_other = 0, n_cpu = 0, n_srt = 0;
            u64 n_union = 0, b_union = 0, whole_hash_candidate = 0;
            std::vector<std::string> part_examples;
            std::map<u64, u64> by_writer;
            for (const auto& [base, size] : vs->second.const_buffers) {
                const RegistryWrite* whole = nullptr;
                bool part = false;
                auto it = std::upper_bound(sorted.begin(), sorted.end(), base + size - 1,
                                           [](u64 a, const RegistryWrite& w) { return a < w.lo; });
                std::vector<std::pair<u64, u64>> pieces; // overlapping writes, clipped to the stream
                for (size_t i = it - sorted.begin(); i-- > 0 && max_hi[i] > base;) {
                    const auto& w = sorted[i];
                    if (w.hi <= base) {
                        continue;
                    }
                    if (w.lo <= base && base + size <= w.hi) {
                        whole = &w;
                        break;
                    }
                    part = true;
                    pieces.emplace_back(std::max(w.lo, base), std::min(w.hi, base + size));
                    if (!whole) {
                        whole_hash_candidate = w.hash;
                    }
                }
                if (!whole && part) {
                    std::sort(pieces.begin(), pieces.end());
                    u64 covered = 0, at = base;
                    for (const auto& [lo, hi] : pieces) {
                        if (hi > at) {
                            covered += hi - std::max(lo, at);
                            at = hi;
                        }
                    }
                    if (covered + 16 >= size) { // a partial last element at most
                        ++n_union;
                        b_union += size;
                        by_writer[whole_hash_candidate]++;
                        continue;
                    }
                    if (part_examples.size() < 4) {
                        part_examples.push_back(fmt::format("stream {:#x}+{:#x}: {} writes cover {:#x} bytes", base,
                                                            size, pieces.size(), covered));
                    }
                }
                if (whole) {
                    ++n_whole;
                    b_whole += size;
                    n_srt += whole->in_srt;
                    by_writer[whole->hash]++;
                } else if (part) {
                    ++n_part;
                } else if (vs->second.const_gpu_buffers.contains(base)) {
                    ++n_gpu_other;
                    b_gpu_other += size;
                } else {
                    ++n_cpu;
                }
            }
            out += fmt::format("  vs vertex streams: {} unique; inside a range a dispatch wrote: {} ({:.1f} MiB, {} "
                               "of them written through an NDGI SRT V#), partly covered: {}, GPU-written without "
                               "a dispatch writer: {} ({:.1f} MiB), CPU-written: {}; writers:",
                               vs->second.const_buffers.size(), n_whole, b_whole / 1048576.0, n_srt, n_part,
                               n_gpu_other, b_gpu_other / 1048576.0, n_cpu);
            for (const auto& [h, n] : by_writer) {
                out += fmt::format(" {:08x} x{}", h, n);
            }
            out += fmt::format("\n      covered by several dispatches together: {} ({:.1f} MiB)\n", n_union,
                               b_union / 1048576.0);
            for (const auto& e : part_examples) {
                out += fmt::format("      partly: {}\n", e);
            }
        }
    }
    if (std::strcmp(why, "progress") != 0) {
        out += fmt::format("  render targets bound in the window: {} color, {} depth; storage images written by "
                           "dispatches: {}\n",
                           rt_color_writes.size(), rt_depth_writes.size(), image_writes.size());
        for (const auto& [stage, reads] : texture_reads) {
            std::map<u32, std::array<u64, 5>> by_kind; // color rt, depth, storage image, buffer range, other
            for (const auto& [addr, kind] : reads) {
                auto& c = by_kind[kind];
                if (rt_color_writes.contains(addr)) {
                    ++c[0];
                } else if (rt_depth_writes.contains(addr)) {
                    ++c[1];
                } else if (image_writes.contains(addr)) {
                    ++c[2];
                } else if (std::any_of(registry.begin(), registry.end(),
                                       [&](const auto& w) { return w.lo <= addr && addr < w.hi; })) {
                    ++c[3];
                } else {
                    ++c[4];
                }
            }
            out += fmt::format("  {} textures: {} unique;", stage, reads.size());
            for (const auto& [kind, c] : by_kind) {
                out += fmt::format(" kind {}: {} render target, {} depth, {} storage image, {} in a dispatch's "
                                   "buffer, {} other;",
                                   kind, c[0], c[1], c[2], c[3], c[4]);
            }
            out += "\n";
        }
        {
            std::scoped_lock slk{stream_mutex};
            u64 key_up = 0, key_same = 0, key_down = 0, seq_up = 0, seq_down = 0, flag_next = 0, flag_up = 0,
                flag_down = 0;
            for (size_t i = 1; i < gpu_order.size(); ++i) {
                const auto& a = gpu_order[i - 1];
                const auto& b = gpu_order[i];
                key_up += b.key > a.key;
                key_same += b.key == a.key;
                key_down += b.key < a.key;
                seq_up += b.seq > a.seq;
                seq_down += b.seq < a.seq;
                flag_next += b.flag == a.flag + 1;
                flag_up += b.flag > a.flag;
                flag_down += b.flag < a.flag;
            }
            out += fmt::format("  submit list: {} closed segments left, {} entered by the PM4 stream; consecutive pairs: "
                               "key up {} same {} down {}; close order up {} down {}; counter +1 {} up {} down {}\n      first:",
                               segments.size(), gpu_order.size(), key_up, key_same, key_down, seq_up, seq_down,
                               flag_next, flag_up, flag_down);
            for (size_t i = 0; i < gpu_order.size() && i < 16; ++i) {
                out += fmt::format(" {:#x}/{}/{}", gpu_order[i].key, gpu_order[i].flag, gpu_order[i].seq);
            }
            out += "\n";
        }
    }
    out += "  input usage slot types (stage, binding model: types):\n";
    std::vector<std::pair<u64, std::string>> usage;
    for (const auto& [k, n] : parity_usage) {
        usage.emplace_back(n, k);
    }
    std::sort(usage.rbegin(), usage.rend());
    for (const auto& [n, k] : usage) {
        out += fmt::format("    {:6}  {}\n", n, k);
    }
    std::printf("%s", out.c_str());
    std::fflush(stdout);
}

} // namespace

extern "C" void gow3_ndgi_parity_call(uint64_t cmdptr, uint32_t entry, uint64_t caller) {
    std::scoped_lock lk{parity_mutex};
    parity_calls[cmdptr] = {entry, caller};
}

extern "C" void gow3_ndgi_parity_targets(const NdgiParityTargets* targets) {
    std::scoped_lock lk{parity_mutex};
    if (!parity_final_printed) {
        std::scoped_lock slk{stream_mutex};
        targets_at.try_emplace(targets->cmdptr, *targets);
    }
}

extern "C" void gow3_ndgi_parity_segment(const NdgiParitySegment* segment) {
    std::scoped_lock lk{parity_mutex};
    if (!parity_final_printed && segment->end > segment->begin) {
        std::scoped_lock slk{stream_mutex};
        segments.try_emplace(segment->begin, *segment);
    }
}

namespace AmdGpu {
void NdgiParityPacket(u64 address, u32 /*opcode*/, const u32* /*words*/) {
    std::scoped_lock lk{stream_mutex};
    if (targets_at.empty() && segments.empty()) {
        return;
    }
    // Command buffer memory is reused every frame: each record fires once.
    if (const auto t = targets_at.find(address); t != targets_at.end()) {
        stream_targets = t->second;
        targets_at.erase(t);
    }
    if (const auto s = segments.find(address); s != segments.end()) {
        gpu_order.push_back(s->second);
        segments.erase(s);
    }
}
} // namespace AmdGpu

extern "C" void gow3_ndgi_parity_dispatch(const NdgiParityDispatch* dispatch) {
    auto copy = std::make_unique<NdgiParityDispatch>(*dispatch);
    std::scoped_lock lk{parity_mutex};
    if (!parity_final_printed) {
        registry_open = true;
    }
    // Command buffer memory is reused every frame: a record waits until the PM4 stream used the
    // one at the same address (a newer frame's record there is dropped, never paired wrongly).
    parity_dispatches.try_emplace(dispatch->cmdptr, std::move(copy));
}

extern "C" void gow3_ndgi_parity_submit(const NdgiParityJob* job) {
    auto copy = std::make_unique<NdgiParityJob>(*job);
    std::scoped_lock lk{parity_mutex};
    parity_jobs.try_emplace(job->cmdptr, std::move(copy)); // the older record first (see above)
}

namespace Vulkan {

void Rasterizer::NdgiParityCheck(const void* packet) {
    const u64 address = reinterpret_cast<u64>(packet);
    std::unique_ptr<NdgiParityJob> job_ptr;
    {
        std::scoped_lock lk{parity_mutex};
        if (parity_jobs.empty()) {
            // Waits for the dispatch records too (a few frames at most).
            if (parity_draws && parity_matched && !parity_final_printed &&
                (parity_dispatches.empty() || ++draws_after_empty > 4000)) {
                parity_final_printed = true;
                registry_open = false;
                PrintParity("all records matched or left");
            }
            return;
        }
        ++parity_draws;
        {
            const auto& r = liverpool->regs;
            for (u32 cb = 0; cb < 8; ++cb) {
                if (r.color_buffers[cb] && ((r.color_target_mask.raw >> (cb * 4)) & 0xf)) {
                    rt_color_writes[r.color_buffers[cb].Address()]++;
                }
            }
            if (r.depth_buffer.DepthValid()) {
                rt_depth_writes[r.depth_buffer.DepthAddress()]++;
            }
        }
        const auto unmatched = [&] {
            ++parity_unmatched;
            const auto& r = liverpool->regs;
            parity_unmatched_shaders[{u64(r.vs_program.address) << 8, u64(r.ps_program.address) << 8}]++;
            auto c = parity_calls.upper_bound(address);
            if (c != parity_calls.begin() && address - std::prev(c)->first < 64 * 1024) {
                parity_unmatched_calls[std::prev(c)->second]++;
            } else {
                parity_unmatched_calls[{0u, 0ull}]++;
            }
        };
        auto it = parity_jobs.upper_bound(address);
        if (it == parity_jobs.begin()) {
            unmatched();
            return;
        }
        --it;
        if (address - it->first > 64 * 1024) {
            ++parity_far;
            unmatched();
            return;
        }
        job_ptr = std::move(it->second);
        parity_jobs.erase(it);
        // Command buffer memory is reused every frame: when the CPU runs a frame ahead, the
        // nearest record can be another frame's. Such a pair differs in everything; the VS
        // program tells it apart (it never differs in a true pair).
        const auto& r = liverpool->regs;
        if (std::memcmp(job_ptr->vs.gnmx + 8, &r.vs_program, 8) != 0) {
            ++parity_stale;
            unmatched();
            return;
        }
        ++parity_matched;
    }
    const NdgiParityJob& job = *job_ptr;
    const auto& regs = liverpool->regs; // the PM4 thread, right before the draw
    const std::string where = fmt::format("caller {:#x} vs {:08x} ps {:08x}", job.caller, u32(job.vs.hash),
                                          u32(job.ps.hash));

    // Shader programs: PGM_LO/HI, RSRC1/RSRC2 as the Gnmx structs hold them.
    const auto program = [&](const char* name, const AmdGpu::ShaderProgram& pgm, const NdgiShadowShader& s) {
        u32 expected[4], actual[4];
        std::memcpy(expected, s.gnmx + 8, 16);
        std::memcpy(actual, &pgm, 16);
        ParityNote(fmt::format("{} program", name), std::memcmp(expected, actual, 8) == 0,
              [&] { return fmt::format("{}: NDGI {:08x}{:08x} PM4 {:08x}{:08x}", where, expected[1], expected[0], actual[1], actual[0]); });
        ParityNote(fmt::format("{} rsrc1/rsrc2", name), std::memcmp(expected + 2, actual + 2, 8) == 0,
              [&] { return fmt::format("{}: NDGI {:08x} {:08x} PM4 {:08x} {:08x}", where, expected[2], expected[3], actual[2], actual[3]); });
    };
    program("vs", regs.vs_program, job.vs);
    if (job.ps_disabled) {
        ParityNote("ps disabled (empty ps)", regs.ps_program.address == 0,
                   [&] { return fmt::format("{}: PM4 ps {:#x}", where, u64(regs.ps_program.address) << 8); });
    } else {
        program("ps", regs.ps_program, job.ps);
    }

    const auto reg_check = [&](const char* name, u32 expected, u32 actual) {
        ParityNote(name, expected == actual,
              [&] { return fmt::format("{}: NDGI {:#x} PM4 {:#x}", where, expected, actual); });
    };
    const auto Check2 = [&](const char* name, u32 expected, u32 actual, u32 cb) {
        ParityNote(name, expected == actual, [&] {
            return fmt::format("{}: rt {} of {}: NDGI {:#x} PM4 {:#x} (PM4 rt base {:#x})", where, cb, job.rt_count,
                               expected, actual, regs.color_buffers[cb].base_address);
        });
    };
    const u8* vg = job.vs.gnmx;
    const u8* pg = job.ps.gnmx;
    reg_check("vs out config", Word(vg + 0x18), Word(&regs.vs_output_config));
    reg_check("vs pos format", Word(vg + 0x1c), Word(&regs.shader_pos_format));
    reg_check("vs out cntl", Word(vg + 0x20), Word(&regs.vs_output_control));
    if (!job.ps_disabled) { // an unbound PS leaves its registers as they were
        reg_check("ps z format", Word(pg + 0x18), Word(&regs.z_export_format));
        reg_check("ps color format", Word(pg + 0x1c), Word(&regs.color_export_format));
        reg_check("ps input ena", Word(pg + 0x20), Word(&regs.ps_input_ena));
        reg_check("ps input addr", Word(pg + 0x24), Word(&regs.ps_input_addr));
        reg_check("ps num interp", Word(pg + 0x28) & 0x3f, regs.num_interp);
        reg_check("ps db shader cntl", Word(pg + 0x30), Word(&regs.depth_shader_control));
        reg_check("ps cb shader mask", Word(pg + 0x34), Word(&regs.color_shader_mask));
    }

    // PS inputs: each PS input semantic takes the VS export of the same semantic.
    {
        const u32 vs_slots = vg[3], vs_inputs = vg[0x24], vs_exports = vg[0x25];
        const u8* exports = vg + 0x28 + vs_slots * 4 + vs_inputs * 4;
        const u8* inputs = pg + 0x3c + pg[3] * 4; // PixelInputSemantic: 16 bits each
        bool ok = true;
        std::string detail;
        for (u32 i = 0; i < regs.num_interp && i < 32 && !job.ps_disabled; ++i) {
            const u32 sem = Word(inputs + i * 2) & 0xffff;
            u32 offset = ~0u;
            for (u32 e = 0; e < vs_exports; ++e) {
                const u16 ex = u16(vg[0x28 + vs_slots * 4 + vs_inputs * 4 + e * 2] |
                                   vg[0x28 + vs_slots * 4 + vs_inputs * 4 + e * 2 + 1] << 8);
                if ((ex & 0xff) == (sem & 0xff)) {
                    offset = (ex >> 8) & 0x1f;
                }
            }
            (void)exports;
            const auto& in = regs.ps_inputs[i];
            const bool same = offset == ~0u ? bool(in.use_default)
                                            : (!in.use_default && in.input_offset == offset);
            if (!same) {
                ok = false;
                if (detail.empty()) {
                    detail = fmt::format("{}: input {} semantic {:#x}: NDGI offset {} PM4 offset {} default {} flat {}"
                                         "; vs slots {} inputs {} exports {}:",
                                         where, i, sem, offset == ~0u ? -1 : int(offset), u32(in.input_offset),
                                         u32(in.use_default), u32(in.flat_shade), vs_slots, vs_inputs, vs_exports);
                    for (u32 e = 0; e < vs_exports && e < 8; ++e) {
                        detail += fmt::format(" {:04x}", Word(exports + e * 2) & 0xffff);
                    }
                    detail += "; ps inputs:";
                    for (u32 k = 0; k < regs.num_interp && k < 8; ++k) {
                        detail += fmt::format(" {:04x}", Word(inputs + k * 2) & 0xffff);
                    }
                }
            }
        }
        ParityNote("ps input mapping", ok, [&] { return detail; });
    }

    // Render targets: CB_COLOR registers (BASE .. FMASK_SLICE), when this context set them in
    // this frame; job contexts inherit the targets of the context that runs their commands.
    {
        // Every draw: are its targets those of the last SetTargets call the PM4 stream passed?
        const u32 pm4_rt0 = regs.color_buffers[0] ? regs.color_buffers[0].base_address : 0;
        const u32 pm4_depth = regs.depth_buffer.DepthValid() ? u32(regs.depth_buffer.DepthAddress() >> 8) : 0;
        std::scoped_lock lk{parity_mutex, stream_mutex};
        const auto* st = stream_targets ? &*stream_targets : nullptr;
        const bool ok = st && (pm4_rt0 ? st->rt0 == pm4_rt0 : st->depth == pm4_depth);
        ParityNote(job.rt_source == 1 && job.rt_age_ms < 15 ? "stream rule: own targets"
                                                             : "stream rule: inherited targets",
                   ok, [&] {
                       return fmt::format("{}: PM4 rt0 {:#x} depth {:#x}; last passed SetTargets {}", where,
                                          pm4_rt0, pm4_depth,
                                          st ? fmt::format("rt0 {:#x} depth {:#x} caller {:#x}", st->rt0,
                                                           st->depth, st->caller)
                                             : "none");
                   });
    }
    const bool set_here = job.rt_source == 1 && job.rt_age_ms < 15;
    ParityNote("rt set by this context", set_here,
               [&] { return fmt::format("{}: last SetTargets {} ms ago", where, int(job.rt_age_ms)); });
    // RT words are compared for targets this context set; inherited ones by the stream rule above.
    const bool own_targets = set_here;
    for (u32 cb = 0; cb < job.rt_count && cb < 8 && own_targets; ++cb) {
        u32 actual[11];
        std::memcpy(actual, &regs.color_buffers[cb], sizeof(actual));
        // A null NDGI target: Gnmx clears CB_COLOR_INFO only (format invalid).
        if (job.rt[cb][0] == 0 && job.rt[cb][4] == 0) {
            Check2("rt null (info 0)", 0, actual[4], cb);
            continue;
        }
        // Without an FMASK the binder points FMASK at the colour surface (base, slice).
        if (job.rt[cb][9] == 0 && job.rt[cb][10] == 0) {
            Check2("rt fmask = base", actual[0], actual[9], cb);
            Check2("rt fmask slice = slice", actual[2], actual[10], cb);
            actual[9] = actual[10] = 0;
        }
        for (u32 w = 0; w < 11; ++w) {
            if (w == 6) {
                continue; // DCC control (no Gnm field)
            }
            static const char* names[11] = {"rt base", "rt pitch", "rt slice", "rt view", "rt info", "rt attrib",
                                            "", "rt cmask", "rt cmask slice", "rt fmask", "rt fmask slice"};
            Check2(names[w], job.rt[cb][w], actual[w], cb);
        }
    }
    reg_check("blend control rt0", job.blend[0], Word(&regs.blend_control[0]));
    reg_check("depth control", job.depth[0], Word(&regs.depth_control));
    reg_check("polygon control", job.raster[0], Word(&regs.polygon_control));
    if (job.primitive_type != ~0u) {
        reg_check("primitive type", job.primitive_type, u32(regs.primitive_type));
    }

    // User data: the descriptor slots (resource, sampler, constant buffer) of the input usage
    // table, filled from the NDGI API slots; pointer slots are only counted.
    const auto user_data = [&](const char* name, const NdgiShadowShader& s, const NdgiParityStage& res,
                               const AmdGpu::ShaderProgram& pgm, bool pixel) {
        const u32 count = s.gnmx[3];
        const u32 slots_at = pixel ? 0x3c : 0x28;
        std::string types;
        bool ok = true, any = false;
        std::string detail;
        for (u32 i = 0; i < count; ++i) {
            UsageSlot slot;
            std::memcpy(&slot, s.gnmx + slots_at + i * 4, 4);
            types += fmt::format(" {:x}", slot.type);
            if (slot.type == 0x0a && res.block_set) {
                // User SRT: the resource block pointer (and, mode 3, the extra pointer).
                const u64 block = u64(pgm.user_data[slot.start]) | u64(pgm.user_data[slot.start + 1]) << 32;
                if (res.block_mode == 3 && slot.start + 3 < 16) {
                    const u64 extra = u64(pgm.user_data[slot.start + 2]) | u64(pgm.user_data[slot.start + 3]) << 32;
                    ParityNote(fmt::format("{} block extra pointer", name), extra == res.block_extra, [&] {
                        return fmt::format("{}: NDGI {:#x} PM4 {:#x}", where, res.block_extra, extra);
                    });
                }
                ParityNote(fmt::format("{} block mode 1 or 3", name), res.block_mode == 1 || res.block_mode == 3,
                           [&] { return fmt::format("{}: mode {}", where, res.block_mode); });
                if (!res.block_bytes) {
                    ParityNote(fmt::format("{} block captured", name), false, [&] {
                        return fmt::format("{}: {} constants {} buffers {} textures", where, res.block_constants,
                                           res.block_buffers, res.block_textures);
                    });
                    continue;
                }
                const bool plausible = block && (block >> 40) == 0 && (block & 3) == 0;
                ParityNote(fmt::format("{} block pointer is a guest address", name), plausible, [&] {
                    return fmt::format("{}: slot s[{}] flags {:#x}: {:08x} {:08x} {:08x} {:08x}", where, slot.start,
                                       slot.flags, pgm.user_data[slot.start], pgm.user_data[(slot.start + 1) % 16],
                                       pgm.user_data[(slot.start + 2) % 16], pgm.user_data[(slot.start + 3) % 16]);
                });
                if (!plausible) {
                    continue;
                }
                const auto* actual = reinterpret_cast<const u8*>(block);
                const bool same = block && std::memcmp(actual, res.block, res.block_bytes) == 0;
                ParityNote(fmt::format("{} block contents", name), same, [&] {
                    u32 at = 0;
                    while (block && at < res.block_bytes && actual[at] == res.block[at]) {
                        ++at;
                    }
                    return fmt::format("{}: block {:#x}, {} bytes ({} constants {} buffers {} textures), first "
                                       "difference at byte {}",
                                       where, block, res.block_bytes, res.block_constants, res.block_buffers,
                                       res.block_textures, at);
                });
                auto& s = block_stats[name];
                {
                    u32 at = res.block_constants * 16 + res.block_buffers * 8;
                    std::scoped_lock lk{parity_mutex};
                    auto& reads = texture_reads[fmt::format("{} block", name)];
                    for (u32 i = 0; i < res.block_textures && i < 32; ++i) {
                        const u32 kind = res.block_tex_kind[i];
                        const u32 bytes = kind == 2 || kind == 3 ? 32 : 16;
                        AmdGpu::Image img{};
                        std::memcpy(&img, res.block + at, bytes);
                        reads[img.Address()] = kind;
                        at += bytes;
                    }
                }
                s.constants_bytes += res.block_constants * 16;
                for (u32 c = 0; c < res.block_constants; ++c) {
                    AmdGpu::Buffer v;
                    std::memcpy(&v, res.block + c * 16, 16);
                    const u64 base = v.base_address;
                    const u32 words3 = Word(res.block + c * 16 + 12);
                    // A V#: a guest address, a plausible stride, records, and the buffer type
                    // bits of word 3 (TYPE = 0 at bits 30-31).
                    const bool vsharp = base >= 0x100000000ull && (base >> 40) == 0 && v.num_records != 0 &&
                                        v.GetStride() <= 256 && (words3 >> 30) == 0 && (words3 & 0xfff) != 0;
                    if (!vsharp) {
                        ++s.const_other;
                        continue;
                    }
                    const u64 size = std::max<u64>(v.GetSize(), 4);
                    ++s.const_vsharps;
                    s.const_buffers[base] = std::max(s.const_buffers[base], size);
                    s.const_strides[v.GetStride()]++;
                    if (buffer_cache.IsRangeGpuWritten(base, size)) {
                        ++s.const_gpu;
                        s.const_gpu_buffers[base] = size;
                    }
                }
                s.textures += res.block_textures;
                for (u32 b = 0; b < res.block_buffers && b < NDGI_BLOCK_BUFFERS; ++b) {
                    AmdGpu::Buffer v;
                    std::memcpy(&v, res.block_vsharps[b], 16);
                    const u64 addr = v.base_address;
                    const u64 size = std::max<u64>(v.GetSize(), 4);
                    const bool gpu = buffer_cache.IsRangeGpuWritten(addr, size);
                    ++s.buffers;
                    s.gpu_written += gpu;
                    s.unique_buffers[addr] = size;
                    if (gpu) {
                        s.unique_gpu_buffers[addr] = size;
                    }
                    s.buffer_shapes[fmt::format("{}", v.GetStride())]++;
                }
                continue;
            }
            const u32* expected = nullptr;
            const u32 index = slot.api_slot % NDGI_SHADOW_SLOTS;
            if (slot.type == 0x00 && res.texture_kind[index]) {
                expected = res.textures[index];
            } else if (slot.type == 0x01 && (res.sampler_mask >> index & 1)) {
                expected = res.samplers[index];
            } else if (slot.type == 0x02 && (res.cb_mask >> index & 1)) {
                expected = res.cbs[index];
            }
            if (!expected) {
                continue;
            }
            any = true;
            const u32 dwords = slot.type == 0x00 && res.texture_kind[index] == 2 && (slot.flags & 1) ? 8 : 4;
            for (u32 d = 0; d < dwords && slot.start + d < 16; ++d) {
                // The binder sets the memory type (cache policy) bits of V# and T#
                // (0xdde5d0, 0xe08d30): not compared.
                u32 mask = ~0u;
                if (slot.type == 0x00 && dwords == 8) {
                    mask = d == 1 ? ~0xc00000c0u : d == 3 ? ~0x04000000u : ~0u;
                } else if (slot.type != 0x01) {
                    mask = d == 1 ? ~0x0000f000u : d == 3 ? ~0x38000000u : ~0u;
                }
                if ((pgm.user_data[slot.start + d] & mask) != (expected[d] & mask)) {
                    ok = false;
                    if (detail.empty()) {
                        detail = fmt::format("{}: slot type {:#x} api {} s[{}]: NDGI {:#010x} PM4 {:#010x}", where,
                                             slot.type, slot.api_slot, slot.start + d, expected[d],
                                             pgm.user_data[slot.start + d]);
                    }
                }
            }
        }
        const char* model = res.block_set ? "resource block" : "API slots";
        parity_usage[fmt::format("{} {}:{}", name, model, types)]++;
        if (any) {
            ParityNote(fmt::format("{} slot descriptors", name), ok, [&] { return detail; });
        }
    };
    user_data("vs", job.vs, job.vs_res, regs.vs_program, false);
    user_data("ps", job.ps, job.ps_res, regs.ps_program, true);
    {
        std::scoped_lock lk{parity_mutex};
        for (const auto& [name, res] : {std::pair{"vs api", &job.vs_res}, std::pair{"ps api", &job.ps_res}}) {
            for (u32 i = 0; i < 16; ++i) {
                if (res->texture_kind[i] == 2) {
                    AmdGpu::Image img{};
                    std::memcpy(&img, res->textures[i], sizeof(img));
                    texture_reads[name][img.Address()] = 0;
                }
            }
        }
    }

    if (parity_matched % 1000 == 0) {
        std::scoped_lock lk{parity_mutex};
        PrintParity("progress");
    }
}

} // namespace Vulkan

namespace Vulkan {

void Rasterizer::NdgiParityDispatch(const void* packet, const AmdGpu::ComputeProgram& cs) {
    const u64 address = reinterpret_cast<u64>(packet);
    current_dispatch_valid = false;
    std::scoped_lock lk{parity_mutex};
    if (parity_dispatches.empty()) {
        return;
    }
    ++dispatch_packets;
    auto it = parity_dispatches.upper_bound(address);
    if (it == parity_dispatches.begin() || address - std::prev(it)->first >= 0x10000) {
        ++dispatch_unmatched;
        dispatch_unmatched_programs[cs.Address<u64>()]++;
        return;
    }
    --it;
    const ::NdgiParityDispatch rec = *it->second;
    parity_dispatches.erase(it);
    ++dispatch_matched;
    const auto note = [&](const std::string& name, bool ok, const std::function<std::string()>& detail) {
        auto& c = dispatch_checks[name];
        if (ok) {
            ++c.match;
            return;
        }
        ++c.mismatch;
        if (c.examples.size() < 3) {
            c.examples.push_back(detail());
        }
    };
    const std::string where = fmt::format("entry {:#x} caller {:#x} program {:#x}", rec.entry, rec.caller,
                                          cs.Address<u64>());
    const std::string kind = rec.entry == 0xb30340 ? "graphics-context" : "compute-context";
    dispatch_kinds[{rec.entry, cs.Address<u64>()}]++;
    note(kind + " dispatch dims",
         cs.dim_x == rec.dim[0] && cs.dim_y == rec.dim[1] && cs.dim_z == rec.dim[2], [&] {
             return fmt::format("{}: NDGI {}x{}x{} PM4 {}x{}x{}", where, rec.dim[0], rec.dim[1], rec.dim[2],
                                cs.dim_x, cs.dim_y, cs.dim_z);
         });
    if (rec.cs) {
        const auto* g = reinterpret_cast<const u8*>(rec.cs);
        const u64 pgm = (u64(Word(g + 8)) | u64(Word(g + 12) & 0xff) << 32) << 8;
        note("cs program", cs.Address<u64>() == pgm,
             [&] { return fmt::format("{}: NDGI {:#x}", where, pgm); });
        u32 settings[2];
        std::memcpy(settings, &cs.settings, sizeof(settings));
        note("cs rsrc1/rsrc2", settings[0] == Word(g + 16) && settings[1] == Word(g + 20), [&] {
            return fmt::format("{}: NDGI {:08x} {:08x} PM4 {:08x} {:08x}", where, Word(g + 16), Word(g + 20),
                               settings[0], settings[1]);
        });
        bool same = rec.srt_dwords && rec.srt_start + rec.srt_dwords <= 16;
        for (u32 i = 0; same && i < rec.srt_dwords; ++i) {
            same = cs.user_data[rec.srt_start + i] == rec.srt[i];
        }
        note("cs user SRT in user data", same, [&] {
            return fmt::format("{}: s[{}] {} dwords", where, rec.srt_start, rec.srt_dwords);
        });
    }
    current_dispatch = rec;
    current_dispatch_valid = true;
}

void Rasterizer::NdgiParityRegistry(const ComputePipeline* pipeline) {
    static const bool wanted = std::getenv("GOW3_NDGI_PARITY") != nullptr;
    if (!wanted) {
        return;
    }
    const bool recorded = std::exchange(current_dispatch_valid, false);
    std::scoped_lock lk{parity_mutex};
    if (!registry_open) {
        return;
    }
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    const u32 serial = registry_dispatches++;
    for (const auto& desc : info.buffers) {
        if (desc.IsSpecial() || !desc.is_written) {
            continue;
        }
        const AmdGpu::Buffer v = desc.GetSharp(info);
        const u64 size = v.GetSize();
        if (!v.base_address || !size) {
            continue;
        }
        // The V# inline in the SRT, or in a V# table an SRT pointer points at (skinning: 2 pointers).
        bool in_srt = false;
        for (u32 i = 0; recorded && i + 2 <= current_dispatch.srt_dwords && !in_srt; ++i) {
            const u64 word = current_dispatch.srt[i] | u64(current_dispatch.srt[i + 1]) << 32;
            in_srt = (word & 0xfffffffffffull) == v.base_address;
            if (!in_srt && (word >> 40) == 0 && word >= 0x100000000ull && (word & 3) == 0) {
                const auto* table = reinterpret_cast<const u32*>(word);
                for (u32 k = 0; k < 16 && !in_srt; k += 4) {
                    in_srt = (table[k] | u64(table[k + 1] & 0xfff) << 32) == v.base_address;
                }
            }
        }
        registry.push_back({v.base_address, v.base_address + size, info.pgm_hash, serial, recorded, in_srt});
    }
    for (const auto& desc : info.images) {
        if (desc.is_written) {
            image_writes[desc.GetSharp(info).Address()] = info.pgm_hash;
        }
    }
}

} // namespace Vulkan
