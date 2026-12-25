// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>
#include <cstring>
#include <type_traits>

#include "common/types.h"
#include "shader_recompiler/ir/type.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/resource.h"

#include <boost/container/static_vector.hpp>

namespace Shader {

static constexpr u32 NUM_USER_DATA_REGS = 16;
static constexpr u32 NUM_IMAGES = 64;
static constexpr u32 NUM_BUFFERS = 40;
static constexpr u32 NUM_SAMPLERS = 16;
static constexpr u32 NUM_FMASKS = 8;

using SharpLocation = u16;

constexpr SharpLocation UNKNOWN_LOCATION = std::numeric_limits<u16>::max();

template <typename T>
struct SharpFetch {
    static constexpr std::size_t N = sizeof(T) / sizeof(u32);
    static_assert(N <= 8);

    std::array<u32, N> immediates;
    std::array<SharpLocation, N> offsets;
    u8 load_mask;

    bool operator==(const SharpFetch&) const = default;

    template <u32 num_dwords = N>
        requires(num_dwords <= N)
    constexpr bool Fetch(const u32* flatbuf, T* out) const {
        // gow3 (after DriveClub's #416): a sharp read whole from consecutive flat buffer dwords
        // is one copy.
        if constexpr (num_dwords == 4 || num_dwords == 8) {
            constexpr u8 full_mask = num_dwords == 8 ? u8{0xFF} : u8{0x0F};
            const u64 base = offsets[0];
            if (!std::is_constant_evaluated() && (load_mask & full_mask) == full_mask &&
                base <= 0xFFF7ull) {
                u64 lo;
                std::memcpy(&lo, offsets.data(), sizeof(lo));
                bool consecutive = lo == base * 0x0001000100010001ull + 0x0003000200010000ull;
                if constexpr (num_dwords == 8) {
                    u64 hi;
                    std::memcpy(&hi, offsets.data() + 4, sizeof(hi));
                    consecutive = consecutive &&
                                  hi == base * 0x0001000100010001ull + 0x0007000600050004ull;
                }
                if (consecutive) {
                    std::memcpy(out, flatbuf + base, num_dwords * sizeof(u32));
                    return true;
                }
            }
        }
        u8 mask = load_mask;
        for (u32 i = 0; i < num_dwords; i++) {
            if (offsets[i] == UNKNOWN_LOCATION) {
                return false;
            }
        }
        std::array<u32, num_dwords> out_dw;
        for (u32 i = 0; i < num_dwords; i++) {
            out_dw[i] = (mask & 1) ? flatbuf[offsets[i]] : immediates[i];
            mask >>= 1;
        }
        std::memcpy(out, out_dw.data(), sizeof(out_dw));
        return true;
    }
};

enum class SharpFetchPostOp : u8 {
    None,
    // For buffers
    BitwiseOrDw1WithImm,
    OffsetByProgramBase,
    // For images,
    ConvertCubeTo2DArray,
    // For samplers
    DisableAnisoIfSingleLod,
    ForceRepeatXyzClamp,
    ForceLastTexelXyClamp,
    ClearAnisoRatioAndThreshold,
};

enum class BufferType : u8 {
    Guest,
    Flatbuf,
    BdaPagetable,
    FaultBuffer,
    GdsBuffer,
    SharedMemory,
    ClipPlanes,
};

/// gow3 20 Oct 2026: set by the renderer: the bytes of [address, address + size) that are mapped
/// guest memory, counted from address.
inline u64 (*gpu_mapped_extent)(u64 address, u64 size) = nullptr;

/// gow3 20 Oct 2026: Naughty Dog's effect and crowd skinning compute shaders (cs 8f067540,
/// 7d7e7206) fetch V#s from table slots that hold floats for some effects (the
/// branches using them are not taken). BindBuffers binds those as null by this rule; they now
/// read as null for the specialization and the translation too. Their random strides and formats
/// made a new shader variant and compute pipeline each, built on the GPU thread: cs 8f067540 had
/// 1,177 variants in our cache, and a frame building 465 of them took 9 s on a laptop (GitHub
/// #71). GOW3_EFFECT_SHARP_FILTER=0: the old specialization (binding unchanged either way).
/// 20 Oct 2026 night: cs 0c936dd6 of the same family too (a laptop, 15 min of play: its
/// unmapped 1-3 GB V#s, already bound as null, made 100+ variants, frames up to 0.9 s).
inline bool IsEffectShader(u64 pgm_hash) {
    return pgm_hash == 0x8f067540 || pgm_hash == 0x7d7e7206 || pgm_hash == 0x0c936dd6;
}

/// 20 Oct 2026 night: for every shader, not only the effect family. A list of shaders let the
/// next one through (cs 0c936dd6, 100+ variants on the laptop): any V# BindBuffers binds as null
/// (reaching past mapped memory other than an unbounded raw buffer, or spanning 1 GiB) now reads
/// as null for the specialization and the translation as well, so garbage in a table slot can
/// never make a new variant. Only odd-looking V#s (unaligned base, stride of 8 KiB or more, over
/// 64 MiB: all the garbage seen so far) pay for the mapping lookup; the effect family keeps its
/// stricter rule (odd = garbage, mapped or not).
inline bool IsGarbageEffectBuffer(u64 pgm_hash, const AmdGpu::Buffer& buffer) {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_EFFECT_SHARP_FILTER");
        return !(env && env[0] == '0');
    }();
    const u64 size = buffer.GetSize();
    if (!enabled || buffer.base_address == 0 || size == 0) {
        return false;
    }
    const bool odd =
        (buffer.base_address & 3) != 0 || buffer.stride >= 8192 || size > (u64{64} << 20);
    if (IsEffectShader(pgm_hash)) {
        if (odd) {
            return true;
        }
    } else if (!odd) {
        return false;
    }
    if (!gpu_mapped_extent) {
        return false;
    }
    const u64 mapped = gpu_mapped_extent(buffer.base_address, size);
    return mapped >= (u64{1} << 30) || (mapped != size && buffer.num_records < 0xFFFF0000u);
}

/// gow3 22 Dec 2026 (native renderer plan, N1; GOW3_RUNTIME_STRIDES=0: off): a vertex shader
/// reads the stride of a buffer it indexes (MUBUF/MTBUF idxen) from the buffer's V# in the flat
/// buffer while it runs, instead of having it written into its code. With the stride in the
/// code it was part of the specialization, and every vertex layout a shader met was a
/// translation of its own: 49 of the 193 variants translated during play at the university and
/// 8 of the 16 on the walk route (21 Dec 2026).
inline bool RuntimeVertexStrides() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_RUNTIME_STRIDES");
        return !(env && env[0] == '0');
    }();
    return on;
}

struct BufferResource {
    SharpFetch<AmdGpu::Buffer> sharp_fetch{};
    IR::Type used_types{};
    BufferType buffer_type{};
    bool is_written{};
    bool is_formatted{};
    SharpFetchPostOp post_op{};
    /// gow3 6 Dec 2026 (ConstBufferUniform): read by scalar constant loads (s_buffer_load,
    /// ReadConstBuffer) / accessed in a way a uniform block cannot serve (all but reads of whole
    /// dwords and typed reads, since 24 Dec 2026).
    bool has_const_read{};
    bool has_other_read{};
    u32 post_op_dw1_mask{};
    /// gow3: bytes from a record's start that this shader's accesses can reach (constant offsets
    /// plus access size); 0: none seen, ~0u: unknown (a VGPR offset, a format from the V#).
    /// Lets the barrier tracker use the bytes a strided buffer really covers.
    u32 access_extent{};

    bool IsSpecial() const noexcept {
        return buffer_type != BufferType::Guest;
    }

    /// gow3 22 Dec 2026: the flat buffer dword that holds dword 1 of the V# (base address high
    /// bits, stride, swizzle bits) when the V# is read from memory there; 0 when that dword is
    /// written into the shader's code.
    u32 StrideDword() const noexcept {
        if (buffer_type != BufferType::Guest || !(sharp_fetch.load_mask & 2)) {
            return 0;
        }
        const u32 dword = sharp_fetch.offsets[1];
        return dword == UNKNOWN_LOCATION ? 0 : dword;
    }

    /// StrideDword for a buffer whose stride the shader reads while it runs (RuntimeVertexStrides);
    /// 0: the stride is written into the code and is part of the specialization.
    u32 RuntimeStrideDword(HwStage stage) const noexcept {
        return stage == HwStage::Vertex && RuntimeVertexStrides() ? StrideDword() : 0;
    }

    /// gow3: declared and bound as a uniform buffer (FlatbufUniform, ConstBufferUniform).
    bool IsUniform() const noexcept {
        if (is_written || !FlatbufUniform()) {
            return false;
        }
        return buffer_type == BufferType::Flatbuf ||
               (ConstBufferUniform() && buffer_type == BufferType::Guest && has_const_read &&
                !has_other_read);
    }

    constexpr AmdGpu::Buffer GetSharp(const auto& info) const noexcept {
        AmdGpu::Buffer buffer;
        if (!sharp_fetch.Fetch(info.FlatUserData().data(), &buffer)) {
            return AmdGpu::Buffer::Null();
        }
        if (post_op == SharpFetchPostOp::BitwiseOrDw1WithImm) {
            reinterpret_cast<u32*>(&buffer)[1] |= post_op_dw1_mask;
        } else if (post_op == SharpFetchPostOp::OffsetByProgramBase) {
            buffer.base_address += info.ProgramBase();
        }
        if (!buffer.Valid() || IsGarbageEffectBuffer(info.pgm_hash, buffer)) {
            return AmdGpu::Buffer::Null();
        }
        return buffer;
    }
};
using BufferResourceList = boost::container::static_vector<BufferResource, NUM_BUFFERS>;

enum class MipStorageFallbackMode : u16 {
    None,
    DynamicIndex,
    ConstantIndex,
};

struct ImageResource {
    SharpFetch<AmdGpu::Image> sharp_fetch{};
    bool is_depth{};
    bool is_atomic{};
    bool is_array{};
    bool is_written{};
    bool is_r128{};
    /// gow3: read other than by normalized sampling without offsets (texel loads, size
    /// queries, offsets): needs the native-size image, not a reduced scene proxy.
    bool needs_native{};
    u8 constant_mip_index{};
    MipStorageFallbackMode mip_fallback_mode{};
    SharpFetchPostOp post_op{};

    constexpr AmdGpu::Image GetSharp(const auto& info) const noexcept {
        AmdGpu::Image image{};
        if (!Fetch(info.FlatUserData().data(), &image)) {
            return AmdGpu::Image::Null(is_depth);
        }
        if (post_op == SharpFetchPostOp::ConvertCubeTo2DArray) {
            image.type = u64(AmdGpu::ImageType::Color2DArray);
            image.depth = (image.depth + 1) * 6 - 1;
        }
        // gow3: garbage T#s (resource table slots holding other data for this draw: treasure
        // effects) stop the decoders: reserved tile modes and swizzles, inverted
        // mip ranges. Such slots are not sampled by the shader; a null image keeps it safe.
        const auto reserved_swizzle = [](u64 sel) { return sel == 2 || sel == 3; };
        if (!image.Valid() || image.tiling_index > 26 || image.last_level < image.base_level ||
            reserved_swizzle(image.dst_sel_x) || reserved_swizzle(image.dst_sel_y) ||
            reserved_swizzle(image.dst_sel_z) || reserved_swizzle(image.dst_sel_w)) {
            image = AmdGpu::Image::Null(is_depth);
        } else if (is_depth) {
            const auto data_fmt = image.GetDataFmt();
            if (data_fmt != AmdGpu::DataFormat::Format16 &&
                data_fmt != AmdGpu::DataFormat::Format32) {
                image = AmdGpu::Image::Null(true);
            }
        }
        return image;
    }

    constexpr bool Fetch(const u32* flatbuf, AmdGpu::Image* out) const {
        if (!is_r128) {
            // Fetch full 8 byte T#
            return sharp_fetch.Fetch(flatbuf, out);
        }
        // Fetch r128 T# and fix pitch
        if (!sharp_fetch.Fetch<4>(flatbuf, out)) {
            return false;
        }
        out->pitch = out->width;
        return true;
    }

    u32 NumBindings(const auto& info) const {
        const AmdGpu::Image tsharp = GetSharp(info);
        return (mip_fallback_mode == MipStorageFallbackMode::DynamicIndex)
                   ? (tsharp.last_level - tsharp.base_level + 1)
                   : 1;
    }
};

/// gow3 28 Nov 2026 (The Last of Us Remastered, puddle reflections showed the cube's edges and
/// corner): a cube map only sampled (no texel loads, size queries, offsets or writes) is read
/// through a Vulkan cube view, which filters across faces like GCN; the shader turns the face
/// coordinates the game computed back into a direction. Others stay 2D arrays of their faces.
/// GOW3_CUBE_VIEWS=0: every cube map as a 2D array (as before); =1 forces the views on.
/// gow3 7 Dec 2026: off by default on AMD GCN up to GFX8 (Polaris: RX 470-590, Tonga, Fiji and
/// older); two RX 580 players saw reflections as green noise since 0.6.4, 0.6.0 was fine. The
/// renderer sets CubeViewsDefault() before any shader or image is made (vk_pipeline_cache.cpp).
inline bool& CubeViewsDefault() {
    static bool on = true;
    return on;
}
inline bool CubeViewsOn() {
    static const char* const env = std::getenv("GOW3_CUBE_VIEWS");
    return env && env[0] ? env[0] != '0' : CubeViewsDefault();
}

inline bool SampledAsCube(const AmdGpu::Image& image, const ImageResource& desc) {
    return CubeViewsOn() && image.IsCube() && !desc.is_written && !desc.is_atomic &&
           !desc.needs_native && !desc.is_r128;
}
using ImageResourceList = boost::container::static_vector<ImageResource, NUM_IMAGES>;

struct SamplerResource {
    SharpFetch<AmdGpu::Sampler> sharp_fetch{};
    SharpFetchPostOp post_op{};
    SharpLocation post_op_tsharp_dw3_off{};
    bool is_depth{};

    constexpr AmdGpu::Sampler GetSharp(const auto& info) const noexcept {
        AmdGpu::Sampler sampler{};
        sharp_fetch.Fetch(info.FlatUserData().data(), &sampler);
        if (post_op == SharpFetchPostOp::DisableAnisoIfSingleLod) {
            const u32 tsharp_dw3 = info.FlatUserData()[post_op_tsharp_dw3_off];
            if (((tsharp_dw3 >> 12) & 0xff) == 0) {
                sampler.max_aniso.Assign(AmdGpu::AnisoRatio::One);
            }
        } else if (post_op == SharpFetchPostOp::ForceRepeatXyzClamp) {
            sampler.clamp_x.Assign(AmdGpu::ClampMode::Wrap);
            sampler.clamp_y.Assign(AmdGpu::ClampMode::Wrap);
            sampler.clamp_z.Assign(AmdGpu::ClampMode::Wrap);
        } else if (post_op == SharpFetchPostOp::ForceLastTexelXyClamp) {
            sampler.clamp_x.Assign(AmdGpu::ClampMode::ClampLastTexel);
            sampler.clamp_y.Assign(AmdGpu::ClampMode::ClampLastTexel);
            sampler.clamp_z.Assign(AmdGpu::ClampMode::Wrap);
        } else if (post_op == SharpFetchPostOp::ClearAnisoRatioAndThreshold) {
            sampler.max_aniso.Assign(AmdGpu::AnisoRatio::One);
            sampler.aniso_threshold.Assign(0);
        }
        return sampler;
    }
};
using SamplerResourceList = boost::container::static_vector<SamplerResource, NUM_SAMPLERS>;

struct FMaskResource {
    SharpLocation sharp_idx;

    constexpr AmdGpu::Image GetSharp(const auto& info) const noexcept {
        return info.template ReadUdSharp<AmdGpu::Image>(sharp_idx);
    }
};
using FMaskResourceList = boost::container::static_vector<FMaskResource, NUM_FMASKS>;

struct PushData {
    static constexpr u32 XOffsetIndex = 0;
    static constexpr u32 YOffsetIndex = 1;
    static constexpr u32 XScaleIndex = 2;
    static constexpr u32 YScaleIndex = 3;
    static constexpr u32 UdRegsIndex = 4;
    static constexpr u32 BufOffsetIndex = UdRegsIndex + NUM_USER_DATA_REGS / 4;
    static constexpr u32 MotionParamIndex = BufOffsetIndex + NUM_BUFFERS / 16 + 1;
    static constexpr u32 SceneSizeIndex = MotionParamIndex + 1;

    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    std::array<u32, NUM_USER_DATA_REGS> ud_regs;
    std::array<u8, NUM_BUFFERS> buf_offsets;
    u32 motion_param; ///< gow3: object motion parameter index (0: off)
    u32 scene_size; ///< reduced width | height << 16; zero means native pixel coordinates

    void AddOffset(u32 binding, u32 offset) {
        ASSERT(offset < 256 && binding < buf_offsets.size());
        buf_offsets[binding] = offset;
    }
};
static_assert(sizeof(PushData) <= 128,
              "PushData size is greater than minimum size guaranteed by Vulkan spec");

} // namespace Shader
