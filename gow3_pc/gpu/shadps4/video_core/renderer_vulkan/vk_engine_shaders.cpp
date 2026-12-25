// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include "shader_recompiler/info.h"
#include "video_core/host_shaders/dof_blur_horizontal_comp.h"
#include "video_core/host_shaders/dof_blur_vertical_comp.h"
#include "video_core/renderer_vulkan/vk_engine_shaders.h"
#include "video_core/renderer_vulkan/vk_volumetric_light.h"

namespace Vulkan::EngineShaders {

namespace {

struct Replacement {
    u64 hash; // of the game's shader (update 1.11)
    std::span<const u32> code;
    const char* what;
    std::atomic<u32> reported{}; // bit 0: used, bit 1: does not fit
};
Replacement Replacements[] = {
    {0x1c79578bULL, DOF_BLUR_HORIZONTAL_COMP, "depth of field blur, across"},
    {0x0506b946ULL, DOF_BLUR_VERTICAL_COMP, "depth of field blur, down"},
};

bool On() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_ENGINE_SHADERS");
        return !(env && env[0] == '0');
    }();
    return on;
}

} // namespace

std::span<const u32> ModuleCode(const Shader::Info& info, std::span<const u32> translated) {
    if (On()) {
        for (auto& ours : Replacements) {
            if (info.pgm_hash != ours.hash) {
                continue;
            }
            // (They read the game's constants from a uniform block: Shader::ConstBufferUniform.)
            const bool fits = VolumetricLight::InterfaceFits(translated, ours.code);
            const u32 bit = fits ? 1 : 2;
            if (!(ours.reported.fetch_or(bit) & bit)) {
                std::printf("Engine shader %08llx (%s): %s\n",
                            static_cast<unsigned long long>(ours.hash), ours.what,
                            fits ? "the port's" : "other bindings than the port's, as translated");
                std::fflush(stdout);
            }
            return fits ? ours.code : translated;
        }
    }
    return VolumetricLight::ModuleCode(info, translated);
}

} // namespace Vulkan::EngineShaders
