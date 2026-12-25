// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>
#include <span>
#include "common/types.h"
#include "shader_recompiler/frontend/tessellation.h"
#include "video_core/amdgpu/pixel_format.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/amdgpu/regs_vertex.h"

namespace Shader {

enum class HwStage : u32 {
    Fragment,
    Vertex,
    Geometry,
    Export,
    Hull,
    Local,
    Compute,
};

// Vertex intentionally comes after TCS/TES due to order of compilation
enum class SwStage : u32 {
    Fragment,
    TessellationControl,
    TessellationEval,
    Vertex,
    Geometry,
    Compute,
    NumLogicalStages
};

constexpr u32 MaxStageTypes = static_cast<u32>(SwStage::NumLogicalStages);
constexpr auto MaxEmulatedClipDistances = 4u;

constexpr HwStage StageFromIndex(size_t index) noexcept {
    return static_cast<HwStage>(index);
}

enum class Output : u8 {
    None,
    PointSize,
    EdgeFlag,
    KillFlag,
    GsCutFlag,
    RenderTargetIndex,
    ViewportIndex,
    CullDist0,
    CullDist1,
    CullDist2,
    CullDist3,
    CullDist4,
    CullDist5,
    CullDist6,
    CullDist7,
    ClipDist0,
    ClipDist1,
    ClipDist2,
    ClipDist3,
    ClipDist4,
    ClipDist5,
    ClipDist6,
    ClipDist7,
};
using OutputMap = std::array<Output, 4>;

struct SwVertexRuntimeInfo {
    u32 step_rate_0;
    u32 step_rate_1;
    u16 vertex_sgpr_offset{};
    u16 instance_sgpr_offset{};
    bool tess_emulated_primitive{};

    bool operator==(const SwVertexRuntimeInfo& other) const noexcept = default;
};

/// gow3: object motion vectors for temporal upscaling. G-buffer vertex shaders store their
/// clip-space positions per referenced vertex and read the previous frame's; the
/// fragment shader writes the screen-space difference to an extra color attachment.
struct MotionVectors {
    static constexpr u32 CurrentLocation = 30;  ///< varying: current clip position
    static constexpr u32 PreviousLocation = 31; ///< varying: previous clip position, z = valid
    static constexpr u32 Output = 7;            ///< color attachment index
    /// Per-draw parameters (u32x4: store base, load base, vertices per instance, flags) and
    /// the position array (vec4 per vertex; element 0 is scratch), fixed for the session.
    static inline u64 params_address = 0;
    static inline u64 positions_address = 0;
    static constexpr u32 FlagStore = 1;
    static constexpr u32 FlagLoad = 2;
    /// gow3: the velocity pass camera: object motion for the G-buffer passes (one
    /// target, the scene depth, stencil writes), for the draws whose vertices the GPU wrote
    /// (skinned characters), instead of the 5-target G-buffer and bone palettes of the first
    /// games.
    static inline bool stencil_gate = false;
};

struct HwLocalRuntimeInfo {
    u32 ls_stride;

    bool operator==(const HwLocalRuntimeInfo& other) const noexcept = default;
};

struct HwExportRuntimeInfo {
    u32 vertex_data_size;

    bool operator==(const HwExportRuntimeInfo& other) const noexcept = default;
};

struct HwVertexRuntimeInfo {
    u32 num_outputs;
    std::array<OutputMap, 3> outputs;
    bool emulate_depth_negative_one_to_one{};
    bool clip_disable{};
    u32 user_clip_plane_mask{};
    /// gow3: object motion vectors (G-buffer draws), see MotionVectors below.
    bool motion_vectors{};

    bool operator==(const HwVertexRuntimeInfo& other) const noexcept = default;
};

struct SwTessControlRuntimeInfo {
    u32 hs_output_cp_stride;
    u32 num_input_control_points;
    u32 num_threads;
    AmdGpu::TessellationType tess_type;
    bool offchip_lds_enable;
    u32 ls_stride;
    u32 hs_output_base;

    bool operator==(const SwTessControlRuntimeInfo&) const = default;

    // It might be possible for a non-passthrough TCS to have these conditions, in some dumb
    // situation. In that case, it should be fine to assume passthrough and declare some extra
    // output control points and attributes that shouldnt be read by the TES anyways
    bool IsPassthrough() const {
        return hs_output_base == 0 && ls_stride == hs_output_cp_stride && num_threads == 1;
    };

    // regs.ls_hs_config.hs_output_control_points contains the number of threads, which
    // isn't exactly the number of output control points.
    // For passthrough shaders, the register field is set to 1, so use the number of
    // input control points
    u32 NumOutputControlPoints() const {
        return IsPassthrough() ? num_input_control_points : num_threads;
    }
};

struct SwTessEvalRuntimeInfo {
    u32 hs_output_cp_stride;
    AmdGpu::TessellationType tess_type;
    AmdGpu::TessellationTopology tess_topology;
    AmdGpu::TessellationPartitioning tess_partitioning;

    bool operator==(const SwTessEvalRuntimeInfo&) const noexcept = default;
};

static constexpr auto GsMaxOutputStreams = 4u;
using GsOutputPrimTypes = std::array<AmdGpu::GsOutputPrimitiveType, GsMaxOutputStreams>;
struct HwGeometryRuntimeInfo {
    u32 num_outputs;
    std::array<OutputMap, 3> outputs;
    u32 num_invocations{};
    u32 output_vertices{};
    u32 in_vertex_data_size{};
    u32 out_vertex_data_size{};
    AmdGpu::PrimitiveType in_primitive;
    GsOutputPrimTypes out_primitive;
    AmdGpu::GsScenario mode;
    std::span<const u32> vs_copy;
    u64 vs_copy_hash;

    bool operator==(const HwGeometryRuntimeInfo& other) const {
        return num_outputs == other.num_outputs && outputs == other.outputs && num_invocations &&
               other.num_invocations && output_vertices == other.output_vertices &&
               in_primitive == other.in_primitive &&
               std::ranges::equal(out_primitive, other.out_primitive) &&
               vs_copy_hash == other.vs_copy_hash;
    }
};

enum class MrtSwizzle : u8 {
    Identity = 0,
    Alt = 1,
    Reverse = 2,
    ReverseAlt = 3,
};
static constexpr u32 MaxColorBuffers = 8;

struct PsColorBuffer {
    AmdGpu::DataFormat data_format : 6;
    AmdGpu::NumberFormat num_format : 4;
    AmdGpu::NumberConversion num_conversion : 3;
    AmdGpu::ShaderExportFormat export_format : 4;
    // GCN applies blend factors to min/max ops while Vulkan ignores them. For the self-scaled
    // pattern min/max(src*src, dst*dst) the shader squares its color output instead, keeping
    // the attachment in the squared domain end to end.
    u32 blend_self_scale : 1; ///< gow3: unused, kept so cached shader keys stay valid
    AmdGpu::CompMapping swizzle;

    bool operator==(const PsColorBuffer& other) const = default;
};

struct HwFragmentRuntimeInfo {
    struct PsInput {
        u8 param_index;
        bool is_default;
        bool is_flat;
        u8 default_value;

        bool IsDefault() const {
            return is_default && !is_flat;
        }

        bool IsPassthrough() const {
            return is_default && is_flat;
        }

        bool operator==(const PsInput&) const noexcept = default;
    };
    AmdGpu::PsInput en_flags;
    AmdGpu::PsInput addr_flags;
    u32 num_inputs;
    std::array<PsInput, 32> inputs;
    std::array<PsColorBuffer, MaxColorBuffers> color_buffers;
    AmdGpu::ShaderExportFormat z_export_format;
    u8 num_samples{1};
    u8 mrtz_mask{};
    bool front_face_all_bits{false};
    bool dual_source_blending{false};
    bool clip_distance_emulation{false};
    /// gow3: writes the object motion vector to MotionVectors::Output.
    bool motion_vectors{false};

    bool operator==(const HwFragmentRuntimeInfo& other) const noexcept {
        return std::ranges::equal(color_buffers, other.color_buffers) &&
               en_flags == other.en_flags && addr_flags == other.addr_flags &&
               num_inputs == other.num_inputs && z_export_format == other.z_export_format &&
               num_samples == other.num_samples && mrtz_mask == other.mrtz_mask &&
               front_face_all_bits == other.front_face_all_bits &&
               dual_source_blending == other.dual_source_blending &&
               clip_distance_emulation == other.clip_distance_emulation &&
               motion_vectors == other.motion_vectors &&
               std::ranges::equal(inputs.begin(), inputs.begin() + num_inputs, other.inputs.begin(),
                                  other.inputs.begin() + num_inputs);
    }
};

struct HwComputeRuntimeInfo {
    u32 shared_memory_size;
    std::array<u32, 3> workgroup_size;
    std::array<bool, 3> tgid_enable;
    /// gow3 10 Nov 2026 (WorkgroupSplit): dispatched indirectly (the workgroup count is in GPU
    /// memory, so it cannot be multiplied). Set only for dispatches WorkgroupSplit would split,
    /// so other shaders keep their cached permutations. It takes what was padding: caches hold
    /// RuntimeInfo raw, zeroed by Initialize, so older entries read it as false (direct).
    bool indirect;

    bool operator==(const HwComputeRuntimeInfo& other) const noexcept {
        return workgroup_size == other.workgroup_size && tgid_enable == other.tgid_enable &&
               indirect == other.indirect &&
               (!LdsSizeKey() || shared_memory_size == other.shared_memory_size);
    }

    /// gow3 10 Nov 2026 (from BilalReloaded's port 0.8.4; GOW3_LDS_SIZE_KEY=0: off): the shared
    /// memory size is part of a compute permutation's key. It sizes the shader's shared array and
    /// bounds its accesses (SharedMemoryBoundsPass), and one shader is dispatched with several
    /// sizes (The Last of Us' e44070db was compiled for 12288, 47752 and 2048 bytes, whichever
    /// came first): without it a permutation built for one size served the others.
    static bool LdsSizeKey() {
        static const bool value = [] {
            const char* env = std::getenv("GOW3_LDS_SIZE_KEY");
            return !(env && env[0] == '0');
        }();
        return value;
    }
};
static_assert(sizeof(HwComputeRuntimeInfo) == 20, "the shader cache holds RuntimeInfo raw");

/// gow3 10 Nov 2026 (from SuperMedo 031baf5 / BilalReloaded 0.8.3): on NVIDIA a 1024-thread
/// workgroup compiled to 64 registers per thread needs a whole SM's register file (65536), and
/// the scheduler intermittently rejects it under load ("Graphics Exception:
/// SKEDCHECK19_CTA_REGISTER_CONSUMPTION failed", Xid 13, then "Device lost during submit"); the
/// Uncharted ports lost the device that way in Naughty Dog's 1024-thread skinning shaders. A
/// workgroup of more than 256 threads of a shader that shares nothing between its threads (no
/// LDS, no workgroup barriers, no workgroup index: Info::cs_split_eligible) runs as smaller
/// workgroups instead, with that many times the workgroups; the shader rebuilds the guest IDs.
/// The host workgroups hold 64 threads (one PS4 wave; at most a quarter of the register file,
/// where 256 threads at 255 registers could still take all of it); GOW3_WORKGROUP_SPLIT_SIZE (32
/// to 256) sets another size. Set by the pipeline cache: on for NVIDIA's driver;
/// GOW3_WORKGROUP_SPLIT=0: off, =1: on for every driver. The Last of Us' device loss on a GTX
/// 1050 Ti had another cause, its cloth solver (SkipPascalCloth512, vk_rasterizer.cpp).
inline bool& WorkgroupSplitOn() {
    static bool on = false;
    return on;
}
inline u32& WorkgroupSplitHostSize() {
    static u32 size = 64;
    return size;
}
/// gow3 23 Nov 2026 (default since 5 Dec 2026, GOW3_FLATBUF_UBO=0 off; particles, water and the
/// main menu in The Last of Us): the shader's
/// flattened user data (srt_flatbuf, the PS4's scalar constant reads) as a uniform buffer rather
/// than a storage buffer. A particle pixel shader reads it ~64 times a pixel at constant offsets;
/// the PS4 reads them once a wave into scalar registers, a storage buffer once a pixel through
/// the L1 cache, a uniform buffer through the constant cache. Set by the pipeline cache (needs
/// uniformBufferStandardLayout for the 4-byte array stride and a uniform range of at least
/// FlatbufUniformBytes); binaries get their own cache name.
inline bool& FlatbufUniform() {
    static bool on = false;
    return on;
}
/// gow3 24 Dec 2026 (native renderer plan, S2; experiment since 6 Dec; GOW3_CONST_UBO=0: off): the
/// game's own constant buffers as uniform blocks too, where FlatbufUniform is on: guest buffers a
/// shader reads with scalar constant loads (s_buffer_load), and in those the reads by index as
/// well (a shader that indexes a constant array). Their data always starts at the descriptor's
/// offset (Rasterizer::BindBuffers sees to it), so a constant read has a constant address, as in
/// a PC shader. A PS4 constant buffer holds at most 64 KiB, as a uniform block does; a larger one
/// is reported when it is bound: reads past that return 0.
inline bool& ConstBufferUniform() {
    static bool on = false;
    return on;
}
/// NVIDIA's cards bind 15 uniform buffers a shader stage: the flat buffer and this many of the
/// game's. A shader that reads more (none seen) keeps the others in storage buffers.
inline constexpr u32 MaxConstBuffers = 14;
/// gow3 24 Dec 2026 (native renderer plan, S2; GOW3_SAMPLE_SHADING_1X): pixel shader inputs are
/// interpolated at the pixel's center, not at each sample. The Last of Us asks for sample
/// interpolation in nearly every pixel shader (persp_sample_ena) and draws with one sample, where
/// both are the same place, but a PC driver then sets the pipeline up for sample shading. Set by
/// the pipeline cache; binaries get their own cache name.
inline bool& PixelCenterInputs() {
    static bool on = false;
    return on;
}
/// gow3 6 Dec 2026 (experiment, GOW3_FS_CONTRACT=1): pixel shaders' float math without
/// NoContraction, so the driver may fuse a multiply and an add (the PS4's v_mad_f32/v_mac_f32,
/// translated as FPMul + FPAdd) into one FMA. GCN's v_mad is unfused, so results can differ in the
/// last bit; vertex shaders stay exact (positions must match between passes).
inline bool& FragmentContraction() {
    static bool on = false;
    return on;
}
/// gow3 24 Dec 2026 (native renderer plan, N2; GOW3_FLAT_TABLES=0: off): a read by address whose
/// pointer comes from the shader's constants and whose index the shader's own arithmetic bounds
/// (the materials' shadow cascade rows: pointer + 48 * cascade, cascade 0 to 8) reads a copy of
/// that table at the end of the flat buffer instead of guest memory: the PS4 shader's constant
/// table as a constant table. Otherwise such a shader goes through the direct memory path: a page
/// lookup per dword on the GPU and, for every draw, 256 KiB around every pointer it holds kept
/// uploaded (flatten_extended_userdata_pass.cpp).
inline bool FlatTables() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_FLAT_TABLES");
        return !(env && env[0] == '0');
    }();
    return on;
}
/// The declared size of the flat buffer's uniform block (flat buffers hold a few hundred bytes;
/// the host binds at most the device's maxUniformBufferRange, 64 KiB on NVIDIA and AMD).
constexpr u32 FlatbufUniformBytes = 65536;
/// Whether a dispatch of this size would be split (before the shader's own eligibility).
inline bool WorkgroupSplitSize(const std::array<u32, 3>& size) {
    return WorkgroupSplitOn() && size[0] * size[1] * size[2] > 256;
}
/// How many host workgroups one guest workgroup runs as in each dimension ({1, 1, 1}:
/// unchanged). The outermost dimensions are halved first, so each host workgroup holds
/// consecutive guest invocation indices (whole waves, in the same order).
inline std::array<u32, 3> WorkgroupSplitFactors(bool eligible, const HwComputeRuntimeInfo& cs) {
    std::array<u32, 3> factors{1, 1, 1};
    if (!eligible || cs.indirect || !WorkgroupSplitSize(cs.workgroup_size)) {
        return factors;
    }
    const auto& size = cs.workgroup_size;
    const auto host_total = [&] {
        return (size[0] / factors[0]) * (size[1] / factors[1]) * (size[2] / factors[2]);
    };
    for (int dim = 2; dim >= 0; --dim) {
        while (host_total() > WorkgroupSplitHostSize() && (size[dim] / factors[dim]) % 2 == 0) {
            factors[dim] *= 2;
        }
        if (size[dim] / factors[dim] != 1) {
            // An inner dimension is split only while every outer one is down to one host
            // invocation, or a host workgroup would no longer hold consecutive indices.
            break;
        }
    }
    if (host_total() > 256) {
        return {1, 1, 1};
    }
    return factors;
}
/// The number of host workgroups one guest workgroup runs as (1: unchanged).
inline u32 WorkgroupSplit(bool eligible, const HwComputeRuntimeInfo& cs) {
    const auto factors = WorkgroupSplitFactors(eligible, cs);
    return factors[0] * factors[1] * factors[2];
}

/**
 * Stores information relevant to shader compilation sourced from liverpool registers.
 * It may potentially differ with the same shader module so must be checked.
 * It's also possible to store any other custom information that needs to be part of shader key.
 */
struct RuntimeInfo {
    SwStage sw_stage;
    HwStage hw_stage;
    struct Properties {
        AmdGpu::FpDenormMode fp_denorm_mode32;
        AmdGpu::FpDenormMode fp_denorm_mode16_64;
        AmdGpu::FpRoundMode fp_round_mode32;
        AmdGpu::FpRoundMode fp_round_mode16_64;
        u32 num_user_data;
        u32 num_input_vgprs;
        u32 num_allocated_vgprs;
        bool operator==(const Properties&) const noexcept = default;
    } props;
    union SwInfo {
        SwVertexRuntimeInfo vs;
        SwTessControlRuntimeInfo tcs;
        SwTessEvalRuntimeInfo tes;
    } sw;
    union HwInfo {
        HwLocalRuntimeInfo ls;
        HwExportRuntimeInfo es;
        HwGeometryRuntimeInfo gs;
        HwVertexRuntimeInfo vs;
        HwFragmentRuntimeInfo fs;
        HwComputeRuntimeInfo cs;
    } hw;

    void Initialize(HwStage stage, SwStage l_stage) {
        memset(this, 0, sizeof(*this));
        this->hw_stage = stage;
        this->sw_stage = l_stage;
        if (stage == HwStage::Fragment) {
            hw.fs.num_samples = 1;
        }
    }

    bool operator==(const RuntimeInfo& other) const noexcept {
        return hw_stage == other.hw_stage && sw_stage == other.sw_stage && props == other.props &&
               HasSameSwInfo(other.sw) && HasSameHwInfo(other.hw);
    }

    bool HasSameSwInfo(const SwInfo& other) const noexcept {
        switch (sw_stage) {
        case SwStage::Vertex:
            return sw.vs == other.vs;
        case SwStage::TessellationControl:
            return sw.tcs == other.tcs;
        case SwStage::TessellationEval:
            return sw.tes == other.tes;
        default:
            return true;
        }
    }

    bool HasSameHwInfo(const HwInfo& other) const noexcept {
        switch (hw_stage) {
        case HwStage::Local:
            return hw.ls == other.ls;
        case HwStage::Export:
            return hw.es == other.es;
        case HwStage::Geometry:
            return hw.gs == other.gs;
        case HwStage::Vertex:
            return hw.vs == other.vs;
        case HwStage::Fragment:
            return hw.fs == other.fs;
        case HwStage::Compute:
            return hw.cs == other.cs;
        default:
            return true;
        }
    }

    void InitFromTessConstants(Shader::TessellationDataConstantBuffer& tess_constants) {
        if (sw_stage == SwStage::TessellationControl) {
            sw.tcs.hs_output_cp_stride = tess_constants.hs_cp_stride;
            sw.tcs.ls_stride = tess_constants.ls_stride;
            sw.tcs.hs_output_base = tess_constants.hs_output_base;
        } else if (sw_stage == SwStage::TessellationEval) {
            sw.tes.hs_output_cp_stride = tess_constants.hs_cp_stride;
        }
    }
};

} // namespace Shader

template <>
struct fmt::formatter<Shader::HwStage> {
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    auto format(const Shader::HwStage stage, format_context& ctx) const {
        constexpr static std::array names = {"fs", "vs", "gs", "es", "hs", "ls", "cs"};
        return fmt::format_to(ctx.out(), "{}", names[static_cast<size_t>(stage)]);
    }
};
