// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// gow3 6 Dec 2026 (shader preparation): the shader list shipped with the port
// (gow3_pc/shaders/tlou_shader_list.bin, see the README there). It holds
// what a play session left in the shader cache, minus anything of the game's: each shader
// variant's translation inputs without the shader code (vk_variant_record.h WriteListed), the
// pipeline keys (draw state and the variants they combine) and the order the pipelines were
// first used in. At the first start the port translates every listed variant from the player's
// own game files (vk_shader_locations.h) and writes the shader cache a session would have
// (PipelineCache::PrepareShaders); the warm-up and the precompile then build the pipelines.
//
// File: "GSHL", u32 version, u64 layout (the build's record and key layouts: a list made by
// another layout is not read), u64 payload bytes, then the payload compressed with zlib:
// u32 count + per variant (u32 bytes + record), u32 count + per pipeline key (u16 name bytes +
// name + u32 bytes + key blob), u32 bytes + the warm-up order blob.

#include <filesystem>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_variant_record.h"

namespace Vulkan::ShaderList {

struct Listed {
    VariantRecord::Inputs inputs; ///< inputs.code empty
    u32 code_words{};
};

struct List {
    std::vector<Listed> variants;
    std::vector<std::pair<std::string, std::vector<u8>>> keys; ///< PipelineKey blobs by name
    std::vector<u8> warmup_order;                              ///< the "warmup-order" blob
};

bool Write(const std::filesystem::path& path, const List& list, u64 layout);

/// False with `error` set when it cannot be read or another layout made it. `id`: a hash of the
/// file (a cache prepared from it keeps it).
bool Read(const std::filesystem::path& path, u64 layout, List& list, u64& id, std::string& error);

} // namespace Vulkan::ShaderList
