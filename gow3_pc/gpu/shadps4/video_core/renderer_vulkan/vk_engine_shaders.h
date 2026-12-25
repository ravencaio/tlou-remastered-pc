// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// gow3 24 Dec 2026 (native renderer plan, S2): the game's own (engine) shaders written again for a
// PC card, in host_shaders/, in place of their translation. Each is used only when its bindings
// are declared the same way by the translated shader; otherwise the translation runs, with a log
// line. GOW3_ENGINE_SHADERS=0: always the translations.

#include <span>
#include "common/types.h"

namespace Shader {
struct Info;
}

namespace Vulkan::EngineShaders {

/// The SPIR-V to create this program's module from: the port's shader, or the translation.
std::span<const u32> ModuleCode(const Shader::Info& info, std::span<const u32> translated);

} // namespace Vulkan::EngineShaders
