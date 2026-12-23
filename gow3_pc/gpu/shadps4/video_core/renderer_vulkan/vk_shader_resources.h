// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// gow3 22 Dec 2026 (native renderer plan, shader list from the game's files): what each listed
// shader variant reads and from where. A listed variant (vk_shader_list.h) carries the flattened
// resource tables its translation read; for a shader no session has recorded they have to be
// made up, so tools/tlou_static_list.py needs to know which table slot each dword comes from and
// which descriptors the shader builds from them. A tool, never on in play.
//
// GOW3_SHADER_RESOURCES=<file> (with GOW3_SHADER_PREP=1; GOW3_SHADER_LIST names the list): every
// listed variant is translated from the game's files, one text block per variant is written, and
// the program ends. Lines, all numbers hexadecimal:
//   V hash permutation stage flat-dwords spirv-hash spirv-words identity
//                             identity: a hash of the specialization the shader cache looks a
//                             variant up by (two variants with one identity: the second is dead)
//   E hash permutation reason
//   P dst:parent:offset ...   flat dword `dst` is dword `offset` of the table whose address is in
//                             flat dwords `parent`, `parent`+1 (below 10: user data register);
//                             offset * : computed by the shader
//   B, I, S   buffers, images, samplers: load mask, the 4/8 flat dwords (or - and the immediate),
//             use flags, then the specialization the descriptor gave (- when it is null)
//   A         vertex attributes of a fetch shader

#include <filesystem>

#include "video_core/renderer_vulkan/vk_shader_list.h"

namespace Shader {
struct Profile;
}

namespace Vulkan::ShaderResources {

/// GOW3_SHADER_RESOURCES, or null.
const char* OutputPath();

/// Writes the resources of `list`'s variants to `path`. False when the file cannot be written.
bool Dump(const ShaderList::List& list, const Shader::Profile& profile,
          const std::filesystem::path& path);

} // namespace Vulkan::ShaderResources
