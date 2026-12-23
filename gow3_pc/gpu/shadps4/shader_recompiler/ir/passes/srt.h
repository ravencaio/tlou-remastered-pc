// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include <boost/container/set.hpp>
#include <boost/container/small_vector.hpp>
#include "common/types.h"

namespace Serialization {
struct Archive;
}

namespace Shader {

using PFN_SrtWalker = void PS4_SYSV_ABI (*)(const u32* /*user_data*/, u32* /*flat_dst*/);
PFN_SrtWalker RegisterWalkerCode(const u8* ptr, size_t size);

/// gow3 7 Dec 2026: while one is alive on a thread, the walkers that thread generates or
/// registers go to a buffer of its own, reused once the outermost scope ends, instead of the
/// shared code buffer (32 MB, never freed). For walkers that never run and are only serialized:
/// variant replays (the variant check, the shader preparation) and metas read for a check. In the
/// shared buffer they filled it after about 13,000 metas, and every later one threw.
class ScratchWalkerScope {
public:
    ScratchWalkerScope();
    ~ScratchWalkerScope();
    ScratchWalkerScope(const ScratchWalkerScope&) = delete;
    ScratchWalkerScope& operator=(const ScratchWalkerScope&) = delete;
};

/// gow3 22 Dec 2026 (vk_shader_resources.h): where a flat buffer dword comes from.
struct SrtPath {
    static constexpr u32 Computed = ~0u;
    u16 dst;    ///< the flat buffer dword
    u16 parent; ///< the flat buffer dword holding the low half of the table's address
    u32 offset; ///< the dword read in that table; Computed: known only when the shader runs
};
/// While set, every walker this thread generates lists the dwords it copies here.
inline thread_local std::vector<SrtPath>* g_srt_paths = nullptr;

struct PersistentSrtInfo {
    // Special case when fetch shader uses step rates.
    struct SrtSharpReservation {
        u32 sgpr_base;
        u32 dword_offset;
        u32 num_dwords;
    };

    PFN_SrtWalker walker_func{};
    size_t walker_func_size{};
    u32 flattened_bufsize_dw = 16; // NumUserDataRegs

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

} // namespace Shader
