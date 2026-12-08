// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// gow3 6 Dec 2026 (shader preparation, step 3): the shader code of The Last of Us read from the
// player's own game files, so a recorded variant (vk_variant_record.h) can be translated before
// the game loads its shader. A shader location index (tools/tlou_shader_locations.py) says where
// each shader is: a PSARC of the game (by its guest path, so the update's patch.psarc comes
// through the update overlay), the entry in its table of contents, the code's offset and length,
// and the footer's offset (checked: "OrbShdr", the hash, the length). The index also lists what
// the game changes in a pixel shader's code when it loads it (MIMG dword0 bit 0, image_load_mip
// into image_load), applied here, and the render-size literals are written for the port's render
// size (render_size_literals.h). No game code is stored anywhere but in the game's files.

#include <string>
#include <vector>

#include "common/types.h"

namespace Vulkan::ShaderLocations {

/// The index: GOW3_SHADER_LOCATIONS=<file>, else shader_locations_CUSA00552.txt in
/// ShippedShaderFolder(); loaded the first time. False without one or when it cannot be read.
bool Available();

/// How many shaders the index lists.
size_t Count();

/// The code of a shader as the game would run it, read from the game's files. Empty, with
/// `error` set, when the index does not list it or the files do not hold it there.
std::vector<u32> Code(u64 hash, const char*& error);

} // namespace Vulkan::ShaderLocations
