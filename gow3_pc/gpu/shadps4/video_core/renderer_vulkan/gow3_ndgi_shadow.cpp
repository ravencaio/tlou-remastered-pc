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

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "gow3_ndgi_shadow.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace {

std::mutex jobs_mutex;
std::deque<std::unique_ptr<NdgiShadowJob>> jobs;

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

bool DecodePixel(vk::Format format, const u8* p, float rgb[3]) {
    u32 v;
    std::memcpy(&v, p, 4);
    switch (format) {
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
            DecodePixel(format, data + (size_t(y) * w + x) * 4, rgb);
            for (u32 c = 0; c < 3; ++c) {
                const float v = std::pow(std::clamp(rgb[c] * scale, 0.0f, 1.0f), 1.0f / 2.2f);
                row[x * 3 + c] = u8(v * 255.0f + 0.5f);
            }
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

} // namespace

extern "C" void gow3_ndgi_shadow_submit(const NdgiShadowJob* job) {
    auto copy = std::make_unique<NdgiShadowJob>(*job);
    std::scoped_lock lk{jobs_mutex};
    jobs.push_back(std::move(copy));
    while (jobs.size() > 4) {
        jobs.pop_front();
    }
}

namespace Vulkan {

void Rasterizer::NdgiShadowDraw(u64 ps_hash) {
    const u64 target = TargetHash();
    if (!target || u32(ps_hash) != u32(target)) {
        return;
    }
    std::unique_ptr<NdgiShadowJob> job_ptr;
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
    if (!job.vs.code || !job.ps.code || job.rt_count == 0) {
        return fail("no shaders or no render target in the record");
    }
    const vk::Device device = instance.GetDevice();
    const auto& profile = pipeline_cache.GetProfile();

    // 1. Stages: user data from the input usage slots, translation, flattened user data.
    struct Built {
        StageView view;
        UserData ud, tags;
        std::unique_ptr<Shader::Info> info;
        Shader::RuntimeInfo runtime{};
        std::vector<u32> spv;
        std::optional<Shader::Gcn::FetchShaderData> fetch;
        std::vector<u32> tag_flat; // flattened user data of the tagged registers
    };
    std::array<Built, 2> st{Built{MakeStage(job.vs, job.vs_res, false)}, Built{MakeStage(job.ps, job.ps_res, true)}};
    Shader::Pools pools;
    Shader::Backend::Bindings binding{};
    for (u32 s = 0; s < 2; ++s) {
        auto& b = st[s];
        const bool pixel = s == 1;
        BuildUserData(b.view, job, b.ud, false);
        BuildUserData(b.view, job, b.tags, true);
        if (!b.ud.error.empty()) {
            return fail(fmt::format("{}: {}", pixel ? "PS" : "VS", b.ud.error));
        }
        AmdGpu::ShaderProgram program{};
        std::memcpy(&program, b.view.shader->gnmx + 8, 16); // PGM_LO/HI, RSRC1/RSRC2
        const auto* code = reinterpret_cast<const u32*>(b.view.shader->code);
        const u32 words = CodeWords(code);
        if (!words) {
            return fail("no binary info after the shader code");
        }
        const Shader::ShaderParams params{
            .user_data = std::span<const u32, 16>{b.ud.ud},
            .code = std::span<const u32>{code, words},
            .hash = b.view.shader->hash,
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
        const u8* g = b.view.shader->gnmx;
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
            const u8* inputs = g + 0x3c + b.view.slots.size() * 4;
            for (u32 i = 0; i < rt.hw.fs.num_inputs && i < 32; ++i) {
                u32 sem;
                std::memcpy(&sem, inputs + i * 4, 4);
                auto& in = rt.hw.fs.inputs[i];
                in.is_flat = (sem >> 10) & 1;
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
        const auto program_ir = Shader::TranslateProgram(params.code, pools, *b.info, rt, profile);
        b.spv = Shader::Backend::SPIRV::EmitSPIRV(profile, rt, program_ir, binding);
        // The flattened user data once with tags (the API slot map), then for real.
        b.info->user_data = std::span<const u32>{b.tags.ud};
        b.info->RefreshFlatBuf();
        b.tag_flat = b.info->flattened_ud_buf;
        b.info->user_data = std::span<const u32>{b.ud.ud};
        b.info->RefreshFlatBuf();
        if (!pixel) {
            b.fetch = Shader::Gcn::ParseFetchShader(*b.info);
        }
    }

    // 2. Resource -> API slot, from the tagged user data (flattened by the same SRT walker).
    struct Resolved {
        const UsageSlot* slot{};
        bool immediate{};
    };
    const auto resolve = [&](Built& b, const auto& fetch) -> Resolved {
        if (!(fetch.load_mask & 1)) {
            return {nullptr, true};
        }
        const u32 loc = fetch.offsets[0];
        if (loc >= b.tag_flat.size()) {
            return {};
        }
        const u32 v = b.tag_flat[loc];
        if ((v >> 24) != 0xA5) {
            return {};
        }
        return {SlotOfRegister(b.view, v & 0xffff), false};
    };

    // 3. Descriptor set layout and writes in the translator's binding order (per stage:
    // buffers, images, samplers), every resource from its API slot.
    std::vector<vk::DescriptorSetLayoutBinding> layout_bindings;
    std::vector<std::unique_ptr<HostBuffer>> buffers;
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
    Shader::PushData push{};
    std::string mapping;
    u32 next = 0;
    u32 buffer_index = 0; // the translator's buffer numbering (buffer offsets in the push data)
    std::vector<VideoCore::ImageId> sampled;
    for (u32 s = 0; s < 2; ++s) {
        auto& b = st[s];
        const auto stage_bit = s == 0 ? vk::ShaderStageFlagBits::eVertex : vk::ShaderStageFlagBits::eFragment;
        const char* sname = s == 0 ? "vs" : "ps";
        for (u32 i = 0; i < b.info->buffers.size(); ++i) {
            const auto& desc = b.info->buffers[i];
            const auto type = BufferDescriptorType(desc);
            const u8* data = nullptr;
            u32 bytes = 0;
            const VideoCore::Buffer* gpu_buffer = nullptr; // GPU-resident contents (buffer cache)
            u64 gpu_offset = 0;
            if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                data = reinterpret_cast<const u8*>(b.info->flattened_ud_buf.data());
                bytes = u32(b.info->flattened_ud_buf.size() * 4);
                mapping += fmt::format(" {}:buffer{}=flat user data", sname, i);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // User clip planes: none enabled here (the lowering reads nothing then).
                static const std::array<u32, 24> no_planes{};
                data = reinterpret_cast<const u8*>(no_planes.data());
                bytes = sizeof(no_planes);
                mapping += fmt::format(" {}:buffer{}=clip planes (none)", sname, i);
            } else if (desc.IsSpecial()) {
                return fail(fmt::format("{} buffer {}: special type {} not handled", sname, i,
                                        u32(desc.buffer_type)));
            } else {
                const auto r = resolve(b, desc.sharp_fetch);
                if (!r.slot) {
                    return fail(fmt::format("{} buffer {}: no API slot found", sname, i));
                }
                const NdgiShadowBuffer* src = r.slot->type == 0x02
                                                  ? &b.view.res->cbs[r.slot->api_slot % 16]
                                                  : &b.view.res->texture_buffers[r.slot->api_slot % 16];
                data = src->data;
                bytes = src->bytes;
                // Resource buffers may be written by the GPU (exposure, histograms): the guest
                // memory copy is stale for those, the renderer's buffer cache holds them.
                if (r.slot->type == 0x00) {
                    AmdGpu::Buffer vsharp;
                    std::memcpy(&vsharp, src->words, 16);
                    const u32 size = u32(std::max<u64>(vsharp.GetSize(), 4));
                    std::tie(gpu_buffer, gpu_offset) = buffer_cache.ObtainBuffer(vsharp.base_address, size, false);
                    bytes = size;
                }
                // Check: the descriptor the slot gave = the one the PM4-style fetch reads.
                const auto sharp = desc.GetSharp(*b.info);
                if (std::memcmp(&sharp, src->words, 16) != 0) {
                    mapping += "(V# differs!)";
                }
                mapping += fmt::format(" {}:buffer{}={} api{}", sname, i,
                                       r.slot->type == 0x02 ? "cb" : "resource", r.slot->api_slot);
            }
            if (gpu_buffer) {
                const u64 align = type == vk::DescriptorType::eUniformBuffer ? instance.UniformMinAlignment()
                                                                              : instance.StorageMinAlignment();
                const u64 aligned = gpu_offset & ~(align - 1);
                buffer_infos.push_back({gpu_buffer->Handle(), aligned, bytes + (gpu_offset - aligned)});
                push.AddOffset(buffer_index++, u32(gpu_offset - aligned));
                mapping += fmt::format("(GPU buffer, {} B)", bytes);
                layout_bindings.push_back({.binding = next, .descriptorType = type, .descriptorCount = 1, .stageFlags = stage_bit});
                writes.push_back({next++, type, u32(buffer_infos.size() - 1), false});
                continue;
            }
            mapping += fmt::format("({} B{})", bytes, bytes >= 16 ? fmt::format(" {:.3g} {:.3g} {:.3g} {:.3g}",
                                   reinterpret_cast<const float*>(data)[0], reinterpret_cast<const float*>(data)[1],
                                   reinterpret_cast<const float*>(data)[2], reinterpret_cast<const float*>(data)[3]) : "");
            auto hb = MakeHostBuffer(instance, (bytes + 255) & ~255u,
                                     vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer);
            std::memcpy(hb->data, data, bytes);
            buffer_infos.push_back({hb->buffer, 0, hb->size});
            buffers.push_back(std::move(hb));
            push.AddOffset(buffer_index++, 0);
            layout_bindings.push_back({.binding = next, .descriptorType = type, .descriptorCount = 1, .stageFlags = stage_bit});
            writes.push_back({next++, type, u32(buffer_infos.size() - 1), false});
        }
        for (u32 i = 0; i < b.info->images.size(); ++i) {
            const auto& desc = b.info->images[i];
            const auto r = resolve(b, desc.sharp_fetch);
            if (!r.slot || r.slot->type != 0x00 || b.view.res->texture_kind[r.slot->api_slot % 16] != 2) {
                return fail(fmt::format("{} image {}: no texture API slot found", sname, i));
            }
            AmdGpu::Image tsharp;
            std::memcpy(&tsharp, b.view.res->textures[r.slot->api_slot % 16], sizeof(tsharp));
            const auto check = desc.GetSharp(*b.info);
            if (std::memcmp(&check, &tsharp, sizeof(tsharp)) != 0) {
                mapping += "(T# differs!)";
            }
            mapping += fmt::format(" {}:image{}=texture api{} {:#x}", sname, i, r.slot->api_slot, tsharp.Address());
            VideoCore::TextureCache::ImageDesc image_desc(tsharp, desc);
            const auto id = texture_cache.FindImage(image_desc);
            auto& image = texture_cache.GetImage(id);
            auto& view = texture_cache.FindTexture(id, image_desc);
            runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead,
                            image_desc.view_info.range);
            sampled.push_back(id);
            image_infos.push_back({VK_NULL_HANDLE, *view.image_view, vk::ImageLayout::eShaderReadOnlyOptimal});
            layout_bindings.push_back({.binding = next, .descriptorType = vk::DescriptorType::eSampledImage,
                                       .descriptorCount = 1, .stageFlags = stage_bit});
            writes.push_back({next++, vk::DescriptorType::eSampledImage, u32(image_infos.size() - 1), true});
        }
        for (u32 i = 0; i < b.info->samplers.size(); ++i) {
            const auto& desc = b.info->samplers[i];
            const auto r = resolve(b, desc.sharp_fetch);
            AmdGpu::Sampler ssharp = desc.GetSharp(*b.info);
            if (r.immediate) {
                mapping += fmt::format(" {}:sampler{}=literal", sname, i);
            } else if (!r.slot || r.slot->type != 0x01) {
                return fail(fmt::format("{} sampler {}: no sampler API slot found", sname, i));
            } else {
                AmdGpu::Sampler from_slot;
                std::memcpy(&from_slot, b.view.res->samplers[r.slot->api_slot % 16], sizeof(from_slot));
                if (desc.post_op == Shader::SharpFetchPostOp::None) {
                    if (std::memcmp(&from_slot, &ssharp, sizeof(ssharp)) != 0) {
                        mapping += "(S# differs!)";
                    }
                    ssharp = from_slot;
                }
                mapping += fmt::format(" {}:sampler{}=sampler api{}", sname, i, r.slot->api_slot);
            }
            const auto sampler = texture_cache.GetSampler(ssharp, AmdGpu::BorderColorBuffer{}, desc.is_depth);
            image_infos.push_back({sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral});
            layout_bindings.push_back({.binding = next, .descriptorType = vk::DescriptorType::eSampler,
                                       .descriptorCount = 1, .stageFlags = stage_bit});
            writes.push_back({next++, vk::DescriptorType::eSampler, u32(image_infos.size() - 1), true});
        }
    }
    // User data registers the shaders read directly (push constants, in stage order).
    {
        Shader::Backend::Bindings ud_binding{};
        st[0].info->PushUd(ud_binding, push);
        st[1].info->PushUd(ud_binding, push);
    }

    // 4. Render target: the original (for the comparison) and the shadow one of its format.
    AmdGpu::ColorBuffer col{};
    std::memcpy(&col, job.rt[0], sizeof(col));
    const AmdGpu::CbDbExtent hint{.width = u16(job.rt[0][15] & 0xffff), .height = u16(job.rt[0][15] >> 16)};
    VideoCore::TextureCache::ImageDesc rt_desc(col, hint);
    const auto original_id = texture_cache.FindImage(rt_desc);
    auto& original = texture_cache.GetImage(original_id);
    const vk::Format format = original.info.pixel_format;
    const u32 width = original.info.size.width, height = original.info.size.height;
    runtime.Transit(&original, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eTransferRead);
    const vk::Image original_image = original.GetImage();
    report += fmt::format(" rt {:#x} {}x{} {}", col.Address(), width, height, vk::to_string(format));
    scheduler.EndRendering();
    scheduler.Finish(); // inputs, the original draw and the transitions are done

    // 5. Pipeline objects (kept for the job only).
    vk::DescriptorSetLayout set_layout =
        device.createDescriptorSetLayout({.bindingCount = u32(layout_bindings.size()),
                                          .pBindings = layout_bindings.data()})
            .value;
    const vk::PushConstantRange push_range{.stageFlags = vk::ShaderStageFlagBits::eVertex |
                                                         vk::ShaderStageFlagBits::eFragment,
                                           .offset = 0,
                                           .size = sizeof(Shader::PushData)};
    vk::PipelineLayout layout = device
                                    .createPipelineLayout({.setLayoutCount = 1,
                                                           .pSetLayouts = &set_layout,
                                                           .pushConstantRangeCount = 1,
                                                           .pPushConstantRanges = &push_range})
                                    .value;
    const vk::ShaderModule vs_module = CompileSPV(st[0].spv, device);
    const vk::ShaderModule ps_module = CompileSPV(st[1].spv, device);
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = vs_module, .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = ps_module, .pName = "main"},
    };
    // Vertex input: every fetch shader attribute from the V# of its vertex buffer table slot.
    std::vector<vk::VertexInputAttributeDescription> attributes;
    std::vector<vk::VertexInputBindingDescription> vbindings;
    std::vector<vk::DeviceSize> voffsets;
    if (st[0].fetch) {
        for (const auto& attrib : st[0].fetch->attributes) {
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
            attributes.push_back({.location = attrib.semantic, .binding = attrib.semantic,
                                  .format = LiverpoolToVK::SurfaceFormat(vsharp.GetDataFmt(), vsharp.GetNumberFmt()),
                                  .offset = 0});
            vbindings.push_back({.binding = attrib.semantic, .stride = vsharp.GetStride(),
                                 .inputRate = vk::VertexInputRate::eVertex});
            voffsets.push_back(vsharp.base_address - job.vertex_base);
            mapping += fmt::format(" attr{}=element slot {} +{} {} stride {}", attrib.semantic, table_slot,
                                   voffsets.back(), vk::to_string(attributes.back().format), vbindings.back().stride);
        }
    }
    const vk::PipelineVertexInputStateCreateInfo vertex_input{
        .vertexBindingDescriptionCount = u32(vbindings.size()), .pVertexBindingDescriptions = vbindings.data(),
        .vertexAttributeDescriptionCount = u32(attributes.size()), .pVertexAttributeDescriptions = attributes.data()};
    // Gnm primitive types: 4 triangle list, 6 triangle strip; a quad list (0x13) becomes a list.
    std::vector<u32> indices;
    for (u32 i = 0; i < job.index_count; ++i) {
        const u32 at = job.first_index + i;
        u32 v = 0;
        if (job.index_size == 2) {
            u16 v16;
            std::memcpy(&v16, job.indices + at * 2, 2);
            v = v16;
        } else if (job.index_size == 4) {
            std::memcpy(&v, job.indices + at * 4, 4);
        } else {
            v = at;
        }
        indices.push_back(v);
    }
    vk::PrimitiveTopology topology;
    if (job.primitive_type == 0x13) { // quad list: 0 1 2 3 -> 0 1 2, 0 2 3
        std::vector<u32> tris;
        for (size_t q = 0; q + 3 < indices.size(); q += 4) {
            tris.insert(tris.end(), {indices[q], indices[q + 1], indices[q + 2], indices[q], indices[q + 2], indices[q + 3]});
        }
        indices = std::move(tris);
        topology = vk::PrimitiveTopology::eTriangleList;
    } else {
        topology = LiverpoolToVK::PrimitiveType(AmdGpu::PrimitiveType(job.primitive_type));
    }
    report += fmt::format(" primitive {:#x} indices {} vertices ({} B):", job.primitive_type, job.index_count,
                          job.vertex_bytes);
    for (u32 i = 0; i < job.vertex_bytes / 4 && i < 20; ++i) {
        float f;
        std::memcpy(&f, job.vertex_data + i * 4, 4);
        report += fmt::format(" {:.3g}", f);
    }
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{.topology = topology};
    const vk::PipelineViewportStateCreateInfo viewport_state{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = vk::PolygonMode::eFill,
                                                          .cullMode = vk::CullModeFlagBits::eNone,
                                                          .frontFace = vk::FrontFace::eClockwise,
                                                          .lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineDepthStencilStateCreateInfo depth_state{};
    // Blend state object: per target a CB_BLEND_CONTROL word and a mask; bit 30 enables blending.
    if (job.blend[0] & (1u << 30)) {
        report += " (blending on: drawn without it)";
    }
    const u32 cb_shader_mask = [&] {
        u32 v;
        std::memcpy(&v, job.ps.gnmx + 0x34, 4);
        return v;
    }();
    const vk::PipelineColorBlendAttachmentState blend_attachment{
        .blendEnable = false, .colorWriteMask = vk::ColorComponentFlags(cb_shader_mask & 0xf)};
    const vk::PipelineColorBlendStateCreateInfo blend_state{.attachmentCount = 1, .pAttachments = &blend_attachment};
    const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamic{.dynamicStateCount = u32(dynamic_states.size()),
                                                     .pDynamicStates = dynamic_states.data()};
    const vk::PipelineRenderingCreateInfo rendering_info{.colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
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
                                                     .layout = layout};
    const auto [pipe_result, pipeline] = device.createGraphicsPipeline({}, pipeline_ci);
    if (pipe_result != vk::Result::eSuccess) {
        return fail("pipeline creation failed: " + vk::to_string(pipe_result));
    }

    // Descriptor set from a pool of its own.
    std::array<vk::DescriptorPoolSize, 4> pool_sizes{{{vk::DescriptorType::eUniformBuffer, 32},
                                                      {vk::DescriptorType::eStorageBuffer, 32},
                                                      {vk::DescriptorType::eSampledImage, 32},
                                                      {vk::DescriptorType::eSampler, 32}}};
    vk::DescriptorPool pool = device
                                  .createDescriptorPool({.maxSets = 1, .poolSizeCount = u32(pool_sizes.size()),
                                                         .pPoolSizes = pool_sizes.data()})
                                  .value;
    vk::DescriptorSet set = device.allocateDescriptorSets({.descriptorPool = pool, .descriptorSetCount = 1,
                                                           .pSetLayouts = &set_layout})
                                .value[0];
    std::vector<vk::WriteDescriptorSet> set_writes;
    for (const auto& w : writes) {
        set_writes.push_back({.dstSet = set, .dstBinding = w.binding, .descriptorCount = 1, .descriptorType = w.type,
                              .pImageInfo = w.image ? &image_infos[w.info_index] : nullptr,
                              .pBufferInfo = w.image ? nullptr : &buffer_infos[w.info_index]});
    }
    device.updateDescriptorSets(set_writes, {});

    // Geometry and push data.
    auto vertex_buffer = MakeHostBuffer(instance, job.vertex_bytes, vk::BufferUsageFlagBits::eVertexBuffer);
    std::memcpy(vertex_buffer->data, job.vertex_data, job.vertex_bytes);
    auto index_buffer = MakeHostBuffer(instance, indices.size() * 4, vk::BufferUsageFlagBits::eIndexBuffer);
    std::memcpy(index_buffer->data, indices.data(), indices.size() * 4);
    const float sx = job.viewport[0], sy = job.viewport[1], ox = job.viewport[3], oy = job.viewport[4];
    push.xoffset = ox, push.yoffset = oy, push.xscale = sx, push.yscale = sy;
    // The renderer may run at another size than the guest's (render scale): scale the viewport.
    const float rx = hint.width ? float(width) / hint.width : 1.0f;
    const float ry = hint.height ? float(height) / hint.height : 1.0f;
    const vk::Viewport viewport{(ox - sx) * rx, (oy - sy) * ry, sx * 2.0f * rx, sy * 2.0f * ry, 0.0f, 1.0f};
    const vk::Rect2D scissor{{0, 0}, {width, height}};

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

    // 6. Record and submit on a command buffer of its own.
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
    cmd.beginRendering({.renderArea = scissor, .layerCount = 1, .colorAttachmentCount = 1,
                        .pColorAttachments = &color_attachment});
    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0, set, {});
    cmd.pushConstants(layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0,
                      sizeof(push), &push);
    for (u32 i = 0; i < vbindings.size(); ++i) {
        cmd.bindVertexBuffers(vbindings[i].binding, vertex_buffer->buffer, voffsets[i]);
    }
    cmd.bindIndexBuffer(index_buffer->buffer, 0, vk::IndexType::eUint32);
    cmd.setViewport(0, viewport);
    cmd.setScissor(0, scissor);
    cmd.drawIndexed(u32(indices.size()), 1, 0, 0, 0);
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

    // 7. Compare and write both images.
    double sum = 0, worst = 0;
    u64 differing = 0, decoded = 0;
    float peak = 0;
    for (u64 p = 0; p < u64(width) * height; ++p) {
        float a[3], o[3];
        if (!DecodePixel(format, readback_shadow->data + p * 4, a) ||
            !DecodePixel(format, readback_original->data + p * 4, o)) {
            break;
        }
        ++decoded;
        double d = 0;
        for (u32 c = 0; c < 3; ++c) {
            d = std::max<double>(d, std::fabs(a[c] - o[c]));
            peak = std::max(peak, o[c]);
        }
        sum += d;
        worst = std::max(worst, d);
        differing += d > 1e-3;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    if (decoded) {
        report += fmt::format("; compared {} pixels: mean |diff| {:.6f}, max {:.6f}, {:.3f}% over 0.001 (peak {:.3f}); {:.1f} ms",
                              decoded, sum / decoded, worst, 100.0 * differing / decoded, peak, ms);
    } else {
        report += fmt::format("; format {} not compared; {:.1f} ms", vk::to_string(format), ms);
    }
    std::printf("%s\n  resources:%s\n", report.c_str(), mapping.c_str());
    std::fflush(stdout);
    const char* dir = std::getenv("GOW3_NDGI_SHADOW_DIR");
    if (dir && *dir && decoded) {
        const float scale = peak > 1.0f ? 1.0f / peak : 1.0f;
        WritePpm(fmt::format("{}/ndgi-shadow-{}.ppm", dir, job.sequence), format, readback_shadow->data, width, height, scale);
        WritePpm(fmt::format("{}/ndgi-original-{}.ppm", dir, job.sequence), format, readback_original->data, width, height, scale);
    }

    device.destroyFence(fence);
    device.destroyCommandPool(cmd_pool);
    device.destroyImageView(shadow_view);
    device.destroyImage(shadow);
    device.freeMemory(shadow_memory);
    device.destroyDescriptorPool(pool);
    device.destroyPipeline(pipeline);
    device.destroyShaderModule(vs_module);
    device.destroyShaderModule(ps_module);
    device.destroyPipelineLayout(layout);
    device.destroyDescriptorSetLayout(set_layout);
    (void)sampled;
}

} // namespace Vulkan
