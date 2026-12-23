// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <xxhash.h>

#include "common/hash.h"
#include "common/thread.h"
#include "shader_recompiler/ir/passes/srt.h"
#include "shader_recompiler/profile.h"
#include "video_core/renderer_vulkan/vk_shader_locations.h"
#include "video_core/renderer_vulkan/vk_shader_resources.h"

namespace Vulkan::ShaderResources {

namespace {
template <typename Fetch>
void Sources(std::string& out, const Fetch& fetch) {
    out += fmt::format(" {:x}", fetch.load_mask);
    for (size_t i = 0; i < fetch.offsets.size(); ++i) {
        if (fetch.load_mask >> i & 1) {
            out += fmt::format(" {:x}", fetch.offsets[i]);
        } else {
            out += fmt::format(" -{:x}", fetch.immediates[i]);
        }
    }
}

u32 Swizzle(const AmdGpu::CompMapping& map) {
    return u32(map.r) | u32(map.g) << 4 | u32(map.b) << 8 | u32(map.a) << 12;
}

std::string Describe(const ShaderList::Listed& listed, const std::vector<u32>& code,
                     const Shader::Profile& profile) {
    const auto failed = [&](const char* why) {
        return fmt::format("E {:x} {:x} {}\n", listed.inputs.hash, listed.inputs.permutation, why);
    };
    if (code.empty()) {
        return failed("no code");
    }
    VariantRecord::Inputs inputs = listed.inputs;
    inputs.code = code;
    std::vector<Shader::SrtPath> paths;
    Shader::g_srt_paths = &paths;
    const char* why = nullptr;
    VariantRecord::Replayed made;
    const auto spv = VariantRecord::Replay(inputs, profile, why, &made);
    Shader::g_srt_paths = nullptr;
    if (spv.empty() || !made.spec) {
        return failed(why ? why : "no translation");
    }
    const auto& info = *made.info;
    const auto& spec = *made.spec;
    std::string out;
    u32 binding = 0;
    for (size_t i = 0; i < info.buffers.size(); ++i, ++binding) {
        const auto& desc = info.buffers[i];
        const auto& s = spec.buffers[i];
        out += fmt::format("B {:x}", u32(desc.buffer_type));
        Sources(out, desc.sharp_fetch);
        out += fmt::format(" {:x}{:x} {:x}", u32(desc.is_formatted), u32(desc.is_written),
                           u32(desc.post_op));
        out += spec.bitset[binding]
                   ? fmt::format(" {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x}\n", u32(s.stride),
                                 u32(s.runtime_stride), u32(s.swizzle_enable), u32(s.data_format),
                                 u32(s.num_format), u32(s.index_stride), u32(s.element_size),
                                 Swizzle(s.dst_select), u32(s.num_conversion))
                   : std::string{" -\n"};
    }
    for (size_t i = 0; i < info.images.size(); ++i, ++binding) {
        const auto& desc = info.images[i];
        const auto& s = spec.images[i];
        out += "I";
        Sources(out, desc.sharp_fetch);
        out += fmt::format(" {:x}{:x}{:x}{:x}{:x}{:x} {:x} {:x}", u32(desc.is_depth),
                           u32(desc.is_array), u32(desc.is_atomic), u32(desc.is_written),
                           u32(desc.is_r128), u32(desc.needs_native), u32(desc.mip_fallback_mode),
                           u32(desc.post_op));
        out += spec.bitset[binding]
                   ? fmt::format(" {:x} {:x}{:x}{:x}{:x} {:x} {:x} {:x}\n", u32(s.type),
                                 u32(s.is_integer), u32(s.is_storage), u32(s.is_cube),
                                 u32(s.is_srgb), Swizzle(s.dst_select), u32(s.num_conversion),
                                 s.num_bindings)
                   : std::string{" -\n"};
    }
    for (size_t i = 0; i < info.samplers.size(); ++i) {
        const auto& desc = info.samplers[i];
        const auto& s = spec.samplers[i];
        out += "S";
        Sources(out, desc.sharp_fetch);
        out += fmt::format(" {:x} {:x} {:x}{:x}\n", u32(desc.is_depth), u32(desc.post_op),
                           u32(s.force_unnormalized), u32(s.force_degamma));
    }
    for (const auto& a : spec.vs_attribs) {
        out += fmt::format("A {:x} {:x} {:x}\n", a.divisor, u32(a.num_class), Swizzle(a.dst_select));
    }
    const u64 identity = HashCombine(XXH3_64bits(out.data(), out.size()),
                                     HashCombine(XXH3_64bits(&spec.runtime_info, sizeof(spec.runtime_info)),
                                                 XXH3_64bits(&spec.start, sizeof(spec.start))));
    std::string head = fmt::format("V {:x} {:x} {:x} {:x} {:x} {:x} {:x}\n", inputs.hash,
                                   inputs.permutation, u32(inputs.hw_stage),
                                   info.flattened_ud_buf.size(),
                                   XXH3_64bits(spv.data(), spv.size() * sizeof(u32)), spv.size(),
                                   identity);
    if (!paths.empty()) {
        head += "P";
        for (const auto& path : paths) {
            head += path.offset == Shader::SrtPath::Computed
                        ? fmt::format(" {:x}:{:x}:*", path.dst, path.parent)
                        : fmt::format(" {:x}:{:x}:{:x}", path.dst, path.parent, path.offset);
        }
        head += "\n";
    }
    return head + out;
}
} // namespace

const char* OutputPath() {
    const char* env = std::getenv("GOW3_SHADER_RESOURCES");
    return env && *env ? env : nullptr;
}

bool Dump(const ShaderList::List& list, const Shader::Profile& profile,
          const std::filesystem::path& path) {
    std::FILE* file = nullptr;
#ifdef _WIN32
    file = _wfopen(path.c_str(), L"wb");
#else
    file = std::fopen(path.c_str(), "wb");
#endif
    if (!file) {
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0};
    std::atomic<u32> failed{0};
    std::mutex mutex;
    const auto work = [&] {
        Common::SetCurrentThreadName("ShaderResources");
        std::vector<u32> code;
        u64 code_hash = ~u64{0};
        for (size_t i; (i = next.fetch_add(1)) < list.variants.size();) {
            const auto& listed = list.variants[i];
            if (code_hash != listed.inputs.hash) {
                const char* why = nullptr;
                code = ShaderLocations::Code(listed.inputs.hash, why);
                code_hash = listed.inputs.hash;
            }
            Shader::ScratchWalkerScope scratch_walkers;
            const auto text = Describe(listed, code, profile);
            failed += text[0] == 'E';
            std::scoped_lock lock{mutex};
            std::fwrite(text.data(), 1, text.size(), file);
        }
    };
    std::vector<std::thread> workers;
    for (u32 t = std::clamp(std::thread::hardware_concurrency(), 3u, 64u) - 2u; t > 0; --t) {
        workers.emplace_back(work);
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const bool ok = std::fclose(file) == 0;
    std::printf("Shader resources: %zu variants (%u failed) written to %s in %.1f s\n",
                list.variants.size(), failed.load(), path.string().c_str(),
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    std::fflush(stdout);
    return ok;
}

} // namespace Vulkan::ShaderResources
