// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <span>

#include "common/types.h"
#include "video_core/amdgpu/pm4_cmds.h"

namespace Vulkan {
class Rasterizer;
}

namespace AmdGpu {

/// A compute queue's RELEASE_MEM, as the draw recording thread gets it.
struct ComputeRelease {
    PM4CmdReleaseMem packet;
    u32 pipe_id;
};

/// Writes the labels of releases that follow each other in the stream, in order (liverpool.cpp).
void RunComputeReleases(Vulkan::Rasterizer& rasterizer, std::span<const ComputeRelease> releases);

} // namespace AmdGpu
