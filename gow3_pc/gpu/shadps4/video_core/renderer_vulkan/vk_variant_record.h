// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// gow3 6 Dec 2026 (shader preparation, step 1): the inputs of one shader translation, recorded
// while it runs, so the same variant can be translated again without the game's memory: the
// shader code, its user data registers, the resource tables the SRT walker flattened, the parsed
// fetch shader with its vertex buffer descriptors, the stage's runtime info and the first
// bindings. GOW3_VARIANT_VERIFY=1 translates every recorded variant a second time from these
// inputs alone and compares the SPIR-V with the real translation (an identical binary means the
// record is complete). Idea and design from the Uncharted port's shader preparation
// (Mevlock/uncharted_pc-dev, docs/SHADER_PREPARATION.md).

#include <array>
#include <optional>
#include <span>
#include <vector>

#include "common/types.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/params.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/specialization.h"

namespace Shader {
struct Profile;
} // namespace Shader

namespace Serialization {
struct Archive;
}

namespace Vulkan::VariantRecord {

struct Inputs {
    u64 hash{};
    Shader::HwStage hw_stage{};
    Shader::SwStage sw_stage{};
    size_t permutation{};
    std::vector<u32> code;
    std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data{};
    std::vector<u32> flat; ///< the flattened user data the translation ended with
    Shader::RuntimeInfo runtime{};
    std::vector<u32> geometry_code; ///< runtime.hw.gs.vs_copy
    Shader::Backend::Bindings binding{};
    Shader::Gcn::FetchShaderSnapshot fetch; ///< fetch.info is not kept
};

/// GOW3_VARIANT_VERIFY=1.
bool VerifyOn();
/// Inputs are recorded (GOW3_VARIANT_RECORD=1, or GOW3_VARIANT_VERIFY=1) and stored in the shader
/// metas as a trailing record.
bool RecordOn();

/// Starts the trailing meta record ("GVIN"): a u32 byte count, then the inputs.
inline constexpr u32 RecordMagic = 0x4e495647u;
/// Appends the record (magic included).
void Write(Serialization::Archive& ar, const Inputs& inputs);
/// Reads a record after its magic; `inputs` null skips it. False when it is cut short.
bool Read(Serialization::Archive& ar, Inputs* inputs);

/// The record without its shader code, for a shipped shader list (vk_shader_list.h): the code's
/// length in dwords only (the code comes from the game's files, vk_shader_locations.h).
void WriteListed(Serialization::Archive& ar, const Inputs& inputs);
/// Reads a WriteListed record: `inputs.code` stays empty, `code_words` is its length.
bool ReadListed(Serialization::Archive& ar, Inputs& inputs, u32& code_words);

/// Before a translation: what it starts from (it changes `runtime` and `info`).
Inputs Begin(const Shader::Info& info, std::span<const u32> code, const Shader::RuntimeInfo& runtime,
             const Shader::Backend::Bindings& binding, size_t permutation);
/// After the translation: the flattened user data it produced and the fetch shader it read
/// (`fetch`: a snapshot the caller already took, else one is taken from guest memory now).
void End(Inputs& inputs, const Shader::Info& info, const Shader::Gcn::FetchShaderSnapshot* fetch);

/// Translates the variant again from `inputs` alone and compares with `spv` (counted, mismatches
/// reported). Any thread.
void Verify(const Inputs& inputs, const Shader::Profile& profile, std::span<const u32> spv);

/// What a replay also gives for the shader cache (the shader preparation writes the metas a
/// session would): the translation's info and the stage specialization made from it.
struct Replayed {
    std::optional<Shader::Info> info;
    std::optional<Shader::StageSpecialization> spec; ///< spec.info points at `info`
};

/// Translates from `inputs` alone (no guest memory). Empty with `error` set when it cannot.
std::vector<u32> Replay(const Inputs& inputs, const Shader::Profile& profile, const char*& error,
                        Replayed* replayed = nullptr);

} // namespace Vulkan::VariantRecord
