// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <format>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <thread>
#include <new>
#include <ranges>
#include <string>
#include <unordered_set>
#include "gow3_threads.h"
#include "gow3_wait.h"

#include "common/elf_info.h"
#include "common/hash.h"
#include "common/serdes.h"
#include "common/thread.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "gow3_settings.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_depth_stencil_state.h"
#include "video_core/renderer_vulkan/motion_history.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/vk_driver_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_variant_record.h"
#include "video_core/renderer_vulkan/vk_engine_shaders.h"

extern thread_local bool gow3_assert_throws; // shim/common/assert.cpp

namespace Vulkan {

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

struct AsyncShaderCompilation {
    AsyncJob<std::shared_ptr<AsyncShaderCompilation>> job;
    Shader::Info info;
    Shader::RuntimeInfo runtime{};
    std::vector<u32> code, user_data, geometry_code, binary;
    std::unique_ptr<Shader::Pools> pools;
    CompilerPool<Shader::Pools>* pool_cache{};
    std::optional<Shader::IR::Program> ir;
    Shader::StageSpecialization spec;
    Shader::Gcn::FetchShaderSnapshot fetch;
    Shader::Backend::Bindings binding;
    vk::Device device;
    vk::ShaderModule module{};
    size_t permutation{};
    bool initial{};
    /// gow3 (GOW3_VARIANT_VERIFY, vk_variant_record.h): the translation's inputs.
    std::unique_ptr<VariantRecord::Inputs> record;
    ~AsyncShaderCompilation() {
        ir.reset();
        if (pools) {
            pool_cache->Recycle(std::move(pools));
        }
        if (module) {
            device.destroyShaderModule(module);
        }
    }
};

struct AsyncGraphicsCompilation {
    AsyncJob<std::shared_ptr<AsyncGraphicsCompilation>> job;
    PipelineSelection selection;
    std::array<std::unique_ptr<Shader::Info>, MaxShaderStages> infos;
    std::array<std::vector<u32>, MaxShaderStages> user_data;
    std::array<Shader::Gcn::FetchShaderSnapshot, MaxShaderStages> fetch;
    std::array<const Shader::Info*, MaxShaderStages> live_infos;
    GraphicsPipeline::SerializationSupport data;
    std::unique_ptr<GraphicsPipeline> pipeline;
    bool failure_logged = false;
    bool prefetch = false; ///< requested by a draw-preparation worker (GOW3_PREFETCH_PIPELINES)
    // gow3 26 Oct 2026 (GOW3_PARALLEL_PIPELINES): set by the compiler thread when the build ends
    // (FinishBuild, also when it throws), for the recording thread, which must not touch `job`
    // (the GPU thread polls it).
    std::atomic<bool> done{false};
    const GraphicsPipeline* ready = nullptr; ///< the pipeline, unless the build failed
    bool stages_published = false;           ///< PublishStages done by the compiler thread
};

namespace {
/// The end of a background build: the pipeline gets its programs' own Infos (as PublishGraphics
/// gives them) and the recording thread may use it.
void FinishBuild(AsyncGraphicsCompilation& build) noexcept {
    if (build.pipeline && !build.pipeline->Failed()) {
        build.pipeline->PublishStages(build.live_infos);
        build.stages_published = true;
        build.ready = build.pipeline.get();
    }
    build.done.store(true, std::memory_order_release);
    Gow3Wait::WakeAll(build.done);
}
struct FinishOnExit {
    AsyncGraphicsCompilation& build;
    ~FinishOnExit() {
        FinishBuild(build);
    }
};
} // namespace

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 8192}, // gow3: flat/const buffers
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

// The compute stage's runtime info from its registers (the GPU thread's and the precompile's).
static void FillComputeRuntimeInfo(Shader::RuntimeInfo& info, const AmdGpu::ComputeProgram& cs_pgm,
                                   bool indirect = false) {
    info.props.num_user_data = cs_pgm.settings.num_user_regs;
    // gow3 14 Nov 2026 (#55): the VGPRS field counts blocks of 4 less one, as for the other
    // stages (ShaderProgram::NumVgprs); "* 4" left out the top 4 registers. The relative register
    // moves (V_MOVRELS/V_MOVRELD, translated as selects up to this count) then lost writes to them
    // and read v0 instead, and the translator's scratch registers started on top of them. The
    // epipolar line set-up of the volumetric lights (cs 462b5273, CS_VolDirectLightBlockInfoCreateOpt,
    // 72 VGPRs, register arrays up to v68) wrote infinities for a block of lines: a dark wedge
    // through the light's screen position (with Translator::WaterfallLaneValue, the other cause).
    info.props.num_allocated_vgprs = (cs_pgm.settings.num_vgprs + 1) * 4;
    info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
    info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
    info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
    info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
    info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                 cs_pgm.num_thread_z.full};
    info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                              cs_pgm.IsTgidEnabled(2)};
    info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
    // gow3 10 Nov 2026 (WorkgroupSplit): only where it changes the binary, so other indirectly
    // dispatched shaders keep their cached permutations.
    info.hw.cs.indirect = indirect && Shader::WorkgroupSplitSize(info.hw.cs.workgroup_size);
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(PipelineSelection& sel, HwStage stage,
                                                             SwStage l_stage) {
    auto& info = sel.runtime_infos[u32(l_stage)];
    const auto& regs = (*sel.regs);
    const auto BuildCommon = [&](const auto& program) {
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = sel.infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        info.hw.vs.motion_vectors = sel.motion;
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        info.hw.fs.motion_vectors = sel.motion;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u8(ps_inputs[i].input_offset),
                .is_default = bool(ps_inputs[i].use_default),
                .is_flat = bool(ps_inputs[i].flat_shade),
                .default_value = u8(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = sel.graphics_key.color_buffers[i];
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        FillComputeRuntimeInfo(info, liverpool->GetCsRegs(), sel.indirect_dispatch);
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = sel.draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = sel.draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

namespace {
// gow3 13 Nov 2026: the cache whose driver data is kept on disk, for the save at window close.
std::atomic<PipelineCache*> g_driver_cache_owner{nullptr};

// gow3 14 Nov 2026 (#58, wall stripes reported only on RTX 4070/5070 Ti): NVIDIA cards with
// fragment shader barycentrics (Turing and newer) interpolate the guest's attributes in the
// shader (shadPS4 #1644); older NVIDIA cards, where the stripes were not seen, let the hardware
// interpolate and keep float-carried integers exact with InterpolatedIntegerPass instead.
// GOW3_MANUAL_INTERP=0 gives a newer card that second path (A/B test), =1 forces the first where
// barycentrics exist. The profile changes, so the shader cache of the other setting is kept aside
// and comes back when the setting does (CheckCacheProfile).
bool ManualInterpolation(const Instance& instance) {
    const bool barycentrics = instance.IsFragmentShaderBarycentricSupported();
    const bool nvidia = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary;
    const char* env = std::getenv("GOW3_MANUAL_INTERP");
    const bool manual = barycentrics && (env && env[0] ? env[0] == '1' : nvidia);
    static std::once_flag reported;
    std::call_once(reported, [&] {
        std::printf("GPU: fragment inputs interpolated %s (GOW3_MANUAL_INTERP=%s)\n",
                    manual ? "in the shader from the three vertices"
                           : "by the hardware",
                    env && env[0] ? env : (barycentrics ? "default" : "default, no barycentrics"));
        std::fflush(stdout);
    });
    return manual;
}
} // namespace

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    sel.regs = &liverpool->regs;
    // gow3 11 Nov 2026: shaders compiled with lanes on this GPU (lane_coarsening.cpp).
    Shader::Optimization::SetLaneCoarseningGpu(instance.GetVendorID(), instance.GetDeviceID());
    // gow3 7 Dec 2026: cube maps through cube views and cube gradients (28 Nov) are off by
    // default on AMD GCN up to GFX8: two RX 580 players (Windows driver) saw metal bars and wet
    // streets reflect green noise in 0.6.4/0.6.5, not in 0.6.0. Set before any shader is
    // translated or image created; GOW3_CUBE_VIEWS / GOW3_CUBE_GRADIENTS override it.
    {
        const u32 id = instance.GetDeviceID();
        const bool gcn_gfx8_or_older =
            instance.GetVendorID() == 0x1002 &&
            ((id >= 0x6600 && id <= 0x685F) ||  // GCN 1-2 (Oland ... Hawaii), Polaris 10/20/30
             (id >= 0x6900 && id <= 0x699F) ||  // Tonga, Fiji, Polaris 11/12/21
             id == 0x6FDF ||                    // RX 580 2048SP
             (id >= 0x7300 && id <= 0x730F) ||  // Fiji (R9 Fury, Nano)
             (id >= 0x9830 && id <= 0x98FF) ||  // Kabini, Mullins, Carrizo, Stoney APUs
             (id >= 0x1304 && id <= 0x131D));   // Kaveri APUs
        if (gcn_gfx8_or_older) {
            Shader::CubeViewsDefault() = false;
            Shader::Optimization::CubeGradientsDefault() = false;
        }
        std::printf("GPU: cube maps %s, %s (%s; GOW3_CUBE_VIEWS / GOW3_CUBE_GRADIENTS=0/1)\n",
                    Shader::CubeViewsOn() ? "through cube views" : "as 2D arrays of faces",
                    Shader::Optimization::CubeGradientsOn() ? "cube gradients" : "no cube gradients",
                    gcn_gfx8_or_older ? "AMD GCN up to GFX8: off by default" : "default on");
        std::fflush(stdout);
    }
    const auto& vk12_props = instance.GetVk12Properties();
    // gow3 11 Nov 2026: the game's shaders ask for float rounding toward zero. Intel's Windows
    // driver applies it to more than NVIDIA's does: on a UHD 630 the menu scene came out white or
    // with magenta textures, and with it left out it matched the GTX 1050 Ti (only denorm
    // flushing left out was still wrong). Rounding toward zero is not used there; GOW3_RTZ=1
    // uses it, =0 leaves it out on every GPU.
    const bool rtz_allowed = [&] {
        if (const char* env = std::getenv("GOW3_RTZ")) {
            return env[0] == '1';
        }
        return instance.GetDriverID() != vk::DriverId::eIntelProprietaryWindows;
    }();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = rtz_allowed && bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = rtz_allowed && bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = rtz_allowed && bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = ManualInterpolation(instance),
        // gow3: NVIDIA without manual interpolation (Pascal and older: no barycentrics, or
        // GOW3_MANUAL_INTERP=0) keeps float-carried integers exact; GOW3_INTERP_INT_FIX=0/1
        // overrides.
        .needs_integer_interpolation_fix = [&] {
            if (const char* env = std::getenv("GOW3_INTERP_INT_FIX")) {
                return env[0] == '1';
            }
            return !ManualInterpolation(instance) &&
                   instance.GetDriverID() == vk::DriverId::eNvidiaProprietary;
        }(),
        // gow3 11 Nov 2026 (as SpartanPort PR #1077): every GPU that cannot run 64-lane waves,
        // not only NVIDIA. GCN code passes data through LDS inside a wave without a barrier;
        // Intel runs it in 32-lane (or narrower) pieces that race. GOW3_LDS_BARRIERS=0/1 forces
        // it off or on.
        .needs_lds_barriers = [&] {
            if (const char* env = std::getenv("GOW3_LDS_BARRIERS")) {
                return env[0] == '1';
            }
            return instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                   instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp ||
                   (!instance.IsSubgroupSize64Supported() && instance.SubgroupSize() < 64);
        }(),
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
        .static_vertex_input = !instance_.IsVertexInputDynamicState(),
    };
    static_assert(sizeof(Shader::Profile) == 64, "the stored cache profile changed size");
    // gow3 10 Nov 2026 (WorkgroupSplit, shader_recompiler/runtime_info.h): before any shader is
    // compiled or loaded. GOW3_WORKGROUP_SPLIT=0: off, =1: on for every driver.
    // gow3 11 Nov 2026 (UniformBarrierPass): on Intel's Windows driver; GOW3_UNIFORM_BARRIERS=1/0
    // forces it. 14 Nov 2026 (#55): on NVIDIA too. Pascal ran the prefix sum cs cf1b98a8
    // (CS_RadialAccumulate, the sun's radial light shafts) right by luck: its barriers count whole
    // warps. Turing and newer schedule threads independently, so threads that skip a barrier pair
    // with the next one and the sums race: hard-edged rays and slabs pointing at the sun on RTX
    // cards (Pittsburgh). Compute metas record the setting (vk_pipeline_serialization.cpp), so
    // shaders cached the other way compile again once.
    {
        const char* env = std::getenv("GOW3_UNIFORM_BARRIERS");
        const auto driver = instance.GetDriverID();
        Shader::Optimization::UniformBarriersOn() =
            env ? env[0] == '1'
                : driver == vk::DriverId::eIntelProprietaryWindows ||
                      driver == vk::DriverId::eNvidiaProprietary;
    }
    {
        const char* env = std::getenv("GOW3_WORKGROUP_SPLIT");
        const bool nvidia = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary;
        Shader::WorkgroupSplitOn() = env ? env[0] == '1' : nvidia;
        if (const char* size_env = std::getenv("GOW3_WORKGROUP_SPLIT_SIZE")) {
            const u32 size = static_cast<u32>(std::strtoul(size_env, nullptr, 10));
            if (size >= 32 && size <= 256 && (size & (size - 1)) == 0) {
                Shader::WorkgroupSplitHostSize() = size;
            }
        }
        // gow3 23 Nov 2026 (FlatbufUniform, runtime_info.h). On by default since 5 Dec 2026:
        // The Last of Us' main menu 48.5-49.9 -> 56.3-57.4 FPS on a GTX 1050 Ti (GPU 20.4 ->
        // 17.7 ms a frame), same image. Needs the declared block to fit the device's range.
        // Off by default on AMD since 5 Dec 2026: on an RX 9070 XT (Windows driver) the main
        // menu's dust particles came out as blue, purple and red squares, and
        // GOW3_FLATBUF_UBO=0 fixed them. The cause is not known; =1 still forces it on there.
        const char* ubo_env = std::getenv("GOW3_FLATBUF_UBO");
        const bool ubo_amd = instance.GetVendorID() == 0x1002;
        const bool ubo_wanted = ubo_env ? ubo_env[0] != '0' : !ubo_amd;
        Shader::FlatbufUniform() = ubo_wanted &&
                                   instance.IsUniformBufferStandardLayoutSupported() &&
                                   instance.MaxUniformBufferRange() >= Shader::FlatbufUniformBytes;
        // gow3 24 Dec 2026 (ConstBufferUniform, PixelCenterInputs, runtime_info.h): on by default.
        // The university at 1080p on a GTX 1050 Ti: 58 -> 67 FPS with both.
        const char* cu_env = std::getenv("GOW3_CONST_UBO");
        Shader::ConstBufferUniform() = Shader::FlatbufUniform() && !(cu_env && cu_env[0] == '0') &&
                                       instance.MaxStageUniformBuffers() > Shader::MaxConstBuffers;
        const char* sample_env = std::getenv("GOW3_SAMPLE_SHADING_1X");
        Shader::PixelCenterInputs() = sample_env ? sample_env[0] == '0' : !ubo_amd;
        std::printf("GPU: the game's constant buffers in %s buffers (GOW3_CONST_UBO), pixel inputs "
                    "at %s (GOW3_SAMPLE_SHADING_1X)\n",
                    Shader::ConstBufferUniform() ? "uniform" : "storage",
                    Shader::PixelCenterInputs() ? "the pixel's center" : "each sample");
        // gow3 6 Dec 2026 (FragmentContraction, runtime_info.h): experiment.
        if (const char* fc_env = std::getenv("GOW3_FS_CONTRACT"); fc_env && fc_env[0] == '1') {
            Shader::FragmentContraction() = true;
            std::printf("GPU: pixel shader multiply-adds may fuse (GOW3_FS_CONTRACT)\n");
        }
        std::printf("GPU: shader constants (flat user data) in %s buffers%s (GOW3_FLATBUF_UBO=%s)\n",
                    Shader::FlatbufUniform() ? "uniform" : "storage",
                    !ubo_env && ubo_amd ? ", AMD default" : "",
                    Shader::FlatbufUniform() ? "0: storage" : "1: uniform");
        if (Shader::WorkgroupSplitOn()) {
            std::printf("GPU: compute workgroups above 256 threads run as workgroups of %u where "
                        "their threads share nothing (GOW3_WORKGROUP_SPLIT=0: whole, "
                        "GOW3_WORKGROUP_SPLIT_SIZE: 32-256)\n",
                        Shader::WorkgroupSplitHostSize());
        } else {
            std::printf("GPU: compute workgroups run whole (GOW3_WORKGROUP_SPLIT=1: split those "
                        "above 256 threads)\n");
        }
    }

    // gow3 13 Nov 2026 (vk_driver_pipeline_cache.h): the driver's pipeline cache from disk. Without
    // pipeline binaries it holds every pipeline and the compiler workers share it (no copy per
    // worker); with them, a cache of its own holds the compute pipelines.
    std::vector<u8> driver_data;
    const auto scope =
        DriverPipelineCacheScope(instance.GetPipelineBinaryGlobalKey().keySize != 0);
    if (scope != DriverCacheScope::Off && EmulatorSettings.IsPipelineCacheEnabled()) {
        const auto& properties = instance.GetPhysicalDevice().getProperties();
        driver_cache_stamp.vendor_id = properties.vendorID;
        driver_cache_stamp.device_id = properties.deviceID;
        driver_cache_stamp.driver_version = properties.driverVersion;
        std::memcpy(driver_cache_stamp.cache_uuid.data(), properties.pipelineCacheUUID.data(),
                    driver_cache_stamp.cache_uuid.size());
        const auto serial = Common::ElfInfo::Instance().GameSerial();
        if (!serial.empty()) {
            driver_cache_file = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                                std::string{serial} / "vulkan-pipelines.bin";
            driver_data = LoadDriverPipelineCache(driver_cache_stamp, driver_cache_file);
        }
    }
    const auto create_cache = [this](std::vector<u8>& data) {
        vk::PipelineCacheCreateInfo cache_info{};
        if (!data.empty()) {
            cache_info.initialDataSize = data.size();
            cache_info.pInitialData = data.data();
        }
        auto [cache_result, cache] = instance.GetDevice().createPipelineCacheUnique(cache_info);
        if (cache_result != vk::Result::eSuccess && !data.empty()) {
            data.clear(); // the driver refused its own data: start empty
            auto retry = instance.GetDevice().createPipelineCacheUnique({});
            cache_result = retry.result;
            cache = std::move(retry.value);
        }
        ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
                   vk::to_string(cache_result));
        return std::move(cache);
    };
    // With pipeline binaries the store keeps the compute pipelines only (they have no binaries):
    // an RX 7600 compiled them in 26-204 ms each on the GPU thread (#151).
    const bool compute_only = !driver_cache_file.empty() && scope == DriverCacheScope::Compute;
    if (compute_only) {
        compute_pipeline_cache = create_cache(driver_data);
        std::vector<u8> none;
        pipeline_cache = create_cache(none);
    } else {
        pipeline_cache = create_cache(driver_data);
    }
    if (!driver_cache_file.empty()) {
        const char* what = compute_only
                               ? "compute pipelines (the graphics ones are pipeline binaries)"
                               : "every pipeline (GPU without pipeline binaries)";
        if (driver_data.empty()) {
            std::printf("Vulkan pipeline cache: kept on disk from now on, %s; "
                        "GOW3_VK_PIPELINE_CACHE=0: off\n",
                        what);
        } else {
            std::printf("Vulkan pipeline cache: %.1f MiB of the driver's compiled pipelines loaded "
                        "from disk, %s; GOW3_VK_PIPELINE_CACHE=0: off\n",
                        driver_data.size() / 1048576.0, what);
        }
        driver_cache_saved_size = driver_data.size();
        g_driver_cache_owner.store(this, std::memory_order_release);
    }
    driver_data = {};
    // gow3: the compiler threads always exist; the in-game menu switches async compilation live
    // (Gow3Settings::async_shaders, GOW3_ASYNC_SHADERS at start).
    {
        const auto count = std::clamp(Gow3Threads::Available() / 2, 1u, 6u);
        const auto capture_count = std::min(2u, std::max(1u, Gow3Threads::Available() / 4));
        // Graphics pipelines build in a cache per worker unless the store holds every pipeline.
        for (unsigned i = 0; i < count && (driver_cache_file.empty() || compute_only); ++i) {
            auto [result, worker_cache] = instance.GetDevice().createPipelineCacheUnique({});
            ASSERT_MSG(result == vk::Result::eSuccess, "Failed to create compiler pipeline cache");
            worker_pipeline_caches.push_back(std::move(worker_cache));
        }
        capture_compiler = std::make_unique<AsyncCompiler>(capture_count, 8, [](unsigned index) {
            Common::SetCurrentThreadName(("gow3:ShaderCapture" + std::to_string(index)).c_str());
            Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        });
        compiler = std::make_unique<AsyncCompiler>(count, 64, [](unsigned index) {
            Common::SetCurrentThreadName(("gow3:ShaderCompile" + std::to_string(index)).c_str());
            Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        });
        LOG_INFO(Render_Vulkan, "gow3: async graphics compilation ready ({} capture, {} compile workers)",
                 capture_count, count);
    }
}

PipelineCache::~PipelineCache() {
    StopWarmUp();
    FinishCompilations();
    PipelineCache* self = this;
    g_driver_cache_owner.compare_exchange_strong(self, nullptr);
    if (driver_cache_saving.valid()) {
        driver_cache_saving.wait();
    }
}

vk::PipelineCache PipelineCache::WorkerPipelineCache() const {
    return worker_pipeline_caches.empty()
               ? *pipeline_cache
               : *worker_pipeline_caches[AsyncCompiler::WorkerIndex()];
}

// gow3 13 Nov 2026: the driver's pipeline cache to disk on a worker thread (vkGetPipelineCacheData
// needs no external synchronization; with the store on, every compile uses this one cache).
// `force` saves even when no pipeline was added; the call returns at once.
void PipelineCache::SaveDriverPipelineCache(bool force) {
    if (driver_cache_file.empty()) {
        return;
    }
    if (driver_cache_saving.valid() &&
        driver_cache_saving.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return; // the last one still runs
    }
    // At most every 5 minutes while playing (tens of MiB on Intel); the exit save takes the rest.
    const auto now = std::chrono::steady_clock::now();
    const size_t pipelines =
        (compute_pipeline_cache ? 0 : graphics_pipelines.size()) + compute_pipelines.size();
    if (!force && (pipelines == driver_cache_saved_pipelines ||
                   (driver_cache_saved_at != std::chrono::steady_clock::time_point{} &&
                    now - driver_cache_saved_at < std::chrono::minutes(5)))) {
        return;
    }
    driver_cache_saved_pipelines = pipelines;
    driver_cache_saved_at = now;
    driver_cache_saving = std::async(std::launch::async, [this] {
        Common::SetCurrentThreadName("gow3:PipelineCacheSave");
        const auto started = std::chrono::steady_clock::now();
        const auto device = instance.GetDevice();
        size_t size = 0;
        if (device.getPipelineCacheData(StoredPipelineCache(), &size, nullptr) !=
                vk::Result::eSuccess ||
            size == 0 || size == driver_cache_saved_size) {
            return;
        }
        std::vector<u8> data(size);
        const auto result = device.getPipelineCacheData(StoredPipelineCache(), &size, data.data());
        if ((result != vk::Result::eSuccess && result != vk::Result::eIncomplete) || size == 0) {
            return;
        }
        data.resize(size);
        if (Vulkan::SaveDriverPipelineCache(driver_cache_stamp, driver_cache_file, data)) {
            driver_cache_saved_size = size;
            std::printf("Vulkan pipeline cache: %.1f MiB saved (%.0f ms)\n", size / 1048576.0,
                        std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - started)
                            .count());
            std::fflush(stdout);
        }
    });
}

void SaveDriverPipelineCacheOnExit(unsigned timeout_ms) {
    PipelineCache::SaveDriverPipelineCacheAtExit(std::chrono::milliseconds(timeout_ms));
}

void PipelineCache::SaveDriverPipelineCacheAtExit(std::chrono::milliseconds timeout) {
    auto* owner = g_driver_cache_owner.load(std::memory_order_acquire);
    if (!owner) {
        return;
    }
    // From the window thread while the GPU thread may still run: only the store's own state is
    // touched (the pipeline count read for the "changed" test is skipped by `force`).
    std::scoped_lock lock{owner->driver_cache_exit_mutex};
    if (owner->driver_cache_saving.valid()) {
        if (owner->driver_cache_saving.wait_for(timeout) != std::future_status::ready) {
            return;
        }
    }
    auto job = std::async(std::launch::async, [owner] {
        const auto device = owner->instance.GetDevice();
        size_t size = 0;
        if (device.getPipelineCacheData(owner->StoredPipelineCache(), &size, nullptr) !=
                vk::Result::eSuccess ||
            size == 0 || size == owner->driver_cache_saved_size) {
            return;
        }
        std::vector<u8> data(size);
        const auto result =
            device.getPipelineCacheData(owner->StoredPipelineCache(), &size, data.data());
        if ((result == vk::Result::eSuccess || result == vk::Result::eIncomplete) && size) {
            data.resize(size);
            if (Vulkan::SaveDriverPipelineCache(owner->driver_cache_stamp,
                                                owner->driver_cache_file, data)) {
                owner->driver_cache_saved_size = size;
            }
        }
    });
    if (job.wait_for(timeout) != std::future_status::ready) {
        // The process ends now: the file is written beside and renamed, so at worst it stays as
        // it was. The job is left running (its future's destructor would wait for it).
        static std::future<void> abandoned;
        abandoned = std::move(job);
    }
}

// gow3: shader/pipeline compile time on the GPU thread, reported by GOW3_FRAME_STATS.
std::atomic<u64> g_gow3_compile_ns;
std::atomic<u32> g_gow3_compiles;
// gow3 18 Oct 2026: the same by kind (GOW3_FRAME_STATS stall lines): compute shader, compute
// shader variant, graphics shader, graphics shader variant, compute pipeline, graphics pipeline.
std::atomic<u64> g_gow3_compile_kind_ns[6];
std::atomic<u32> g_gow3_compile_kind_count[6];
std::atomic<u64> g_gow3_capture_ns, g_gow3_async_ns, g_gow3_compile_wait_ns;
std::atomic<u64> g_gow3_snapshot_ns, g_gow3_guest_wait_ns;
std::atomic<u32> g_gow3_pool_reuses;
std::atomic<u32> g_gow3_pending_draws;
namespace {
struct PhaseTimer {
    std::atomic<u64>& counter;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    bool active = true;
    void Stop() {
        if (!active) {
            return;
        }
        counter += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - start).count());
        active = false;
    }
    ~PhaseTimer() { Stop(); }
};
struct CompileTimer {
    enum Kind : u32 { ComputeShader, ComputeVariant, GraphicsShader, GraphicsVariant, ComputePipe, GraphicsPipe };
    u32 kind;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    explicit CompileTimer(u32 kind_) : kind{kind_} {}
    ~CompileTimer() {
        const u64 ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count());
        g_gow3_compile_ns += ns;
        ++g_gow3_compiles;
        g_gow3_compile_kind_ns[kind] += ns;
        ++g_gow3_compile_kind_count[kind];
    }
};
} // namespace

// vk_pipeline_serialization.cpp
bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, size_t& perm_idx, u64& binary_hash,
                    VariantRecord::Inputs* inputs, bool* has_inputs, int* refused_at);
bool BinaryMatchesMeta(const std::vector<u32>& spv, u64 binary_hash, u64 pgm_hash, size_t perm_idx);
bool StaleRenderSize(const Shader::Info& info, const std::vector<u32>& spv);
bool IsCrowdedShader(u64 pgm_hash);
std::string StoredBinaryName(u64 pgm_hash, size_t perm_idx);

// gow3 22 Dec 2026: the shader metas the cache holds, listed off the GPU thread. Asking the disk
// for the next permutation of every program met while a level loaded (one failed open each, on
// the GPU thread, with the disk busy streaming) stalled the walking route's load for 20 s (the
// game's frame watchdog HALT). Listed again every 30 s, so the shader preparation's metas,
// written in the title menu, appear.
namespace StoredIndex {
std::mutex mutex;
std::condition_variable listed_cv; // the first list is ready
std::shared_ptr<const std::unordered_set<u64>> names;
std::atomic<bool> listing{false};
std::chrono::steady_clock::time_point listed{};
/// Lookups that found no list yet (their programs were translated); for the report.
std::atomic<u64> early_lookups{0};
/// Lists made so far (Program::store_generation).
std::atomic<u32> generation{0};

/// The current list (null until the first listing ends); starts a new listing when it is old.
std::shared_ptr<const std::unordered_set<u64>> Get() {
    std::shared_ptr<const std::unordered_set<u64>> current;
    bool stale;
    {
        std::scoped_lock lock{mutex};
        current = names;
        stale = !current || std::chrono::steady_clock::now() - listed > std::chrono::seconds(30);
    }
    if (stale && !listing.exchange(true)) {
        std::thread([first = !current] {
            const auto start = std::chrono::steady_clock::now();
            auto list = std::make_shared<std::unordered_set<u64>>();
            Storage::DataBase::Instance().ForEachBlobName(
                Storage::BlobType::ShaderMeta, [&](const std::string& name) {
                    list->insert(std::strtoull(name.c_str(), nullptr, 16));
                });
            const size_t count = list->size();
            {
                std::scoped_lock lock{mutex};
                names = std::move(list);
                listed = std::chrono::steady_clock::now();
            }
            listed_cv.notify_all();
            ++generation;
            listing = false;
            if (first) {
                std::printf("Stored shaders: %zu metas listed in %.0f ms\n", count,
                            std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - start)
                                .count());
                std::fflush(stdout);
            }
        }).detach();
    }
    return current;
}

/// The first list, waiting up to 2 s for a listing that is running (it takes 0.4-0.7 s for
/// ~21,000 metas): the first frames after the shader preparation looked their programs up
/// before it ended, and translated them though stored. Later lookups find the list at once.
std::shared_ptr<const std::unordered_set<u64>> WaitForFirst() {
    const auto start = std::chrono::steady_clock::now();
    std::unique_lock lock{mutex};
    if (!names && listing) {
        listed_cv.wait_for(lock, std::chrono::seconds(2), [] { return names != nullptr; });
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            std::printf("Stored shaders: waited %.0f ms for the first listing\n",
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                  start)
                            .count());
            std::fflush(stdout);
        }
    }
    return names;
}
} // namespace StoredIndex

/// gow3 22 Dec 2026: starts the first listing as soon as the cache is open (CheckCacheProfile),
/// instead of at the first lookup. That came when a level loaded, and the programs the level
/// met before the listing ended were translated though stored (18 at the walking route's start).
void ListStoredShaders() {
    if (Storage::DataBase::Instance().IsOpened() &&
        Storage::DataBase::Instance().ConcurrentReads()) {
        StoredIndex::Get();
    }
}

/// gow3 23 Dec 2026: the shader preparation has just added to a cache that was listed when it
/// opened: the first lookups wait for a new list instead of using that one.
void RelistStoredShaders() {
    {
        std::scoped_lock lock{StoredIndex::mutex};
        StoredIndex::names.reset();
    }
    ListStoredShaders();
}

// gow3 22 Dec 2026 (native renderer plan, N1; GOW3_LIBRARY_ONLY=1, off by default): no shader is
// translated while playing. A program or variant the shader cache does not hold is logged once
// and its draws and dispatches are skipped, to see what the gap costs on screen. The shader
// preparation still translates (it is the offline step); what it writes later is loaded once
// the stored names are listed again (every 30 s).
namespace LibraryOnly {
bool On() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_LIBRARY_ONLY");
        return env && env[0] == '1';
    }();
    return on;
}

std::mutex mutex;
std::unordered_set<u64> programs;
std::atomic<u64> variants{0};
std::atomic<u64> skipped{0};
std::atomic<s64> last_report{0};

void Report() {
    const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    if (s64 last = last_report.load(); now - last >= 5 && last_report.compare_exchange_strong(last, now)) {
        size_t missing;
        {
            std::scoped_lock lock{mutex};
            missing = programs.size();
        }
        std::printf("Library only: %zu programs and %llu variants missing so far, %llu draws and "
                    "dispatches skipped (5 s) (GOW3_LIBRARY_ONLY)\n",
                    missing, static_cast<unsigned long long>(variants.load()),
                    static_cast<unsigned long long>(skipped.exchange(0)));
        std::fflush(stdout);
    }
}

void MissingProgram(u64 hash, Shader::HwStage stage) {
    ++skipped;
    bool first;
    {
        std::scoped_lock lock{mutex};
        first = programs.insert(hash).second;
    }
    if (first) {
        std::printf("Library miss: %s program %016llx is not in the shader cache\n",
                    fmt::format("{}", stage).c_str(), static_cast<unsigned long long>(hash));
        std::fflush(stdout);
    }
    Report();
}

void MissingVariant(u64 hash, Shader::HwStage stage, size_t stored) {
    ++skipped;
    ++variants;
    std::printf("Library miss: %s variant of %016llx is not in the shader cache (%zu are)\n",
                fmt::format("{}", stage).c_str(), static_cast<unsigned long long>(hash), stored);
    std::fflush(stdout);
    Report();
}

void Skipped() {
    ++skipped;
    Report();
}
} // namespace LibraryOnly

/// Whether a lookup that missed asks the shader cache for the program's stored permutations:
/// once per program, and in the library-only mode again after each new listing.
static bool StoreCheckDue(const Program& program) {
    return !program.store_checked ||
           (LibraryOnly::On() && program.store_generation != StoredIndex::generation.load());
}

Program* PipelineCache::LoadStoredPermutations(u64 hash, Program* program) {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_STORED_SHADERS");
        return !(env && env[0] == '0');
    }();
    if (!enabled || !Storage::DataBase::Instance().IsOpened() ||
        !Storage::DataBase::Instance().ConcurrentReads() || IsCrowdedShader(hash)) {
        return program;
    }
    auto stored = StoredIndex::Get();
    if (!stored) {
        stored = StoredIndex::WaitForFirst();
    }
    if (!stored) {
        ++StoredIndex::early_lookups;
        return program; // not listed yet: asked again on the next lookup
    }
    if (program) {
        if (!StoreCheckDue(*program)) {
            return program;
        }
        program->store_checked = true;
        program->store_generation = StoredIndex::generation.load();
    }
    std::unique_ptr<Program> fresh;
    Program* target = program;
    size_t loaded = 0;
    for (size_t perm = program ? program->modules.size() : 0; perm < 1024; ++perm) {
        if (!stored->contains(HashCombine(hash, u64(perm)))) {
            break;
        }
        std::vector<u8> blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", HashCombine(hash, u64(perm))), blob);
        if (blob.empty()) {
            break;
        }
        auto candidate = std::make_unique<Program>();
        Shader::StageSpecialization spec{};
        spec.info = &candidate->info;
        std::optional<Shader::Gcn::FetchShaderData> fetch;
        size_t perm_idx{};
        u64 binary_hash{};
        try {
            Serialization::Archive ar{std::move(blob)};
            if (!LoadShaderMeta(ar, candidate->info, fetch, spec, perm_idx, binary_hash, nullptr, nullptr, nullptr) ||
                perm_idx != perm || candidate->info.pgm_hash != hash) {
                break;
            }
        } catch (...) {
            break;
        }
        std::vector<u32> spv;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                           StoredBinaryName(hash, perm), spv);
        if (spv.empty() || !BinaryMatchesMeta(spv, binary_hash, hash, perm) ||
            StaleRenderSize(candidate->info, spv)) {
            break;
        }
        if (!target) {
            fresh = std::move(candidate);
            target = fresh.get();
            target->store_checked = true;
            spec.info = &target->info;
        } else {
            spec.info = &target->info;
        }
        const auto module =
            CompileSPV(EngineShaders::ModuleCode(target->info, spv), instance.GetDevice());
        {
            std::unique_lock lock{programs_mutex};
            target->AddPermut(module, std::move(spec));
        }
        ++loaded;
    }
    static std::atomic<u64> programs{0}, permutations{0};
    static std::atomic<s64> last_report{0};
    if (loaded) {
        programs += fresh ? 1 : 0;
        permutations += loaded;
        const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
        if (s64 last = last_report.load(); now - last >= 5 && last_report.compare_exchange_strong(last, now)) {
            std::printf("Stored shaders: %llu programs and %llu permutations loaded from the cache "
                        "instead of translated, %llu lookups before the list was ready "
                        "(GOW3_STORED_SHADERS=0: off)\n",
                        static_cast<unsigned long long>(programs.exchange(0)),
                        static_cast<unsigned long long>(permutations.exchange(0)),
                        static_cast<unsigned long long>(StoredIndex::early_lookups.exchange(0)));
            std::fflush(stdout);
        }
    }
    if (fresh) {
        Program* raw = fresh.get();
        std::unique_lock lock{programs_mutex};
        program_cache.emplace(hash, std::move(fresh));
        return raw;
    }
    return program;
}

// gow3 21 Dec 2026 (native renderer plan, N1): for a variant translated while playing, the
// specialization fields that differ from the closest variant the program already has. Says which
// runtime state the shader list failed to record. GOW3_VARIANT_DIFF=1 (off by default): one line
// per variant, "Variant diff <hash>/<new> vs /<closest> of <n>: <fields>".
namespace VariantDiff {
bool On() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_VARIANT_DIFF");
        return env && env[0] == '1';
    }();
    return on;
}

void Fields(const Shader::StageSpecialization& a, const Shader::StageSpecialization& b,
            std::vector<std::string>& out) {
    const auto add = [&](std::string name) { out.push_back(std::move(name)); };
#define GOW3_CMP(expr, name) if (!((a.expr) == (b.expr))) add(name)
    const auto& ra = a.runtime_info;
    const auto& rb = b.runtime_info;
    GOW3_CMP(runtime_info.props.fp_denorm_mode32, "props.denorm32");
    GOW3_CMP(runtime_info.props.fp_denorm_mode16_64, "props.denorm16_64");
    GOW3_CMP(runtime_info.props.fp_round_mode32, "props.round32");
    GOW3_CMP(runtime_info.props.fp_round_mode16_64, "props.round16_64");
    GOW3_CMP(runtime_info.props.num_user_data, "props.num_user_data");
    GOW3_CMP(runtime_info.props.num_input_vgprs, "props.num_input_vgprs");
    GOW3_CMP(runtime_info.props.num_allocated_vgprs, "props.num_allocated_vgprs");
    if (ra.sw_stage == Shader::SwStage::Vertex) {
        GOW3_CMP(runtime_info.sw.vs.step_rate_0, "sw.vs.step_rate_0");
        GOW3_CMP(runtime_info.sw.vs.step_rate_1, "sw.vs.step_rate_1");
        GOW3_CMP(runtime_info.sw.vs.vertex_sgpr_offset, "sw.vs.vertex_sgpr_offset");
        GOW3_CMP(runtime_info.sw.vs.instance_sgpr_offset, "sw.vs.instance_sgpr_offset");
        GOW3_CMP(runtime_info.sw.vs.tess_emulated_primitive, "sw.vs.tess_emulated");
        if (ra.sw.vs.step_rate_0 != rb.sw.vs.step_rate_0 ||
            ra.sw.vs.step_rate_1 != rb.sw.vs.step_rate_1) {
            // What makes the rates part of the key (StageSpecialization::IgnoreUnusedStepRates).
            u32 fetch_rates = 0;
            if (a.fetch_shader_data) {
                using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
                for (const auto& attrib : a.fetch_shader_data->attributes) {
                    fetch_rates |= attrib.GetStepRate() == InstanceIdType::OverStepRate0   ? 1u
                                   : attrib.GetStepRate() == InstanceIdType::OverStepRate1 ? 2u
                                                                                           : 0u;
                }
            }
            add(fmt::format("(rates {}/{} vs {}/{}, input vgprs {}, fetch rates {})",
                            ra.sw.vs.step_rate_0, ra.sw.vs.step_rate_1, rb.sw.vs.step_rate_0,
                            rb.sw.vs.step_rate_1, ra.props.num_input_vgprs, fetch_rates));
        }
    } else if (!ra.HasSameSwInfo(rb.sw)) {
        add("sw.other");
    }
    switch (ra.hw_stage) {
    case Shader::HwStage::Vertex:
        GOW3_CMP(runtime_info.hw.vs.num_outputs, "vs.num_outputs");
        GOW3_CMP(runtime_info.hw.vs.outputs, "vs.outputs");
        GOW3_CMP(runtime_info.hw.vs.emulate_depth_negative_one_to_one, "vs.depth_minus_one");
        GOW3_CMP(runtime_info.hw.vs.clip_disable, "vs.clip_disable");
        GOW3_CMP(runtime_info.hw.vs.user_clip_plane_mask, "vs.user_clip_planes");
        GOW3_CMP(runtime_info.hw.vs.motion_vectors, "vs.motion_vectors");
        break;
    case Shader::HwStage::Fragment: {
        const auto& fa = ra.hw.fs;
        const auto& fb = rb.hw.fs;
        GOW3_CMP(runtime_info.hw.fs.en_flags, "fs.en_flags");
        GOW3_CMP(runtime_info.hw.fs.addr_flags, "fs.addr_flags");
        GOW3_CMP(runtime_info.hw.fs.num_inputs, "fs.num_inputs");
        for (u32 i = 0; i < std::min(fa.num_inputs, fb.num_inputs) && i < fa.inputs.size(); ++i) {
            if (!(fa.inputs[i] == fb.inputs[i])) {
                add(fmt::format("fs.inputs[{}]", i));
            }
        }
        for (u32 i = 0; i < fa.color_buffers.size(); ++i) {
            const auto& ca = fa.color_buffers[i];
            const auto& cb = fb.color_buffers[i];
            if (ca.data_format != cb.data_format) add(fmt::format("fs.color[{}].data_format", i));
            if (ca.num_format != cb.num_format) add(fmt::format("fs.color[{}].num_format", i));
            if (ca.num_conversion != cb.num_conversion) add(fmt::format("fs.color[{}].num_conversion", i));
            if (ca.export_format != cb.export_format) add(fmt::format("fs.color[{}].export_format", i));
            if (!(ca.swizzle == cb.swizzle)) add(fmt::format("fs.color[{}].swizzle", i));
            if (ca.blend_self_scale != cb.blend_self_scale) add(fmt::format("fs.color[{}].self_scale", i));
        }
        GOW3_CMP(runtime_info.hw.fs.z_export_format, "fs.z_export");
        GOW3_CMP(runtime_info.hw.fs.num_samples, "fs.num_samples");
        GOW3_CMP(runtime_info.hw.fs.mrtz_mask, "fs.mrtz_mask");
        GOW3_CMP(runtime_info.hw.fs.front_face_all_bits, "fs.front_face_all_bits");
        GOW3_CMP(runtime_info.hw.fs.dual_source_blending, "fs.dual_source");
        GOW3_CMP(runtime_info.hw.fs.clip_distance_emulation, "fs.clip_distance");
        GOW3_CMP(runtime_info.hw.fs.motion_vectors, "fs.motion_vectors");
        break;
    }
    case Shader::HwStage::Compute:
        if (!ra.HasSameHwInfo(rb.hw)) {
            GOW3_CMP(runtime_info.hw.cs.workgroup_size, "cs.workgroup_size");
            GOW3_CMP(runtime_info.hw.cs.tgid_enable, "cs.tgid_enable");
            GOW3_CMP(runtime_info.hw.cs.indirect, "cs.indirect");
            GOW3_CMP(runtime_info.hw.cs.shared_memory_size, "cs.shared_memory_size");
        }
        break;
    default:
        if (!ra.HasSameHwInfo(rb.hw)) {
            add("hw.other");
        }
        break;
    }
    GOW3_CMP(fetch_shader_data, "fetch_shader");
    GOW3_CMP(fmasks, "fmasks");
#undef GOW3_CMP
    for (size_t i = 0; i < std::min(a.vs_attribs.size(), b.vs_attribs.size()); ++i) {
        const auto& x = a.vs_attribs[i];
        const auto& y = b.vs_attribs[i];
        if (x.divisor != y.divisor) add(fmt::format("attrib[{}].divisor", i));
        if (x.num_class != y.num_class) add(fmt::format("attrib[{}].num_class", i));
        if (!(x.dst_select == y.dst_select)) add(fmt::format("attrib[{}].dst_select", i));
    }
    if (a.vs_attribs.size() != b.vs_attribs.size()) {
        add("attrib.count");
    }
    if (a.bitset.none() && b.bitset.none()) {
        return; // as StageSpecialization::operator==
    }
    if (!(a.start == b.start)) {
        add("start_bindings");
    }
    if (a.bitset != b.bitset) {
        add("bound_set");
    }
    u32 binding = 0;
    for (size_t i = 0; i < a.buffers.size() && i < b.buffers.size(); ++i) {
        if (b.bitset[binding++] && a.buffers[i] != b.buffers[i]) {
            const auto& x = a.buffers[i];
            const auto& y = b.buffers[i];
            if (x.stride != y.stride) add(fmt::format("buffer[{}].stride", i));
            if (x.runtime_stride != y.runtime_stride) add(fmt::format("buffer[{}].runtime_stride", i));
            if (x.is_formatted != y.is_formatted) add(fmt::format("buffer[{}].formatted", i));
            if (x.swizzle_enable != y.swizzle_enable) add(fmt::format("buffer[{}].swizzle_enable", i));
            if (x.is_formatted && (x.data_format != y.data_format || x.num_format != y.num_format))
                add(fmt::format("buffer[{}].format", i));
            if (x.is_formatted && !(x.dst_select == y.dst_select)) add(fmt::format("buffer[{}].dst_select", i));
            if (x.is_formatted && x.num_conversion != y.num_conversion) add(fmt::format("buffer[{}].num_conversion", i));
            if (x.swizzle_enable && (x.index_stride != y.index_stride || x.element_size != y.element_size))
                add(fmt::format("buffer[{}].swizzle", i));
        }
    }
    binding = u32(a.buffers.size());
    for (size_t i = 0; i < a.images.size() && i < b.images.size(); ++i) {
        if (b.bitset[binding++] && !(a.images[i] == b.images[i])) {
            const auto& x = a.images[i];
            const auto& y = b.images[i];
            if (x.type != y.type) add(fmt::format("image[{}].type", i));
            if (x.is_integer != y.is_integer) add(fmt::format("image[{}].integer", i));
            if (x.is_storage != y.is_storage) add(fmt::format("image[{}].storage", i));
            if (x.is_cube != y.is_cube) add(fmt::format("image[{}].cube", i));
            if (x.is_srgb != y.is_srgb) add(fmt::format("image[{}].srgb", i));
            if (!(x.dst_select == y.dst_select)) add(fmt::format("image[{}].dst_select", i));
            if (x.num_conversion != y.num_conversion) add(fmt::format("image[{}].num_conversion", i));
            if (x.num_bindings != y.num_bindings) add(fmt::format("image[{}].num_bindings", i));
        }
    }
    for (size_t i = 0; i < a.samplers.size() && i < b.samplers.size(); ++i) {
        if (!(a.samplers[i] == b.samplers[i])) {
            add(fmt::format("sampler[{}].{}", i,
                            a.samplers[i].force_degamma != b.samplers[i].force_degamma
                                ? "degamma"
                                : "unnormalized"));
        }
    }
}

void Note(u64 hash, const Program& program, const Shader::StageSpecialization& spec) {
    if (!On() || program.modules.empty()) {
        return;
    }
    std::vector<std::string> best, fields;
    size_t best_idx = 0;
    for (size_t i = 0; i < program.modules.size(); ++i) {
        if (!program.modules[i].spec.Valid()) {
            continue;
        }
        fields.clear();
        Fields(spec, program.modules[i].spec, fields);
        if (best.empty() || fields.size() < best.size()) {
            best = fields;
            best_idx = i;
        }
    }
    std::string list;
    for (const auto& f : best) {
        list += list.empty() ? f : " " + f;
    }
    std::printf("Variant diff %016llx/%zu %s vs /%zu of %zu: %s\n",
                static_cast<unsigned long long>(hash), program.modules.size(),
                fmt::format("{}", spec.runtime_info.hw_stage).c_str(), best_idx,
                program.modules.size(), list.empty() ? "(no field differs)" : list.c_str());
}
} // namespace VariantDiff

// gow3 21 Dec 2026 (native renderer plan, step N1): shaders translated while the game runs, not
// taken from the cache (prepared or left by earlier runs). The goal is none. Reported every 5 s
// with ReportCompilerStats: new programs and new variants, the first ones by hash.
namespace RuntimeTranslations {
std::atomic<u32> window[4]; // graphics program, graphics variant, compute program, compute variant
std::atomic<u64> total[4];
std::mutex names_mutex;
std::vector<std::string> names; // this window's first ones
void Note(u64 hash, bool compute, size_t permutation, const char* path) {
    const u32 kind = (compute ? 2u : 0u) + (permutation != 0 ? 1u : 0u);
    ++window[kind];
    ++total[kind];
    std::scoped_lock lock{names_mutex};
    if (names.size() < 8) {
        names.push_back(fmt::format("{:016x}/{} {}", hash, permutation, path));
    }
}
void Report() {
    u32 w[4];
    bool any = false;
    for (u32 i = 0; i < 4; ++i) {
        w[i] = window[i].exchange(0);
        any |= w[i] != 0;
    }
    if (!any) {
        return;
    }
    std::string list;
    {
        std::scoped_lock lock{names_mutex};
        for (const auto& name : names) {
            list += " " + name;
        }
        names.clear();
    }
    std::printf("Runtime translations (5 s): graphics %u new + %u variants, compute %u new + %u "
                "variants; in all %llu/%llu/%llu/%llu; first:%s\n",
                w[0], w[1], w[2], w[3], static_cast<unsigned long long>(total[0].load()),
                static_cast<unsigned long long>(total[1].load()),
                static_cast<unsigned long long>(total[2].load()),
                static_cast<unsigned long long>(total[3].load()), list.c_str());
}
} // namespace RuntimeTranslations

bool PipelineCache::QueueShader(Program& program, HwStage stage, SwStage l_stage,
                                 const Shader::ShaderParams& params,
                                 Shader::RuntimeInfo runtime_info,
                                 Shader::Backend::Bindings binding, size_t permutation,
                                 bool initial,
                                 std::optional<Shader::StageSpecialization> specialization) {
    if (!compiler->HasCapacity()) {
        return false;
    }
    PhaseTimer snapshot{g_gow3_snapshot_ns};
    auto build = std::make_shared<AsyncShaderCompilation>();
    build->device = instance.GetDevice();
    build->code.assign(params.code.begin(), params.code.end());
    build->user_data.assign(params.user_data.begin(), params.user_data.end());
    build->info = Shader::Info(stage, l_stage, params);
    build->info.user_data = build->user_data;
    build->runtime = runtime_info;
    if (stage == HwStage::Geometry && !runtime_info.hw.gs.vs_copy.empty()) {
        build->geometry_code.assign(runtime_info.hw.gs.vs_copy.begin(), runtime_info.hw.gs.vs_copy.end());
        build->runtime.hw.gs.vs_copy = build->geometry_code;
    }
    build->binding = binding;
    build->permutation = permutation;
    build->initial = initial;
    if (specialization) {
        build->spec = *specialization;
    }
    build->pool_cache = &compiler_pools;
    snapshot.Stop();
#ifdef _WIN32
    const bool for_gpu_thread = static_cast<u32>(gettid()) == liverpool->GetGpuCommandProcessorThreadId();
#else
    const bool for_gpu_thread = std::this_thread::get_id() == liverpool->GetGpuCommandProcessorThread();
#endif
    AsyncJob<bool> capture_job;
    if (!capture_job.Start(*capture_compiler, [this, build, binding, for_gpu_thread] {
        PhaseTimer capture{g_gow3_capture_ns};
        struct ForGpuThread {
            explicit ForGpuThread(bool on) { capturing_for_gpu_thread = on; }
            ~ForGpuThread() { capturing_for_gpu_thread = false; }
        } for_gpu{for_gpu_thread};
        auto [pools, reused] = compiler_pools.Acquire();
        build->pools = std::move(pools);
        if (reused) {
            ++g_gow3_pool_reuses;
        }
        if (VariantRecord::RecordOn()) {
            build->record = std::make_unique<VariantRecord::Inputs>(VariantRecord::Begin(
                build->info, build->code, build->runtime, binding, build->permutation));
        }
        // gow3: the GPU thread waits until all guest reads and specialization are captured.
        RuntimeTranslations::Note(build->info.pgm_hash, build->info.hw_stage == Shader::HwStage::Compute,
                                  build->permutation, "async");
        build->ir.emplace(Shader::TranslateProgram(build->code, *build->pools, build->info,
                                                   build->runtime, profile));
        if (build->initial) {
            // The caller could not place a program it had not translated (Info::EnterStage);
            // a later permutation comes placed from the program's info.
            build->info.EnterStage(build->binding);
        }
        build->spec = Shader::StageSpecialization(build->info, build->runtime, profile,
                                                  build->binding);
        build->fetch.Capture(build->info);
        if (build->record) {
            VariantRecord::End(*build->record, build->info, &build->fetch);
        }
        return true;
    })) {
        return false;
    }
    {
        PhaseTimer waiting{g_gow3_guest_wait_ns};
        capture_job.Wait();
    }
    if (!capture_job.Poll()) {
        if (initial) {
            program.compilation_failed = true;
        } else {
            specialization->info = &program.info;
            program.failed_permutations.push_back(std::move(*specialization));
        }
        LOG_ERROR(Render_Vulkan, "gow3: shader {:#x}/{} capture failed: {}", params.hash,
                  permutation, capture_job.Error());
        return false;
    }
    const bool queued = build->job.Start(*compiler, [this, build] {
        PhaseTimer compile{g_gow3_async_ns};
        Shader::Gcn::ScopedFetchShaderSnapshot snapshot{build->fetch};
        auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, build->runtime, *build->ir,
                                                    build->binding);
        if (build->record && VariantRecord::VerifyOn()) {
            VariantRecord::Verify(*build->record, profile, spv);
        }
        DumpShader(build->code, build->info.pgm_hash, build->info.hw_stage, build->permutation, "bin");
        DumpShader(spv, build->info.pgm_hash, build->info.hw_stage, build->permutation, "spv");
        auto patch = GetShaderPatch(build->info.pgm_hash, build->info.hw_stage,
                                    build->permutation, "spv");
        build->module = CompileSPV(patch && EmulatorSettings.IsPatchShaders()
                                       ? std::span<const u32>{*patch}
                                       : EngineShaders::ModuleCode(build->info, spv),
                                   instance.GetDevice());
        build->binary = std::move(spv);
        build->ir.reset();
        compiler_pools.Recycle(std::move(build->pools));
        return build;
    }, true);
    if (queued) {
        program.pending = std::move(build);
        pending_programs.push_back(&program);
    }
    return queued;
}

void PipelineCache::PublishShaders(bool wait) {
    for (size_t i = 0; i < pending_programs.size();) {
        auto* program = pending_programs[i];
        const auto hash = program->info.pgm_hash;
        const auto retire = [&] {
            pending_programs[i] = pending_programs.back();
            pending_programs.pop_back();
        };
        auto build = program->pending;
        if (wait) {
            build->job.Wait();
        }
        auto result = build->job.Poll();
        if (!result) {
            if (build->job.Failed()) {
                if (build->initial) {
                    program->compilation_failed = true;
                } else {
                    build->spec.info = &program->info;
                    program->failed_permutations.push_back(std::move(build->spec));
                }
                program->pending.reset();
                LOG_ERROR(Render_Vulkan, "gow3: shader {:#x}/{} compilation failed: {}", hash,
                          build->permutation, build->job.Error());
                retire();
            } else {
                ++i;
            }
            continue;
        }
        const auto perm_hash = HashCombine(hash, build->permutation);
        Vulkan::SetObjectName(instance.GetDevice(), build->module,
                             GetShaderName(build->info.hw_stage, hash, build->permutation));
        RegisterShaderBinary(std::move(build->binary), hash, build->permutation);
        {
            std::unique_lock lock{programs_mutex};
            if (build->initial) {
                program->info = std::move(build->info);
                // user_data is refreshed on the next lookup; no pointer into a completed job survives.
                program->info.user_data = {};
                program->info_template = std::make_unique<Shader::Info>(program->info);
            } else if (build->info.sw_stage == Shader::SwStage::Compute) {
                // gow3 10 Nov 2026: a later permutation translated a copy of the info; its
                // WorkgroupSplit eligibility goes into the meta written below (a load hint).
                program->info.cs_split_eligible = build->info.cs_split_eligible;
            }
            build->spec.info = &program->info;
            RegisterShaderMeta(program->info, build->spec.fetch_shader_data, build->spec,
                               perm_hash, build->permutation, build->record.get());
            program->AddPermut(build->module, std::move(build->spec));
            build->module = nullptr;
            program->pending.reset();
        }
        retire();
    }
}

void PipelineCache::PublishGraphics(bool wait) {
    // gow3: called for every draw and dispatch. begin() of a robin map scans its buckets, and
    // the map never shrinks after a loading burst: nothing to do when no build is pending.
    if (pending_graphics.empty()) {
        return;
    }
    for (auto it = pending_graphics.begin(); it != pending_graphics.end();) {
        auto build = it.value();
        if (wait) {
            build->job.Wait();
        }
        auto result = build->job.Poll();
        if (!result) {
            if (build->job.Failed() && !build->failure_logged) {
                LOG_ERROR(Render_Vulkan, "gow3: pipeline {:#x} compilation failed: {}",
                          std::hash<GraphicsPipelineKey>{}(it.key()), build->job.Error());
                build->failure_logged = true;
            }
            if (build->job.Failed()) {
                if (build->prefetch) {
                    prefetch_stats[6].fetch_add(1, std::memory_order_relaxed);
                }
                // gow3: kept out of pending_graphics (so it can become empty) and never queued
                // again, as when it stayed there; a synchronous draw compiles it itself.
                failed_graphics.emplace(it.key(), std::move(build));
                it = pending_graphics.erase(it);
                continue;
            }
            ++it;
            continue;
        }
        const auto key = it.key();
        if (build->prefetch) {
            prefetch_stats[2].fetch_add(1, std::memory_order_relaxed);
        }
        if (!build->stages_published) {
            build->pipeline->PublishStages(build->live_infos);
        }
        RegisterPipelineData(key, std::hash<GraphicsPipelineKey>{}(key), build->data);
        graphics_pipelines.emplace(key, std::move(build->pipeline));
        ++num_new_pipelines;
        it = pending_graphics.erase(it);
    }
}

void PipelineCache::FinishCompilations() {
    if (compiler) {
        capture_compiler->Stop();
        compiler->Stop();
        PublishShaders(true);
        PublishGraphics(true);
        std::vector<vk::PipelineCache> sources;
        for (const auto& cache : worker_pipeline_caches) {
            sources.push_back(*cache);
        }
        if (!sources.empty()) {
            const auto result = instance.GetDevice().mergePipelineCaches(*pipeline_cache, sources);
            if (result != vk::Result::eSuccess) {
                LOG_ERROR(Render_Vulkan, "gow3: compiler cache merge failed: {}",
                          vk::to_string(result));
            }
        }
    }
}

bool PipelineCache::AsyncCompilation() const {
    return compiler && !sync_compile &&
           Gow3Settings::Get().async_shaders.load(std::memory_order_relaxed);
}

namespace {
// gow3: a draw whose color targets are all small (lookup tables, 1x1 luminance, the end of
// downsample chains). Such draws are often made once: a 256x8 light ramp drawn at
// load, and skipped while its pipeline compiled in the background the torch and flashlights lit
// nothing for the whole session (14-15 Oct). Compiling these at once costs a short stall the first time only.
bool SmallTargetDraw(const AmdGpu::Regs& regs) {
    bool any = false;
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            continue;
        }
        if (u64(col_buf.Pitch()) * col_buf.Height() > 256 * 256) {
            return false;
        }
        any = true;
    }
    return any;
}
} // namespace

void PipelineCache::SeedWorkerCaches() {
    if (!compiler || worker_caches_seeded) {
        return;
    }
    // With the driver's cache from disk the workers use the main cache itself (none here).
    for (const auto& cache : worker_pipeline_caches) {
        const auto result = instance.GetDevice().mergePipelineCaches(*cache, *pipeline_cache);
        ASSERT_MSG(result == vk::Result::eSuccess, "Failed to seed compiler pipeline cache");
    }
    std::atomic_ref<bool>{worker_caches_seeded}.store(true, std::memory_order_release);
}

void PipelineCache::ReportCompilerStats() {
    RuntimeTranslations::Report();
    if (compiler) {
        std::printf("Compiler stats: capture queue %zu, compile queue %zu; queue waits: capture "
                    "%.1f ms, compile %.1f ms; pools retained %zu, reused %u\n",
                    capture_compiler->Depth(), compiler->Depth(),
                    capture_compiler->QueueWaitNs() / 1e6, compiler->QueueWaitNs() / 1e6,
                    compiler_pools.Retained(), g_gow3_pool_reuses.exchange(0));
        const u32 queued = precompile_stats[0].exchange(0), adopted = precompile_stats[1].exchange(0),
                  waited = precompile_stats[2].exchange(0), taken = precompile_stats[3].exchange(0),
                  failed = precompile_stats[4].exchange(0);
        if (queued || adopted || waited || taken || failed) {
            std::printf("Compute precompile (5 s): %u queued, %u ready when needed, %u waited for "
                        "(%.1f ms), %u compiled by the GPU thread instead, %u failed\n",
                        queued, adopted, waited, precompile_wait_ns.exchange(0) / 1e6, taken, failed);
        }
        u32 p[7];
        bool any = false;
        for (u32 i = 0; i < 7; ++i) {
            p[i] = prefetch_stats[i].exchange(0, std::memory_order_relaxed);
            any |= p[i] != 0;
        }
        if (any) {
            std::printf("Pipeline prefetch (5 s): %u requested, %u queued, %u built, %u waited for at "
                        "the draw (%.1f ms); the GPU thread compiled %u with a prepared key, %u "
                        "without; %u failed\n",
                        p[0], p[1], p[2], p[3], prefetch_wait_ns.exchange(0) / 1e6, p[4], p[5], p[6]);
        }
    }
}

// gow3 18 Oct 2026: compute shader precompile (Liverpool's scanner -> here -> compiler workers).
struct PipelineCache::PrecompiledCompute {
    enum State : u32 { Queued, Running, Done, Cancelled };
    std::atomic<u32> state{Queued};
    u64 hash = 0;
    AmdGpu::ComputeProgram cs{};
    std::unique_ptr<Program> program;
    std::unique_ptr<Shader::Pools> pools;
    std::optional<Shader::IR::Program> ir;
    std::optional<Shader::StageSpecialization> spec;
    std::vector<u32> spirv;
    ComputePipelineKey key{};
    std::unique_ptr<ComputePipeline> pipeline;
    ComputePipeline::SerializationSupport sdata{};
    bool ok = false;
    bool waited = false; ///< the GPU thread waited for it (statistics)
    std::unique_ptr<VariantRecord::Inputs> record; ///< GOW3_VARIANT_RECORD
};

namespace {
// SearchBinaryInfo without its assert: null when the address holds no shader binary.
// (gow3_assert_throws: shim/common/assert.cpp.)
const AmdGpu::BinaryInfo* FindBinaryInfo(const u32* code) {
    constexpr u32 token_mov_vcchi = 0xBEEB03FF;
    if (code[0] == token_mov_vcchi) {
        const auto* info = std::bit_cast<const AmdGpu::BinaryInfo*>(code + (code[1] + 1) * 2);
        if (info->Valid()) {
            return info;
        }
    }
    for (const u32* it = code; it < code + 0x4000; ++it) {
        if (const auto* info = std::bit_cast<const AmdGpu::BinaryInfo*>(it); info->Valid()) {
            return info;
        }
    }
    return nullptr;
}
} // namespace

void PipelineCache::PrecompileCompute(const AmdGpu::ComputeProgram& cs) {
    // Not before the GPU thread has seeded the workers' pipeline caches (its first draw: a merge
    // into a cache a worker uses would race), and at most half the compiler queue, which the
    // background graphics compiles share (draws are skipped while theirs wait).
    if (!compiler || !cs.Address<const u32*>() || LibraryOnly::On() ||
        !std::atomic_ref<bool>{worker_caches_seeded}.load(std::memory_order_acquire) ||
        compiler->Depth() >= 32) {
        return;
    }
    // The program's key from its binary info in guest memory; a fault or no binary: skipped.
    u64 hash = 0;
    {
        sigjmp_buf recover;
        if (sigsetjmp(recover, 0)) {
            runtime_fault_recover = nullptr;
            return;
        }
        runtime_fault_recover = &recover;
        const auto* code = cs.Address<const u32*>();
        if (const auto* bininfo = FindBinaryInfo(code); bininfo && bininfo->length >= 4) {
            hash = Gow3Movie::ShaderKey(bininfo->shader_hash, code, bininfo->length / sizeof(u32));
        }
        runtime_fault_recover = nullptr;
    }
    if (hash == 0) {
        return;
    }
    {
        std::shared_lock lock{programs_mutex};
        if (program_cache.contains(hash)) {
            return;
        }
    }
    auto job = std::make_shared<PrecompiledCompute>();
    job->hash = hash;
    job->cs = cs;
    std::scoped_lock lock{precompile_mutex};
    if (precompile_jobs.contains(hash) || precompile_jobs.size() >= 512) {
        return;
    }
    if (!compiler->Submit([this, job] {
            // A GPU library assertion on this guess (stale registers or tables) throws here
            // instead of stopping the game; the GPU thread compiles the real dispatch itself.
            gow3_assert_throws = true;
            std::string error;
            try {
                RunPrecompile(*job);
            } catch (const std::exception& exception) {
                error = exception.what();
            } catch (...) {
                error = "unknown error";
            }
            gow3_assert_throws = false;
            if (!error.empty()) {
                runtime_fault_recover = nullptr;
                static std::atomic<u32> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                    std::printf("Compute precompile: shader %#llx left to the GPU thread (%s)\n",
                                static_cast<unsigned long long>(job->hash), error.c_str());
                }
                ++precompile_stats[4];
                job->ok = false;
                std::scoped_lock lock{precompile_mutex};
                job->state = PrecompiledCompute::Done;
            }
            precompile_ready.store(true, std::memory_order_release);
            precompile_cv.notify_all();
        })) {
        return;
    }
    precompile_jobs.emplace(hash, std::move(job));
    ++precompile_stats[0];
}

void PipelineCache::RunPrecompile(PrecompiledCompute& job) {
    u32 expected = PrecompiledCompute::Queued;
    if (!job.state.compare_exchange_strong(expected, PrecompiledCompute::Running)) {
        return; // taken back by the GPU thread
    }
    const auto finish = [&](bool ok) {
        job.ok = ok;
        std::scoped_lock lock{precompile_mutex};
        job.state = PrecompiledCompute::Done;
    };
    Shader::RuntimeInfo runtime_info{};
    runtime_info.Initialize(HwStage::Compute, SwStage::Compute);
    FillComputeRuntimeInfo(runtime_info, job.cs);
    const Shader::Backend::Bindings start{};
    // Translation and specialization read guest memory (code, resource tables) the game may have
    // reused since the scan: a fault abandons the job. Its partial objects are leaked then.
    {
        sigjmp_buf recover;
        if (sigsetjmp(recover, 0)) {
            runtime_fault_recover = nullptr;
            (void)job.program.release();
            (void)job.pools.release();
            if (job.ir) {
                new (&job.ir) std::optional<Shader::IR::Program>{}; // leaked with its pools
            }
            ++precompile_stats[4];
            finish(false);
            return;
        }
        runtime_fault_recover = &recover;
        const auto params = AmdGpu::GetParams(job.cs);
        job.program = std::make_unique<Program>(HwStage::Compute, SwStage::Compute, params);
        job.pools = compiler_pools.Acquire().first;
        if (VariantRecord::RecordOn()) {
            job.record = std::make_unique<VariantRecord::Inputs>(VariantRecord::Begin(
                job.program->info, params.code, runtime_info, start, 0));
        }
        RuntimeTranslations::Note(job.hash, true, 0, "precompile");
        job.ir.emplace(Shader::TranslateProgram(params.code, *job.pools, job.program->info,
                                                runtime_info, profile));
        if (job.record) {
            VariantRecord::End(*job.record, job.program->info, nullptr);
        }
        job.spec.emplace(job.program->info, runtime_info, profile, start);
        runtime_fault_recover = nullptr;
    }
    auto binding = start;
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, *job.ir, binding);
    if (job.record && VariantRecord::VerifyOn()) {
        VariantRecord::Verify(*job.record, profile, spv);
    }
    job.ir.reset();
    compiler_pools.Recycle(std::move(job.pools));
    const auto module =
        CompileSPV(EngineShaders::ModuleCode(job.program->info, spv), instance.GetDevice());
    job.spirv = std::move(spv);
    job.program->AddPermut(module, std::move(*job.spec));
    job.spec.reset();
    job.key.value = HashCombine(job.hash, 0);
    job.pipeline = std::make_unique<ComputePipeline>(
        instance, scheduler, desc_heap, profile,
        compute_pipeline_cache ? *compute_pipeline_cache : WorkerPipelineCache(), job.key,
        job.program->info, module, job.sdata, false);
    finish(true);
}

void PipelineCache::AdoptPrecompiled() {
    if (!precompile_ready.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    std::vector<std::shared_ptr<PrecompiledCompute>> done;
    {
        std::scoped_lock lock{precompile_mutex};
        for (auto it = precompile_jobs.begin(); it != precompile_jobs.end();) {
            if (it->second->state.load() == PrecompiledCompute::Done) {
                done.push_back(it->second);
                it = precompile_jobs.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& job : done) {
        Adopt(*job);
    }
}

void PipelineCache::Adopt(PrecompiledCompute& job) {
    if (!job.ok || !job.program) {
        return;
    }
    if (program_cache.contains(job.hash)) {
        // The GPU thread compiled it meanwhile.
        job.pipeline.reset();
        for (auto& module : job.program->modules) {
            instance.GetDevice().destroyShaderModule(module.module);
        }
        return;
    }
    auto& program = job.program;
    const u64 perm_hash = HashCombine(job.hash, 0);
    RegisterShaderBinary(std::move(job.spirv), job.hash, 0);
    // user_data pointed into the job's registers: refreshed by the next lookup.
    program->info.user_data = {};
    RegisterShaderMeta(program->info, program->modules[0].spec.fetch_shader_data,
                       program->modules[0].spec, perm_hash, 0, job.record.get());
    program->info_template = std::make_unique<Shader::Info>(program->info);
    {
        std::unique_lock lock{programs_mutex};
        program_cache.emplace(job.hash, std::move(program));
    }
    if (const auto [it, is_new] = compute_pipelines.try_emplace(job.key); is_new) {
        it.value() = std::move(job.pipeline);
        RegisterPipelineData(job.key, job.sdata);
        ++num_new_pipelines;
    }
    if (!job.waited) {
        ++precompile_stats[1];
    }
}

bool PipelineCache::TakePrecompiled(u64 hash) {
    std::shared_ptr<PrecompiledCompute> job;
    {
        std::unique_lock lock{precompile_mutex};
        const auto it = precompile_jobs.find(hash);
        if (it == precompile_jobs.end()) {
            return false;
        }
        job = it->second;
        u32 expected = PrecompiledCompute::Queued;
        if (job->state.compare_exchange_strong(expected, PrecompiledCompute::Cancelled)) {
            // Not started (the workers are busy): compiling it here is as fast as waiting.
            precompile_jobs.erase(hash);
            ++precompile_stats[3];
            return false;
        }
        if (job->state.load() != PrecompiledCompute::Done) {
            const auto start = std::chrono::steady_clock::now();
            precompile_cv.wait_for(lock, std::chrono::seconds{2}, [&] {
                return job->state.load() == PrecompiledCompute::Done;
            });
            precompile_wait_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - start).count());
            ++precompile_stats[2];
            job->waited = true;
            if (job->state.load() != PrecompiledCompute::Done) {
                return false; // compiled here; the job's result is dropped when adopted
            }
        }
        precompile_jobs.erase(hash);
    }
    Adopt(*job);
    return job->ok && program_cache.contains(hash);
}

bool PipelineCache::PrepareGraphicsPipeline(PipelineSelection& worker_sel) {
    // Tessellation stages read constant buffers from memory at selection time: not prepared.
    if (worker_sel.regs->stage_enable.hs_en) {
        return false;
    }
    return RefreshGraphicsKey(worker_sel) && !worker_sel.worker->failed;
}

const GraphicsPipeline* PipelineCache::TryPreparedPipeline(const PreparedDraw& prepared) {
    if (prepared.state.load(std::memory_order_acquire) != PreparedDraw::Ready ||
        prepared.reg_checksum != liverpool->gfx_reg_checksum) {
        return nullptr;
    }
    // Same registers; the stage programs and their flattened user data (which also covers
    // everything read from guest memory for the specialization) must match as well. This is
    // the per-stage work GetProgram does on the regular path.
    const auto& regs = liverpool->regs;
    for (u32 i = 0; i < prepared.num_stages; ++i) {
        const auto& stage = prepared.stages[i];
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(stage.hw_stage));
        if (!pgm || !pgm->Address<u32*>()) {
            return nullptr;
        }
        // (Not GetParams: its search for the shader's name reads the code from the start, for
        // every stage of every draw 6.5% of this thread. The worker says where the name is.)
        if (!AmdGpu::IsSameShader(*pgm, stage.pgm_base, stage.binary_info, stage.hash)) {
            return nullptr;
        }
        auto& info = const_cast<Program*>(stage.program)->info;
        info.pgm_base = stage.pgm_base;
        info.user_data = pgm->user_data;
        info.RefreshFlatBuf();
        if (info.flattened_ud_buf.size() != stage.flat_size ||
            std::memcmp(info.flattened_ud_buf.data(), stage.flat,
                        stage.flat_size * sizeof(u32)) != 0) {
            return nullptr;
        }
    }
    // gow3 21 Oct 2026 (GOW3_CPU_TRIMS=1): with the hash the worker computed (key_hash is 0 when
    // the switch is off).
    const auto it = prepared.key_hash ? graphics_pipelines.find(prepared.key, prepared.key_hash)
                                      : graphics_pipelines.find(prepared.key);
    if (it == graphics_pipelines.end() || it->second->Failed()) {
        return nullptr;
    }
    const GraphicsPipeline* pipeline = it->second.get();
    // gow3 10 Nov 2026 (from SpartanPort bc78995): the V# table is guest memory behind a
    // user-data pointer, so the checks above do not cover it. A worker that read the V#s before
    // the game rewrote the table chose the vertex shader's specialization (number class,
    // component selection) from stale V#s: such a draw takes the regular path, as without a
    // worker. ResolveVertexBuffers checks the V#s once more when the draw is recorded.
    const auto& fetch = pipeline->GetFetchShader();
    if (prepared.vertex.valid && fetch && fetch->attributes.size() == prepared.vertex.count &&
        StaleVsharpCheck() &&
        !fetch->SharpsUnchanged(pipeline->GetStage(SwStage::Vertex), prepared.vertex.buffers)) {
        NoteStaleVertexInputs();
        return nullptr;
    }
    return pipeline;
}

bool StaleVsharpCheck() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_STALE_VSHARP_CHECK");
        const bool value = !(env && env[0] == '0');
        if (!value) {
            std::printf("GPU: prepared V#s are used without checking them again "
                        "(GOW3_STALE_VSHARP_CHECK=0)\n");
        }
        return value;
    }();
    return on;
}

void NoteStaleVertexInputs() {
    static std::atomic<u64> stale{0};
    static std::atomic<s64> last_report{0};
    const u64 count = stale.fetch_add(1, std::memory_order_relaxed) + 1;
    const s64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 last = last_report.load(std::memory_order_relaxed);
    if ((last != 0 && now - last < 5000) ||
        !last_report.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
        return;
    }
    std::printf("Vertex inputs: %llu prepared draws in all had stale V#s and read them again\n",
                static_cast<unsigned long long>(count));
}

namespace {
// gow3 22 Oct 2026: GOW3_PREFETCH_PIPELINES=1 (PipelineCache::PrefetchGraphicsPipeline).
// gow3 26 Oct 2026: GOW3_PARALLEL_PIPELINES=1 (PipelineCache::SetPendingAllowed).
bool ParallelPipelines() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_PARALLEL_PIPELINES");
        const bool enabled = env && env[0] == '1';
        if (enabled) {
            std::printf("GPU: new graphics pipelines are built on the compiler threads, the draw "
                        "recording thread waiting for them (GOW3_PARALLEL_PIPELINES=1)\n");
            std::fflush(stdout);
        }
        return enabled;
    }();
    return on;
}

bool PrefetchPipelines() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_PREFETCH_PIPELINES");
        return env && env[0] == '1';
    }();
    return on;
}
} // namespace

void PipelineCache::PrefetchGraphicsPipeline(const PipelineSelection& worker_sel) {
    // Not before the GPU thread has seeded the compiler threads' pipeline caches (see
    // PrecompileCompute).
    if (!PrefetchPipelines() || !compiler || !worker_sel.worker ||
        !std::atomic_ref<bool>{worker_caches_seeded}.load(std::memory_order_acquire)) {
        return;
    }
    const u64 key_hash = std::hash<GraphicsPipelineKey>{}(worker_sel.graphics_key);
    // Each worker asks the shared set once per key: most draws use pipelines it has seen.
    thread_local std::unordered_set<u64> seen;
    if (!seen.insert(key_hash).second) {
        return;
    }
    {
        std::scoped_lock lock{prefetch_mutex};
        if (!prefetch_requested.insert(key_hash).second) {
            return;
        }
    }
    const auto drop = [&] {
        std::scoped_lock lock{prefetch_mutex};
        prefetch_requested.erase(key_hash);
    };
    const auto& worker = *worker_sel.worker;
    auto build = std::make_shared<AsyncGraphicsCompilation>();
    build->prefetch = true;
    build->selection = worker_sel;
    build->selection.regs = nullptr;
    build->selection.worker = nullptr;
    // The fetch shader and the vertex V#s are read from guest memory, which ahead of the GPU
    // thread may already be reused: a fault drops the request (the GPU thread builds it then).
    sigjmp_buf recover;
    if (sigsetjmp(recover, 0)) {
        runtime_fault_recover = nullptr;
        drop();
        return;
    }
    runtime_fault_recover = &recover;
    for (u32 i = 0; i < MaxShaderStages; ++i) {
        const auto* info = worker_sel.infos[i];
        if (!info) {
            continue;
        }
        // The published pipeline keeps the program's own Info, as one the GPU thread builds.
        const Shader::Info* live = nullptr;
        for (const auto& stage : worker.stages) {
            const auto found = worker.infos.find(stage.program);
            if (found != worker.infos.end() && &found->second == info) {
                live = &stage.program->info;
                break;
            }
        }
        if (!live) {
            runtime_fault_recover = nullptr;
            drop();
            return;
        }
        build->infos[i] = std::make_unique<Shader::Info>(*info);
        build->user_data[i].assign(info->user_data.begin(), info->user_data.end());
        build->infos[i]->user_data = build->user_data[i];
        build->selection.infos[i] = build->infos[i].get();
        build->fetch[i].Capture(*build->infos[i]);
        build->live_infos[i] = live;
    }
    runtime_fault_recover = nullptr;
    prefetch_stats[0].fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{prefetch_mutex};
    prefetch_inbox.push_back(std::move(build));
    prefetch_inbox_size.store(static_cast<u32>(prefetch_inbox.size()), std::memory_order_release);
}

const void* PipelineCache::TakePendingBuild() noexcept {
    const void* build = last_pending.get();
    last_pending.reset();
    return build;
}

std::span<const Shader::Info* const> PipelineCache::PendingStages(const void* build) {
    const auto& live = static_cast<const AsyncGraphicsCompilation*>(build)->live_infos;
    return {live.data(), live.size()};
}

const GraphicsPipeline* PipelineCache::WaitPending(const void* build) {
    auto& b = *static_cast<const AsyncGraphicsCompilation*>(build);
    while (!b.done.load(std::memory_order_acquire)) {
        Gow3Wait::Wait(b.done, false);
    }
    return b.ready;
}

void PipelineCache::ReleasePendingBuilds() {
    pending_keepalive.clear();
}

PipelineCache::PendingBuilds* PipelineCache::TakePendingBuilds() {
    return pending_keepalive.empty() ? nullptr
                                     : new PendingBuilds(std::exchange(pending_keepalive, {}));
}

void PipelineCache::DrainPrefetch() {
    if (prefetch_inbox_size.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::vector<std::shared_ptr<AsyncGraphicsCompilation>> requests;
    {
        std::scoped_lock lock{prefetch_mutex};
        requests.swap(prefetch_inbox);
        prefetch_inbox_size.store(0, std::memory_order_release);
    }
    for (size_t i = 0; i < requests.size(); ++i) {
        auto& build = requests[i];
        const auto& key = build->selection.graphics_key;
        if (graphics_pipelines.contains(key) || pending_graphics.contains(key) ||
            (!failed_graphics.empty() && failed_graphics.contains(key))) {
            continue;
        }
        // Half the compiler queue at most (as PrecompileCompute): the rest waits for a later draw.
        if (compiler->Depth() >= 32) {
            std::scoped_lock lock{prefetch_mutex};
            prefetch_inbox.insert(prefetch_inbox.end(), std::make_move_iterator(requests.begin() + i),
                                  std::make_move_iterator(requests.end()));
            prefetch_inbox_size.store(static_cast<u32>(prefetch_inbox.size()),
                                      std::memory_order_release);
            return;
        }
        const bool queued = build->job.Start(*compiler, [this, build] {
            FinishOnExit finish{*build};
            // Only the vertex stage uses fetch-shader guest pointers during pipeline construction.
            Shader::Gcn::ScopedFetchShaderSnapshot snapshot{build->fetch[u32(SwStage::Vertex)]};
            PhaseTimer compile{g_gow3_async_ns};
            // An assertion on this guess throws (the build fails; the draw compiles it itself).
            gow3_assert_throws = true;
            struct Reset {
                ~Reset() { gow3_assert_throws = false; }
            } reset;
            auto& s = build->selection;
            build->pipeline = std::make_unique<GraphicsPipeline>(
                instance, scheduler, desc_heap, profile, s.graphics_key,
                WorkerPipelineCache(), s.infos, s.runtime_infos,
                s.fetch_shader, s.modules, build->data, false);
            return build;
        });
        if (queued) {
            pending_graphics.emplace(key, build);
            prefetch_stats[1].fetch_add(1, std::memory_order_relaxed);
        }
    }
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params,
                                                           const PreparedDraw* prepared) {
    SeedWorkerCaches();
    PublishShaders();
    PublishGraphics();
    DrainPrefetch();
    PumpWarmUp();
    NoteWarmupOrder();
    const u64 tick = scheduler.CurrentTick();
    const auto used = [tick](const GraphicsPipeline* pipeline) {
        if (pipeline) {
            pipeline->last_use = tick;
        }
        return pipeline;
    };
    used_prepared = nullptr;
    if (prepared) {
        if (const auto* pipeline = TryPreparedPipeline(*prepared)) {
            used_prepared = prepared;
            return used(pipeline);
        }
    }
    last_pending.reset();
    sel.draw_indirect_params = params;
    sync_compile = SmallTargetDraw(liverpool->regs);
    struct SyncReset {
        bool& flag;
        ~SyncReset() {
            flag = false;
        }
    } sync_reset{sync_compile};
    if (!RefreshGraphicsKey(sel)) {
        if (sel.compilation_pending) {
            ++g_gow3_pending_draws;
        }
        return nullptr;
    }
    if (AsyncCompilation() && !sel.regs->stage_enable.hs_en && !EmulatorSettings.IsShaderCollect()) {
        const auto found = graphics_pipelines.find(sel.graphics_key);
        if (found != graphics_pipelines.end()) {
            return used(found->second->Failed() ? nullptr : found->second.get());
        }
        if (!pending_graphics.contains(sel.graphics_key) &&
            (failed_graphics.empty() || !failed_graphics.contains(sel.graphics_key)) &&
            compiler->HasCapacity()) {
            PhaseTimer capture{g_gow3_snapshot_ns};
            auto build = std::make_shared<AsyncGraphicsCompilation>();
            build->selection = sel;
            build->selection.regs = nullptr;
            build->live_infos = sel.infos;
            for (u32 i = 0; i < MaxShaderStages; ++i) {
                if (sel.infos[i]) {
                    build->infos[i] = std::make_unique<Shader::Info>(*sel.infos[i]);
                    build->user_data[i].assign(sel.infos[i]->user_data.begin(), sel.infos[i]->user_data.end());
                    build->infos[i]->user_data = build->user_data[i];
                    build->selection.infos[i] = build->infos[i].get();
                    build->fetch[i].Capture(*build->infos[i]);
                }
            }
            const bool queued = build->job.Start(*compiler, [this, build] {
                FinishOnExit finish{*build};
                // Only the vertex stage uses fetch-shader guest pointers during pipeline construction.
                Shader::Gcn::ScopedFetchShaderSnapshot snapshot{build->fetch[u32(SwStage::Vertex)]};
                PhaseTimer compile{g_gow3_async_ns};
                auto& s = build->selection;
                build->pipeline = std::make_unique<GraphicsPipeline>(
                    instance, scheduler, desc_heap, profile, s.graphics_key,
                    WorkerPipelineCache(),
                    s.infos, s.runtime_infos, s.fetch_shader, s.modules, build->data, false);
                return build;
            });
            if (queued) {
                pending_graphics.emplace(sel.graphics_key, std::move(build));
            }
        }
        ++g_gow3_pending_draws;
        return nullptr;
    }
    // gow3 26 Oct 2026 (GOW3_PARALLEL_PIPELINES=1): a new pipeline (or one building already) for a
    // draw the recording thread runs: built in the background, the draw carries the build. In
    // a new area the GPU thread compiled ~1,400 pipelines one after another (~77 ms each on a
    // laptop, up to 191 in one 8.7 s frame); now they build on the compiler threads at once.
    if (pending_allowed && ParallelPipelines() && compiler && !sel.regs->stage_enable.hs_en &&
        !EmulatorSettings.IsShaderCollect() && !graphics_pipelines.contains(sel.graphics_key)) {
        const auto pend = [&](std::shared_ptr<AsyncGraphicsCompilation> build) {
            pending_keepalive.push_back(build);
            last_pending = std::move(build);
            return nullptr;
        };
        if (const auto pending = pending_graphics.find(sel.graphics_key);
            pending != pending_graphics.end()) {
            return pend(pending.value());
        }
        if ((failed_graphics.empty() || !failed_graphics.contains(sel.graphics_key)) &&
            compiler->HasCapacity()) {
            auto build = std::make_shared<AsyncGraphicsCompilation>();
            build->selection = sel;
            build->selection.regs = nullptr;
            build->live_infos = sel.infos;
            for (u32 i = 0; i < MaxShaderStages; ++i) {
                if (sel.infos[i]) {
                    build->infos[i] = std::make_unique<Shader::Info>(*sel.infos[i]);
                    build->user_data[i].assign(sel.infos[i]->user_data.begin(),
                                               sel.infos[i]->user_data.end());
                    build->infos[i]->user_data = build->user_data[i];
                    build->selection.infos[i] = build->infos[i].get();
                    build->fetch[i].Capture(*build->infos[i]);
                }
            }
            const bool queued = build->job.Start(*compiler, [this, build] {
                FinishOnExit finish{*build};
                Shader::Gcn::ScopedFetchShaderSnapshot snapshot{build->fetch[u32(SwStage::Vertex)]};
                PhaseTimer compile{g_gow3_async_ns};
                auto& s = build->selection;
                build->pipeline = std::make_unique<GraphicsPipeline>(
                    instance, scheduler, desc_heap, profile, s.graphics_key,
                    WorkerPipelineCache(), s.infos, s.runtime_infos,
                    s.fetch_shader, s.modules, build->data, false);
                return build;
            }, true);
            if (queued) {
                pending_graphics.emplace(sel.graphics_key, build);
                return pend(std::move(build));
            }
        }
    }
    if (sync_compile || !pending_graphics.empty()) {
        // Queued in the background earlier (or by a worker's prefetch): waited for, not
        // compiled twice.
        if (const auto pending = pending_graphics.find(sel.graphics_key);
            pending != pending_graphics.end()) {
            const auto wait_started = std::chrono::steady_clock::now();
            const bool prefetched = pending.value()->prefetch;
            pending.value()->job.Wait();
            if (prefetched) {
                prefetch_stats[3].fetch_add(1, std::memory_order_relaxed);
                prefetch_wait_ns.fetch_add(
                    u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - wait_started)
                            .count()),
                    std::memory_order_relaxed);
            }
            PublishGraphics();
            if (const auto found = graphics_pipelines.find(sel.graphics_key);
                found != graphics_pipelines.end()) {
                return used(found->second->Failed() ? nullptr : found->second.get());
            }
        }
    }
    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    if (is_new) {
        if (PrefetchPipelines()) {
            // A key a worker had prepared for this very draw: the prefetch came too late.
            const bool known = prepared &&
                               prepared->state.load(std::memory_order_acquire) == PreparedDraw::Ready &&
                               prepared->key == sel.graphics_key;
            prefetch_stats[known ? 4 : 5].fetch_add(1, std::memory_order_relaxed);
        }
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
        CompileTimer timer{CompileTimer::GraphicsPipe};

        GraphicsPipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
            sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, false);

        RegisterPipelineData(sel.graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (sel.infos[stage]) {
                    auto& m = sel.modules[stage];
                    module_related_pipelines[m].emplace_back(sel.graphics_key);
                }
            }
        }
        sel.fetch_shader.reset();
    }
    return used(it->second->Failed() ? nullptr : it->second.get());
}

const ComputePipeline* PipelineCache::GetComputePipeline(bool indirect) {
    sel.indirect_dispatch = indirect;
    PublishShaders();
    PublishGraphics();
    DrainPrefetch();
    PumpWarmUp();
    NoteWarmupOrder();
    AdoptPrecompiled();
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);
        CompileTimer timer{CompileTimer::ComputePipe};

        ComputePipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       StoredPipelineCache(), compute_key,
                                                       *sel.infos[0],
                                                       sel.modules[0], sdata, false);
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = sel.modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
        // gow3 20 Oct 2026 (GitHub #95): a shader that keeps making pipeline variants is named
        // in the log. In 0.4.1 two effect shaders built ~10,000 compute pipelines over a
        // session (RAM and video memory rising, the frame rate falling); the port normally holds
        // ~30. Logged at 100, 1,000 and 10,000 variants of one shader.
        static std::unordered_map<u64, u32> variants_per_shader;
        const u64 shader = sel.infos[0]->pgm_hash;
        const u32 variants = ++variants_per_shader[shader];
        if (variants == 100 || variants == 1000 || variants == 10000) {
            std::printf("GPU: compute shader %016llx has built %u pipeline variants (far more than "
                        "usual: memory use grows with each; a log with this line helps)\n",
                        static_cast<unsigned long long>(shader), variants);
            std::fflush(stdout);
        }
        // What the next new variants were made for (their buffer V#s), to find what varies.
        if (variants > 100 && variants <= 106) {
            const auto& info = *sel.infos[0];
            std::string text;
            for (u32 i = 0; i < info.buffers.size() && i < 12; ++i) {
                const auto& desc = info.buffers[i];
                if (desc.IsSpecial()) {
                    continue;
                }
                const auto sharp = desc.GetSharp(info);
                text += fmt::format(" [{}{} {:#x} stride {} records {} fmt {}/{}]", i,
                                    desc.is_written ? "w" : "", sharp.base_address, sharp.GetStride(),
                                    sharp.num_records, u32(sharp.GetDataFmt()), u32(sharp.GetNumberFmt()));
            }
            std::printf("GPU: compute shader %016llx variant %u buffers:%s\n",
                        static_cast<unsigned long long>(shader), variants, text.c_str());
            std::fflush(stdout);
        }
    }
    it->second->last_use = scheduler.CurrentTick();
    return it->second.get();
}

bool PipelineCache::RefreshGraphicsKey(PipelineSelection& sel) {
    std::memset(&sel.graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;

    // gow3: a depth/stencil buffer that cannot affect the draw is not attached: on the PC a
    // smaller one would crop a full-screen pass (eltutz, vk_depth_stencil_state.h).
    const bool db_enabled = GetEffectiveDepthStencilState(regs).needs_attachment;

    key.z_format = db_enabled && regs.depth_buffer.DepthValid()
                       ? regs.depth_buffer.z_info.format
                       : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = db_enabled && regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // Only potentially animated G-buffer draws may use the extra motion attachment. The
    // ordinary stage variant is needed first to inspect the vertex shader's resources.
    bool motion_possible = false;
    {
        u32 bound = 0;
        for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
            bound += (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) ? 1 : 0;
        }
        // G-buffer passes that draw one target with the scene depth and write the
        // stencil (characters set bit 1); the rasterizer picks the character draws.
        const bool stencil_gbuffer = Shader::MotionVectors::stencil_gate && bound >= 1 &&
                                       regs.depth_control.stencil_enable &&
                                       regs.depth_control.depth_write_enable;
        motion_possible = Shader::MotionVectors::positions_address != 0 &&
                          (bound >= 5 || stencil_gbuffer) &&
                          !regs.color_buffers[Shader::MotionVectors::Output] &&
                          regs.depth_buffer.DepthValid() &&
                          regs.depth_buffer.NumSamples() == 1 && !regs.IsClipDisabled() &&
                          regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs;
    }
    sel.motion = false;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages(sel)) {
        return false;
    }
    if (motion_possible) {
        const auto* vs = sel.infos[static_cast<u32>(Shader::SwStage::Vertex)];
        if (vs && Shader::MotionVectors::stencil_gate) {
            sel.motion = true; // per draw (the stencil value it writes)
        } else if (vs) {
            // Shaders with a bone palette (motion_history.h). Small skeletons (weapons,
            // props) also include static world pieces: the rasterizer gives those
            // history only while their constants change.
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                if (buffer.Valid() && buffer.GetStride() == 16 &&
                    Motion::ClassifyBuffer(buffer.GetSize()) != Motion::BufferRole::Other) {
                    sel.motion = true;
                    break;
                }
            }
        }
        // GOW3_MOTION_SELECT_LOG=1: each G-buffer vertex shader once, with its buffer sizes
        // and the selection, to find animated models that the size rule leaves out.
        static const bool select_log = [] {
            const char* value = std::getenv("GOW3_MOTION_SELECT_LOG");
            return value && value[0] == '1';
        }();
        if (select_log && vs) {
            std::string sizes;
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                sizes += fmt::format(" {}/{}", buffer.GetSize(), buffer.GetStride());
            }
            static std::mutex log_mutex;
            static std::unordered_set<u64> logged;
            std::scoped_lock lock{log_mutex};
            if (logged.insert(vs->pgm_hash ^ std::hash<std::string>{}(sizes)).second) {
                std::printf("Motion select: vs %016llx %s, buffers (size/stride):%s\n",
                            static_cast<unsigned long long>(vs->pgm_hash),
                            sel.motion ? "ON " : "off", sizes.c_str());
            }
        }
        // Keep the old broad path available for visual A/B tests.
        static const bool all_motion = [] {
            const char* value = std::getenv("GOW3_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        if (all_motion) {
            sel.motion = true;
        }
        if (sel.motion && !RefreshGraphicsStages(sel)) {
            return false;
        }
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    if (sel.motion) {
        constexpr u32 mv = Shader::MotionVectors::Output;
        key.motion_vectors = 1;
        key.mrt_mask |= 1u << mv;
        key.num_color_attachments = mv + 1;
        auto& color_buffer = key.color_buffers[mv];
        color_buffer.data_format = AmdGpu::DataFormat::Format32_32_32_32;
        color_buffer.num_format = AmdGpu::NumberFormat::Float;
        color_buffer.swizzle = AmdGpu::IdentityMapping;
        key.write_masks[mv] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        key.color_samples[mv] = 1;
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages(PipelineSelection& sel) {
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;
    // gow3: a stage's fetch shader data is assigned to sel.fetch_shader in place (GetProgram),
    // not reset here and copied anew for every draw; it is reset only when no stage has one,
    // before it is read below and on every early return.
    struct FetchReset {
        PipelineSelection& sel;
        bool assigned = false;
        void Apply() {
            if (!assigned) {
                sel.fetch_shader.reset();
            }
        }
        ~FetchReset() {
            Apply();
        }
    } fetch_reset{sel};
    sel.compilation_pending = false;

    Shader::Backend::Bindings binding{};
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto params = AmdGpu::GetParams(*pgm);
        bool has_fetch = false;
        std::tie(sel.infos[stage_out_idx], sel.modules[stage_out_idx], has_fetch,
                 key.stage_hashes[stage_out_idx]) =
            GetProgram(sel, stage_in, stage_out, params, binding, sel.fetch_shader);
        if (!sel.infos[stage_out_idx]) {
            sel.compilation_pending = true;
            return false;
        }
        fetch_reset.assigned |= has_fetch;
        return true;
    };

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);
    if (sel.compilation_pending) {
        return false;
    }

    const auto* fs_info = sel.infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        if (sel.compilation_pending) {
            return false;
        }
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }

    fetch_reset.Apply();
    const auto* vs_info = sel.infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && sel.fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : sel.fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    bool has_fetch = false;
    std::tie(sel.infos[0], sel.modules[0], has_fetch, compute_key.value) =
        GetProgram(sel, HwStage::Compute, SwStage::Compute, cs_params, binding, sel.fetch_shader);
    if (!has_fetch) {
        sel.fetch_shader.reset();
    }
    return sel.infos[0] != nullptr;
}

/// gow3 (GOW3_VARIANT_RECORD): the inputs of the variant CompileModule translated last on this
/// thread, for the meta its caller registers next.
static thread_local std::optional<VariantRecord::Inputs> t_last_record;
static const VariantRecord::Inputs* TakeLastRecord(u64 hash, size_t perm_idx) {
    return t_last_record && t_last_record->hash == hash && t_last_record->permutation == perm_idx
               ? &*t_last_record
               : nullptr;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");
    CompileTimer timer{info.hw_stage == Shader::HwStage::Compute
                           ? (perm_idx ? CompileTimer::ComputeVariant : CompileTimer::ComputeShader)
                           : (perm_idx ? CompileTimer::GraphicsVariant : CompileTimer::GraphicsShader)};

    auto& record = t_last_record;
    record.reset();
    if (VariantRecord::RecordOn()) {
        record = VariantRecord::Begin(info, code, runtime_info, binding, perm_idx);
    }
    RuntimeTranslations::Note(info.pgm_hash, info.hw_stage == Shader::HwStage::Compute, perm_idx, "sync");
    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    if (record) {
        VariantRecord::End(*record, info, nullptr);
    }
    if (perm_idx == 0) {
        info.EnterStage(binding); // a new program (later permutations come placed)
    }
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    if (record && VariantRecord::VerifyOn()) {
        VariantRecord::Verify(*record, profile, spv);
    }
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice());
    } else {
        module = CompileSPV(EngineShaders::ModuleCode(info, spv), instance.GetDevice());
    }

    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    return module;
}

// gow3: see Result: copied in place, so the attribute vector keeps its allocation.
static bool AssignFetch(std::optional<Shader::Gcn::FetchShaderData>& to,
                        const std::optional<Shader::Gcn::FetchShaderData>& from) {
    if (!from) {
        return false;
    }
    if (to) {
        *to = *from;
    } else {
        to = *from;
    }
    return true;
}

PipelineCache::Result PipelineCache::GetProgram(PipelineSelection& sel, HwStage hw_stage,
                                                SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding,
                                                std::optional<Shader::Gcn::FetchShaderData>& fetch) {
    auto runtime_info = BuildRuntimeInfo(sel, hw_stage, sw_stage);
    if (sel.worker) {
        // gow3: draw-preparation worker: look up only, with the worker's own Info copy.
        auto& worker = *sel.worker;
        std::shared_lock lk{programs_mutex};
        const auto found_program = program_cache.find(params.hash);
        if (found_program == program_cache.end() || !found_program->second->info_template) {
            worker.failed = true;
            return {};
        }
        const Program* program = found_program->second.get();
        auto [it_info, new_info] = worker.infos.try_emplace(program, *program->info_template);
        auto& info = it_info->second;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        // The walk of resource tables and the fetch shader parse read guest memory through
        // pointers in the registers; ahead of the GPU thread that memory may already be
        // reused. A fault returns here (runtime_fault_recover) and the draw is left to the GPU
        // thread. A jump out of the specialization leaks its partial allocations (rare).
        sigjmp_buf recover;
        if (sigsetjmp(recover, 0)) {
            worker.failed = true;
            return {};
        }
        runtime_fault_recover = &recover;
        info.RefreshFlatBuf();
        info.EnterStage(binding);
        auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
        runtime_fault_recover = nullptr;
        const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
        if (it == program->modules.end()) {
            worker.failed = true;
            return {};
        }
        info.AddBindings(binding);
        const size_t perm_idx = std::distance(program->modules.begin(), it);
        worker.stages.push_back({program, params.hash, hw_stage, info.pgm_base,
                                 &info.flattened_ud_buf, params.binary_info});
        // (copied while the programs lock is held: the GPU thread may add permutations)
        return std::make_tuple(&info, it->module, AssignFetch(fetch, it->spec.fetch_shader_data),
                               HashCombine(params.hash, perm_idx));
    }

    auto it_pgm = program_cache.find(params.hash); // this thread is the only writer
    const bool compile_async = AsyncCompilation() && hw_stage != HwStage::Compute &&
                               !sel.regs->stage_enable.hs_en &&
                               !EmulatorSettings.IsShaderCollect();
    if (!compile_async && it_pgm != program_cache.end() && it_pgm->second->pending) {
        {
            PhaseTimer waiting{g_gow3_compile_wait_ns};
            const auto wait_start = std::chrono::steady_clock::now();
            it_pgm->second->pending->job.Wait();
            // gow3 diagnostics: the GPU thread waited for a shader a worker compiles.
            if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                           wait_start)
                                      .count();
                ms > 8.0) {
                std::printf("Slow shader wait: %.1f ms for %s shader %#llx (compiled by a worker)\n", ms,
                            hw_stage == HwStage::Compute ? "a compute" : "a graphics",
                            static_cast<unsigned long long>(params.hash));
            }
        }
        PublishShaders();
    }
    if (!compile_async && it_pgm != program_cache.end() && it_pgm->second->modules.empty() &&
        !it_pgm->second->compilation_failed) {
        std::unique_lock lock{programs_mutex};
        program_cache.erase(it_pgm);
        it_pgm = program_cache.end();
    }
    // gow3: a compute program the precompile scanner saw ahead: its worker's result.
    if (it_pgm == program_cache.end() && hw_stage == HwStage::Compute && TakePrecompiled(params.hash)) {
        it_pgm = program_cache.find(params.hash);
    }
    if (it_pgm == program_cache.end() && LoadStoredPermutations(params.hash, nullptr)) {
        it_pgm = program_cache.find(params.hash);
    }
    if (it_pgm == program_cache.end() && LibraryOnly::On()) {
        LibraryOnly::MissingProgram(params.hash, hw_stage);
        return {};
    }
    if (it_pgm == program_cache.end()) {
        auto new_program = std::make_unique<Program>(hw_stage, sw_stage, params);
        if (compile_async) {
            QueueShader(*new_program, hw_stage, sw_stage, params, runtime_info, binding, 0, true);
            std::unique_lock lock{programs_mutex};
            program_cache.emplace(params.hash, std::move(new_program));
            return {};
        }
        auto start = binding;
        const auto compile_start = std::chrono::steady_clock::now();
        const auto module =
            CompileModule(new_program->info, runtime_info, params.code, 0, binding);
        // gow3 diagnostics: a shader compiled on the GPU thread (compute shaders always are).
        if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                       compile_start)
                                  .count();
            ms > 8.0) {
            std::printf("Slow shader compile: %.1f ms for %s shader %#llx on the GPU thread\n", ms,
                        hw_stage == HwStage::Compute ? "a compute" : "a graphics",
                        static_cast<unsigned long long>(params.hash));
        }
        new_program->info.EnterStage(start); // as CompileModule placed it
        auto spec = Shader::StageSpecialization(new_program->info, runtime_info, profile, start);
        const auto perm_hash = HashCombine(params.hash, 0);

        RegisterShaderMeta(new_program->info, spec.fetch_shader_data, spec, perm_hash, 0,
                           TakeLastRecord(params.hash, 0));
        new_program->AddPermut(module, std::move(spec));
        new_program->info_template = std::make_unique<Shader::Info>(new_program->info);
        Program* program = new_program.get();
        {
            std::unique_lock lk{programs_mutex};
            program_cache.emplace(params.hash, std::move(new_program));
        }
        return std::make_tuple(&program->info, module,
                               AssignFetch(fetch, program->modules[0].spec.fetch_shader_data),
                               perm_hash);
    }

    auto& program = it_pgm.value();
    if (program->compilation_failed || (program->modules.empty() && program->pending)) {
        return {};
    }
    if (program->modules.empty() && LibraryOnly::On()) {
        LibraryOnly::MissingProgram(params.hash, hw_stage);
        return {};
    }
    if (program->modules.empty() && compile_async) {
        QueueShader(*program, hw_stage, sw_stage, params, runtime_info, binding, 0, true);
        return {};
    }
    if (!program->info_template) {
        // Programs loaded by the pipeline cache warm-up get their template on first use.
        std::unique_lock lk{programs_mutex};
        program->info_template = std::make_unique<Shader::Info>(program->info);
    }
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    info.RefreshFlatBuf();
    info.EnterStage(binding);
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    // gow3: consecutive draws of a program almost always use the same permutation.
    auto it = program->last_used < program->modules.size() &&
                      program->modules[program->last_used].spec == spec
                  ? program->modules.begin() + program->last_used
                  : std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (it != program->modules.end()) {
        program->last_used = std::distance(program->modules.begin(), it);
    }
    if (it == program->modules.end() && !program->pending && StoreCheckDue(*program)) {
        // Permutations the warm-up did not load may be stored.
        const size_t before = program->modules.size();
        LoadStoredPermutations(params.hash, program.get());
        if (program->modules.size() != before) {
            it = std::ranges::find(program->modules, spec, &Program::Module::spec);
            if (it != program->modules.end()) {
                program->last_used = std::distance(program->modules.begin(), it);
            }
            perm_idx = program->modules.size();
            perm_hash = HashCombine(params.hash, perm_idx);
        }
    }
    if (it == program->modules.end()) {
        if (program->pending || std::ranges::find(program->failed_permutations, spec) !=
                                    program->failed_permutations.end()) {
            if (LibraryOnly::On()) {
                LibraryOnly::Skipped();
            }
            return {};
        }
        VariantDiff::Note(params.hash, *program, spec);
        if (LibraryOnly::On()) {
            // Logged once: later lookups of this state stop at failed_permutations above (a
            // stored permutation listed later is still found first).
            LibraryOnly::MissingVariant(params.hash, hw_stage, program->modules.size());
            program->failed_permutations.push_back(std::move(spec));
            return {};
        }
        if (compile_async) {
            QueueShader(*program, hw_stage, sw_stage, params, runtime_info, binding, perm_idx, false,
                        std::move(spec));
            return {};
        }
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        module = CompileModule(new_info, runtime_info, params.code, perm_idx, binding);

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx,
                           TakeLastRecord(params.hash, perm_idx));
        std::unique_lock lk{programs_mutex};
        program->AddPermut(module, std::move(spec));
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    return std::make_tuple(&program->info, module,
                           AssignFetch(fetch, program->modules[perm_idx].spec.fetch_shader_data),
                           perm_hash);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    PublishShaders(true);
    PublishGraphics(true);
    std::optional<vk::ShaderModule> new_module{};
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan

namespace Vulkan {
std::string PipelineCache::DebugSizes() const {
    return std::format("{} graphics and {} compute pipelines, {} programs, {} pending compiles",
                       graphics_pipelines.size(), compute_pipelines.size(), program_cache.size(),
                       pending_graphics.size() + failed_graphics.size());
}
} // namespace Vulkan
