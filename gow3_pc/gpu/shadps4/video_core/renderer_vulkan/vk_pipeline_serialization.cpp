// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <fstream>
#include <map>
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/hash.h"
#include "common/serdes.h"
#include "common/scope_exit.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "common/thread.h"
#include "gow3_overlay.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/render_size_literals.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_draw_pipe.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_shader_list.h"
#include "video_core/renderer_vulkan/vk_shader_locations.h"
#include "video_core/renderer_vulkan/vk_shader_resources.h"
#include "video_core/renderer_vulkan/vk_variant_record.h"
#include "video_core/renderer_vulkan/vk_engine_shaders.h"
#include "video_core/renderer_vulkan/vk_warmup_inbox.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
static constexpr u32 ShaderBinaryVersion = 11u; // MUBUF ADDR64 loads (gow3)
static constexpr u32 ShaderMetaVersion = 13u; // gow3: the hash of the binary it was written with
/// gow3 21 Oct 2026: metas of earlier builds (no binary hash) still load when their binary was
/// written together with them (DataBase::WrittenTogether).
static constexpr u32 LegacyShaderMetaVersion = 12u; // BufferResource::access_extent
static constexpr u32 PipelineKeyVersion = 5u; // gow3: Info layout (ImageResource::needs_native)
/// gow3 10 Nov 2026: starts the trailing WorkgroupSplit record of a compute shader's meta
/// ("WGSP"); older metas end without it (or with zero padding).
static constexpr u32 WorkgroupSplitMagic = 0x50534757u;
/// gow3 10 Nov 2026: starts the record of the direct memory access setting a shader was translated
/// under ("GDMA"), in every stage's meta.
static constexpr u32 DirectMemoryMagic = 0x414d4447u;
/// gow3 10 Nov 2026: starts the record of whether a compute shader's LDS accesses were
/// bounds-checked (SharedMemoryBoundsPass), "GLDB".
static constexpr u32 LdsBoundsMagic = 0x42444c47u;
/// gow3 12 Nov 2026: starts the record of the render size whose literals the game wrote into a
/// shader's code ("GRS2", a u32: width | height << 16, 0 for none; render_size_literals.h), for
/// a shader translated with the materials' ambient shadow grid read from the texture
/// (quarter_grid_pass.cpp). Metas with the first version of the record ("GRSZ") count as having
/// none.
static constexpr u32 RenderSizeMagic = 0x32535247u;
/// gow3 14 Nov 2026 (#55): starts the record of whether a compute shader was translated with
/// workgroup barriers made uniform (UniformBarrierPass, GOW3_UNIFORM_BARRIERS), "GUB3". Its
/// presence also marks a compute shader translated with its full VGPR count and with waterfall
/// loops over a relative register index served per lane (Translator::WaterfallLaneValue).
static constexpr u32 UniformBarriersMagic = 0x33425547u;
/// gow3 28 Nov 2026: starts the record of whether a fragment shader that reads a cube map was
/// translated with the cube gradients (Shader::Optimization::CubeGradientsOn), "GCG1". Such
/// shaders cached without the record compile again once; the others load as before.
static constexpr u32 CubeGradientsMagic = 0x31474347u;
/// gow3 22 Dec 2026: starts the record of whether a vertex shader was translated reading the
/// strides of the buffers it indexes while it runs (Shader::RuntimeVertexStrides), "GVST". A
/// vertex shader with a V# read from memory, cached the other way (or before the record),
/// compiles again; its specialization would not match the code otherwise.
static constexpr u32 RuntimeStridesMagic = 0x54535647u;
/// gow3 22 Dec 2026: starts the record of which instance step rates a vertex shader reads
/// (Shader::Info::step_rate_reads), "GVSR". Metas without it count as reading both.
static constexpr u32 StepRateReadsMagic = 0x52535647u;
/// gow3 24 Dec 2026: starts the record of Shader::FlatTables, "GVFT": bit 0 whether it was on,
/// bit 1 whether the shader reads such a table. Only in metas of shaders it matters to.
static constexpr u32 FlatTablesMagic = 0x54465647u;
/// gow3 24 Dec 2026: starts the record of Shader::ConstBufferUniform, "GVCB": whether the shader
/// was translated with it. Only in metas of shaders with buffers of the game's.
static constexpr u32 ConstBuffersMagic = 0x42435647u;

static bool ReadsGuestBuffers(const Shader::Info& info) {
    return std::ranges::any_of(info.buffers, [](const auto& desc) { return !desc.IsSpecial(); });
}

static bool HasStrideDword(const Shader::Info& info) {
    for (const auto& desc : info.buffers) {
        if (desc.StrideDword() != 0) {
            return true;
        }
    }
    return false;
}

/// The record's value: 0 off, else the version of the cube sampling (2: gradients and the
/// coordinates kept off the face borders; 3: cube views where Shader::SampledAsCube, else 2).
static u8 CubeGradientsRecord() {
    return Shader::CubeViewsOn() ? 3 : Shader::Optimization::CubeGradientsOn() ? 2 : 0;
}

static bool ReadsCubeMap(const Shader::Info& info, const Shader::StageSpecialization& spec) {
    return info.sw_stage == Shader::SwStage::Fragment &&
           std::ranges::any_of(spec.images, [](const auto& image) { return image.is_cube; });
}

/// gow3: the cache name of a shader's SPIR-V. Shaders that gained multi-wave LDS barriers get a
/// new name, so binaries cached before the fix are not found and only those shaders recompile.
static std::string ShaderBinaryName(u64 pgm_hash, size_t perm_idx) {
    // gow3 11 Nov 2026: and shaders compiled with lanes (lane_coarsening.cpp), "_lanes2".
    const u32 lanes = Shader::Optimization::LaneCoarsening(pgm_hash);
    // gow3 12 Nov 2026: and The Last of Us' quarter-size depth written at the ambient shadows'
    // pixels (quarter_depth_pass.cpp), "_qd2".
    // gow3 23 Nov 2026: and the flat buffer as a uniform block (Shader::FlatbufUniform), "_fu".
    // gow3 24 Nov 2026: and the ambient occlusion's center reads on a texel's center
    // (ao_center_texel_pass.cpp, #58), "_aoc".
    // gow3 24 Dec 2026: and the game's constant buffers as uniform blocks (ConstBufferUniform),
    // "_cb"; and inputs at the pixel's center (PixelCenterInputs), "_pc".
    return fmt::format("{:#018x}_{}{}{}{}{}{}{}{}{}", pgm_hash, perm_idx,
                       Shader::Optimization::MultiwaveLdsBarriers(pgm_hash) ? "_lds4" : "",
                       lanes > 1 ? fmt::format("_lanes{}", lanes) : std::string{},
                       Shader::Optimization::QuarterDepthPointSample(pgm_hash) ? "_qd2" : "",
                       Shader::Optimization::AoCenterTexel(pgm_hash) ? "_aoc" : "",
                       Shader::FlatbufUniform() ? "_fu" : "",
                       Shader::ConstBufferUniform() ? "_cb" : "",
                       Shader::PixelCenterInputs() ? "_pc" : "",
                       Shader::FragmentContraction() ? "_fc" : "");
}
} // namespace Serialization

namespace Vulkan {

namespace PipelineBinaryCache {
bool ValidKey(const Key& key) {
    return !key.empty() && key.size() <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR;
}

// gow3 25 Oct 2026: the shared store, <directory>/shared/<driver key>_<XXH3>.blob, the raw
// binary. Binaries read or written this session stay in memory (one 2 MiB binary for The Last of
// Us), up to a budget.
namespace {
std::mutex g_shared_mutex;
std::unordered_map<std::filesystem::path::string_type, std::shared_ptr<const std::vector<u8>>>
    g_shared_kept;
size_t g_shared_kept_bytes = 0;
constexpr size_t SharedKeptBudget = 256 * 1024 * 1024;
std::atomic<u64> g_shared_stored{0}, g_shared_read{0}, g_shared_damaged{0};

std::filesystem::path SharedPath(const std::filesystem::path& directory, const Key& key, u64 hash) {
    std::string name;
    for (const auto byte : key) {
        name += fmt::format("{:02x}", byte);
    }
    return directory / "shared" / fmt::format("{}_{:016x}.blob", name, hash);
}

std::shared_ptr<const std::vector<u8>> KeepShared(const std::filesystem::path& path,
                                                  std::shared_ptr<const std::vector<u8>> data) {
    std::scoped_lock lock{g_shared_mutex};
    const auto [it, inserted] = g_shared_kept.try_emplace(path.native());
    if (!inserted) {
        return it->second; // another thread read it first
    }
    if (g_shared_kept_bytes + data->size() > SharedKeptBudget) {
        g_shared_kept.erase(it);
        return data;
    }
    g_shared_kept_bytes += data->size();
    it->second = data;
    return data;
}

std::shared_ptr<const std::vector<u8>> LoadShared(const std::filesystem::path& directory,
                                                  const Key& key, u32 size, u64 hash) {
    const auto path = SharedPath(directory, key, hash);
    {
        std::scoped_lock lock{g_shared_mutex};
        if (const auto it = g_shared_kept.find(path.native()); it != g_shared_kept.end()) {
            return it->second->size() == size ? it->second : nullptr;
        }
    }
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return nullptr;
    }
    auto data = std::make_shared<std::vector<u8>>(size);
    const bool whole = stream.tellg() == std::streamoff(size) && stream.seekg(0) &&
                       stream.read(reinterpret_cast<char*>(data->data()), size);
    stream.close();
    if (!whole || XXH3_64bits(data->data(), data->size()) != hash) {
        ++g_shared_damaged;
        std::error_code error;
        std::filesystem::remove(path, error);
        return nullptr;
    }
    ++g_shared_read;
    return KeepShared(path, std::move(data));
}
} // namespace
std::vector<u8> Encode(const Key& global, const Key& pipeline, u64 graphics_hash,
                       const std::vector<Binary>& binaries) {
    if (!ValidKey(global) || !ValidKey(pipeline) || binaries.empty() ||
        binaries.size() > MaxBinaries) {
        return {};
    }
    std::vector<u8> bytes;
    const auto append = [&](const auto& value) {
        const auto* p = reinterpret_cast<const u8*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(value));
    };
    const auto blob = [&](const auto& data) {
        append(u32(data.size()));
        bytes.insert(bytes.end(), data.begin(), data.end());
    };
    // Version 2: each binary has a kind, 0 inline (size, data) or 1 shared (size, hash).
    const bool any_shared =
        std::ranges::any_of(binaries, [](const Binary& binary) { return binary.shared_hash != 0; });
    append(u32{0x31425047}); // GPB1, little-endian Windows/Linux cache format.
    append(u32{any_shared ? 2u : 1u});
    append(graphics_hash);
    blob(global);
    blob(pipeline);
    append(u32(binaries.size()));
    for (const auto& binary : binaries) {
        const bool shared = binary.shared_hash != 0;
        if (!ValidKey(binary.key) ||
            (shared ? !binary.shared_size || binary.shared_size > MaxFileSize
                    : binary.data.empty() || binary.data.size() > MaxFileSize) ||
            bytes.size() + binary.key.size() + (shared ? 0 : binary.data.size()) + 24 >
                MaxFileSize) {
            return {};
        }
        blob(binary.key);
        if (any_shared) {
            append(u32{shared ? 1u : 0u});
        }
        if (shared) {
            append(binary.shared_size);
            append(binary.shared_hash);
        } else {
            blob(binary.data);
        }
    }
    append(u64{XXH3_64bits(bytes.data(), bytes.size())});
    return bytes;
}
std::optional<std::vector<Binary>> Decode(std::span<const u8> bytes, const Key& global,
                                          const Key& pipeline, u64 graphics_hash) {
    if (bytes.size() < 8 || bytes.size() > MaxFileSize || !ValidKey(global) ||
        !ValidKey(pipeline)) {
        return std::nullopt;
    }
    u64 checksum;
    std::memcpy(&checksum, bytes.data() + bytes.size() - 8, 8);
    bytes = bytes.first(bytes.size() - 8);
    if (checksum != XXH3_64bits(bytes.data(), bytes.size())) {
        return std::nullopt;
    }
    size_t offset = 0;
    const auto read = [&](auto& value) {
        if (sizeof(value) > bytes.size() - offset) {
            return false;
        }
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        offset += sizeof(value);
        return true;
    };
    const auto blob = [&](auto& data, size_t limit) {
        u32 size;
        if (!read(size) || !size || size > limit || size > bytes.size() - offset) {
            return false;
        }
        data.assign(bytes.begin() + offset, bytes.begin() + offset + size);
        offset += size;
        return true;
    };
    u32 magic, version, count;
    u64 stored_hash;
    Key stored_global, stored_pipeline;
    if (!read(magic) || magic != 0x31425047 || !read(version) || (version != 1 && version != 2) ||
        !read(stored_hash) || stored_hash != graphics_hash || !blob(stored_global, 32) ||
        stored_global != global || !blob(stored_pipeline, 32) || stored_pipeline != pipeline ||
        !read(count) || !count || count > MaxBinaries) {
        return std::nullopt;
    }
    std::vector<Binary> binaries(count);
    for (auto& binary : binaries) {
        if (!blob(binary.key, 32)) {
            return std::nullopt;
        }
        u32 kind = 0;
        if (version == 2 && (!read(kind) || kind > 1)) {
            return std::nullopt;
        }
        if (kind == 1) {
            if (!read(binary.shared_size) || !binary.shared_size ||
                binary.shared_size > MaxFileSize || !read(binary.shared_hash) ||
                !binary.shared_hash) {
                return std::nullopt;
            }
        } else if (!blob(binary.data, MaxFileSize)) {
            return std::nullopt;
        }
    }
    return offset == bytes.size() ? std::optional{std::move(binaries)} : std::nullopt;
}
bool Save(const std::filesystem::path& file, std::span<const u8> bytes) {
    if (bytes.empty() || bytes.size() > MaxFileSize) {
        return false;
    }
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    if (error) {
        return false;
    }
    // gow3 24 Dec 2026: one file for all of them (pipeline_store.h).
    if (auto* store = Storage::DataBase::Instance().StoreFor(file.parent_path());
        store && store->Add(file.filename().string(), bytes)) {
        return true;
    }
    if (auto* pack = Storage::DataBase::Instance().PackFor(file.parent_path())) {
        pack->Invalidate(file.filename().string());
    }
    // Unique siblings avoid concurrent writers truncating one another's temporary data.
    static std::atomic<u64> sequence{0};
    auto temp = file;
    temp += "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
            "." + std::to_string(sequence++) + ".tmp";
    bool written = false;
    {
        std::ofstream stream(temp, std::ios::binary | std::ios::trunc);
        if (stream) {
            stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            stream.flush();
            written = bool(stream);
            stream.close();
            written = written && !stream.fail();
        }
    }
    bool renamed = false;
    if (written) {
#ifdef _WIN32
        renamed = MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
        std::filesystem::rename(temp, file, error);
        renamed = !error;
#endif
    }
    if (!renamed) {
        std::filesystem::remove(temp, error);
    }
    return renamed;
}
std::optional<std::vector<Binary>> Load(const std::filesystem::path& file, const Key& global,
                                        const Key& pipeline, u64 graphics_hash) {
    std::vector<u8> bytes;
    auto* store = Storage::DataBase::Instance().StoreFor(file.parent_path());
    // gow3 13 Nov 2026 (blob_pack.h): the store's pack first, as the file is now.
    auto* pack = Storage::DataBase::Instance().PackFor(file.parent_path());
    const auto file_name = store || pack ? file.filename().string() : std::string{};
    if (store && store->Read(file_name, bytes) && bytes.size() <= MaxFileSize) {
        // gow3 24 Dec 2026: pipeline_store.h
    } else if (!pack || !pack->Read(file_name, bytes) || bytes.size() > MaxFileSize) {
        std::ifstream stream(file, std::ios::binary | std::ios::ate);
        if (!stream) {
            return std::nullopt;
        }
        const auto size = stream.tellg();
        if (size <= 0 || size > std::streamoff(MaxFileSize)) {
            return std::nullopt;
        }
        bytes.resize(static_cast<size_t>(size));
        stream.seekg(0);
        if (!stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
            return std::nullopt;
        }
        if (pack) {
            pack->Keep(file_name, bytes);
        }
    }
    auto binaries = Decode(bytes, global, pipeline, graphics_hash);
    if (!binaries) {
        return std::nullopt;
    }
    for (auto& binary : *binaries) {
        if (binary.shared_hash &&
            !(binary.shared = LoadShared(file.parent_path(), binary.key, binary.shared_size,
                                         binary.shared_hash))) {
            return std::nullopt;
        }
    }
    return binaries;
}

bool HasLargeInline(const std::vector<Binary>& binaries) {
    return std::ranges::any_of(binaries, [](const Binary& binary) {
        return !binary.shared_hash && binary.data.size() >= SharedMinSize;
    });
}

bool StoreShared(const std::filesystem::path& directory, std::vector<Binary>& binaries) {
    bool stored_all = true;
    for (auto& binary : binaries) {
        if (binary.shared_hash || binary.data.size() < SharedMinSize ||
            binary.data.size() > MaxFileSize) {
            continue;
        }
        const u64 hash = XXH3_64bits(binary.data.data(), binary.data.size());
        if (!hash) {
            continue;
        }
        const u32 size = u32(binary.data.size());
        // A stored copy is used when it reads back whole (a damaged one is written again).
        auto data = LoadShared(directory, binary.key, size, hash);
        if (!data) {
            auto owned = std::make_shared<std::vector<u8>>(std::move(binary.data));
            if (!Save(SharedPath(directory, binary.key, hash), *owned)) {
                binary.data = std::move(*owned);
                stored_all = false;
                continue;
            }
            ++g_shared_stored;
            data = KeepShared(SharedPath(directory, binary.key, hash), std::move(owned));
        }
        binary.data.clear();
        binary.data.shrink_to_fit();
        binary.shared = std::move(data);
        binary.shared_size = size;
        binary.shared_hash = hash;
    }
    return stored_all;
}
} // namespace PipelineBinaryCache

namespace {
std::atomic<u64> binary_hits{}, binary_misses{}, binary_rejected{}, binary_saved{}, binary_errors{};
std::atomic<u64> binary_restore_ns{}, binary_compile_ns{};
std::atomic<u64> binary_restore_calls{}, binary_compile_calls{};
std::atomic<u64> binary_key_ns{}, binary_load_ns{}, binary_handles_ns{};
std::atomic<u64> binary_moved_to_shared{};
// gow3 5 Dec 2026 (GOW3_PRECOMPILE): set on a precompile thread. A pipeline whose binary is stored
// is not created at all (CreateCachedGraphicsPipeline returns success without one); one without
// is compiled as usual, which saves its binary. The counts tell the precompile which it was.
thread_local bool t_precompile_probe = false;
thread_local u32 t_probe_had_binary = 0, t_probe_compiled = 0;
/// The blob that says the precompile checked every stored pipeline for this driver: the
/// driver's global pipeline binary key.
constexpr std::string_view PrecompileStampName = "precompile-stamp";
/// gow3 24 Dec 2026: the pipelines an unfinished precompile checked, for the next session: the
/// same driver key, then a 64-bit hash of each one's name.
constexpr std::string_view PrecompileProgressName = "precompile-progress";
/// gow3 24 Dec 2026: what changes the code of nearly every shader, so that no pipeline compiled
/// without it is used again (0: as the builds before it).
u64 ShaderForms() {
    return (Shader::ConstBufferUniform() ? 2 : 0) | (Shader::PixelCenterInputs() ? 4 : 0);
}
/// The store changed: every stored pipeline is checked again.
void ForgetPrecompile() {
    auto& db = Storage::DataBase::Instance();
    db.Remove(Storage::BlobType::ShaderProfile, std::string{PrecompileStampName});
    db.Remove(Storage::BlobType::ShaderProfile, std::string{PrecompileProgressName});
}
// gow3 11 Dec 2026: marks a prepared cache whose keys were all on disk before a precompile.
constexpr std::string_view PreparedKeysWrittenName = "prepared-keys-written";
u64 ElapsedNs(std::chrono::steady_clock::time_point started) {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - started).count());
}
PipelineBinaryCache::Key BinaryKey(const vk::PipelineBinaryKeyKHR& key) {
    if (!key.keySize || key.keySize > VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR) {
        return {};
    }
    return {key.key.begin(), key.key.begin() + key.keySize};
}

std::optional<std::vector<PipelineBinaryCache::Binary>> LoadLegacyBinary(
    const std::filesystem::path& directory, const std::string& name,
    const PipelineBinaryCache::Key& global, const PipelineBinaryCache::Key& pipeline) {
    using Index = std::unordered_multimap<std::string, std::pair<std::filesystem::path, u64>>;
    static std::mutex mutex;
    static std::map<std::filesystem::path, Index> indexes;
    std::vector<std::pair<std::filesystem::path, u64>> candidates;
    {
        std::scoped_lock lock{mutex};
        auto [it, inserted] = indexes.try_emplace(directory);
        if (inserted) {
            std::error_code error;
            for (std::filesystem::directory_iterator files(directory, error), end;
                 !error && files != end; files.increment(error)) {
                const auto stem = files->path().stem().string();
                if (files->path().extension() != ".bin" || stem.size() < 18 || stem[16] != '_') {
                    continue;
                }
                try {
                    size_t used = 0;
                    const auto hash = std::stoull(stem.substr(0, 16), &used, 16);
                    if (used == 16) {
                        it->second.emplace(stem.substr(17), std::pair{files->path(), hash});
                    }
                } catch (const std::exception&) {
                }
            }
        }
        const auto [first, last] = it->second.equal_range(name);
        for (auto entry = first; entry != last; ++entry) {
            candidates.push_back(entry->second);
        }
    }
    for (const auto& [file, hash] : candidates) {
        if (auto binaries = PipelineBinaryCache::Load(file, global, pipeline, hash)) {
            return binaries;
        }
    }
    return std::nullopt;
}
} // namespace

void ReportPipelineBinaryCache() {
    const auto hits = binary_hits.load();
    const auto misses = binary_misses.load();
    std::printf("Pipeline binary cache: %llu hits, %llu compiled, %llu rejected, %llu saved, "
                "%llu cache errors (restore %.3f ms, compile %.3f ms each); shared binaries: "
                "%llu stored, %llu read, %llu damaged, %llu files moved to them\n",
                static_cast<unsigned long long>(hits), static_cast<unsigned long long>(misses),
                static_cast<unsigned long long>(binary_rejected.load()),
                static_cast<unsigned long long>(binary_saved.load()),
                static_cast<unsigned long long>(binary_errors.load()),
                binary_restore_ns.load() / 1e6 / std::max(u64{1}, binary_restore_calls.load()),
                binary_compile_ns.load() / 1e6 / std::max(u64{1}, binary_compile_calls.load()),
                static_cast<unsigned long long>(PipelineBinaryCache::g_shared_stored.load()),
                static_cast<unsigned long long>(PipelineBinaryCache::g_shared_read.load()),
                static_cast<unsigned long long>(PipelineBinaryCache::g_shared_damaged.load()),
                static_cast<unsigned long long>(binary_moved_to_shared.load()));
}

vk::ResultValue<vk::UniquePipeline> CreateCachedGraphicsPipeline(
    vk::Device device, vk::PipelineCache cache, const vk::GraphicsPipelineCreateInfo& info,
    const GraphicsPipelineKey& key, const vk::PipelineBinaryKeyKHR& global_key,
    const std::filesystem::path& directory) {
    using namespace PipelineBinaryCache;
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    const bool enabled = global_key.keySize && EmulatorSettings.IsPipelineCacheEnabled();
    const auto create = [&](vk::PipelineCache used_cache, const auto& used_info, bool restored) {
        const auto started = std::chrono::steady_clock::now();
        auto result = device.createGraphicsPipelineUnique(used_cache, used_info);
        const auto ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count());
        extern std::atomic<u64> g_gow3_pipeline_driver_ns;
        g_gow3_pipeline_driver_ns += ns;
        if (enabled) {
            (restored ? binary_restore_ns : binary_compile_ns) += ns;
            ++(restored ? binary_restore_calls : binary_compile_calls);
        }
        return result;
    };
    if (!enabled) {
        return create(cache, info, false);
    }
    SCOPE_EXIT {
        const auto count = binary_hits.load() + binary_misses.load();
        if (count && count % 256 == 0) {
            ReportPipelineBinaryCache();
        }
    };
    const auto global = BinaryKey(global_key);
    vk::PipelineCreateFlags2CreateInfoKHR flags{
        .pNext = info.pNext,
        .flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)} |
                 vk::PipelineCreateFlagBits2::eCaptureDataKHR,
    };
    auto captured_info = info;
    captured_info.pNext = &flags;
    vk::PipelineCreateInfoKHR key_info{.pNext = &captured_info};
    vk::PipelineBinaryKeyKHR pipeline_key;
    const auto key_started = std::chrono::steady_clock::now();
    const auto key_result = device.getPipelineKeyKHR(&key_info, &pipeline_key);
    binary_key_ns += ElapsedNs(key_started);
    if (key_result != vk::Result::eSuccess ||
        !ValidKey(global) || !ValidKey(BinaryKey(pipeline_key))) {
        ++binary_errors;
        ++binary_misses;
        return create(cache, info, false);
    }
    const auto pipeline_id = BinaryKey(pipeline_key);
    std::string name;
    for (const auto byte : pipeline_id) {
        name += fmt::format("{:02x}", byte);
    }
    // The driver key identifies the pipeline independently of emulator draw-state keys.
    const auto file = directory / (name + ".bin");
    std::vector<VkPipelineBinaryKHR> handles;
    const auto destroy = [&] {
        for (auto handle : handles) {
            if (handle) {
                dispatch.vkDestroyPipelineBinaryKHR(device, handle, nullptr);
            }
        }
        handles.clear();
    };
    SCOPE_EXIT { destroy(); };
    try {
        const auto load_started = std::chrono::steady_clock::now();
        auto binaries = Load(file, global, pipeline_id, 0);
        if (!binaries) {
            binaries = LoadLegacyBinary(directory, name, global, pipeline_id);
            if (binaries) {
                StoreShared(directory, *binaries);
                Save(file, Encode(global, pipeline_id, 0, *binaries));
            }
        } else if (HasLargeInline(*binaries) && StoreShared(directory, *binaries) &&
                   Save(file, Encode(global, pipeline_id, 0, *binaries))) {
            ++binary_moved_to_shared; // gow3 25 Oct 2026: a file of before the shared store
        }
        binary_load_ns += ElapsedNs(load_started);
        if (binaries && t_precompile_probe) {
            ++t_probe_had_binary;
            return vk::ResultValue<vk::UniquePipeline>{vk::Result::eSuccess, vk::UniquePipeline{}};
        }
        if (binaries) {
            std::vector<VkPipelineBinaryKeyKHR> keys(binaries->size());
            std::vector<VkPipelineBinaryDataKHR> data(binaries->size());
            for (size_t i = 0; i < binaries->size(); ++i) {
                keys[i].sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR;
                keys[i].keySize = u32((*binaries)[i].key.size());
                std::ranges::copy((*binaries)[i].key, keys[i].key);
                const auto bytes = (*binaries)[i].Bytes();
                data[i] = {bytes.size(), const_cast<u8*>(bytes.data())};
            }
            VkPipelineBinaryKeysAndDataKHR stored{u32(keys.size()), keys.data(), data.data()};
            VkPipelineBinaryCreateInfoKHR binary_info{
                VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
            binary_info.pKeysAndDataInfo = &stored;
            handles.resize(keys.size());
            VkPipelineBinaryHandlesInfoKHR output{
                VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
            output.pipelineBinaryCount = u32(handles.size());
            output.pPipelineBinaries = handles.data();
            const auto handles_started = std::chrono::steady_clock::now();
            const auto handles_result =
                dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output);
            binary_handles_ns += ElapsedNs(handles_started);
            if (handles_result == VK_SUCCESS) {
                VkPipelineBinaryInfoKHR restored{VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR};
                restored.pNext = &flags;
                restored.binaryCount = u32(handles.size());
                restored.pPipelineBinaries = handles.data();
                // CAPTURE_DATA is only for compilation, never for binary-backed creation.
                flags.flags =
                    vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)};
                auto restored_info = info;
                restored_info.pNext = &restored;
                auto result = create(nullptr, restored_info, true);
                if (result.result == vk::Result::eSuccess) {
                    ++binary_hits;
                    return result;
                }
            }
            ++binary_rejected;
            destroy();
        }
    } catch (const std::exception&) {
        ++binary_errors;
        destroy();
    }
    ++binary_misses;
    if (t_precompile_probe) {
        ++t_probe_compiled;
    }
    flags.flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)} |
                  vk::PipelineCreateFlagBits2::eCaptureDataKHR;
    auto result = create(nullptr, captured_info, false);
    if (result.result != vk::Result::eSuccess) {
        ++binary_errors;
        return create(cache, info, false);
    }
    VkReleaseCapturedPipelineDataInfoKHR release{
        VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR};
    release.pipeline = *result.value;
    SCOPE_EXIT {
        if (dispatch.vkReleaseCapturedPipelineDataKHR(device, &release, nullptr) != VK_SUCCESS) {
            ++binary_errors;
        }
    };
    try {
        VkPipelineBinaryCreateInfoKHR binary_info{
            VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
        binary_info.pipeline = *result.value;
        VkPipelineBinaryHandlesInfoKHR output{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
        if (dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output) !=
                VK_SUCCESS ||
            !output.pipelineBinaryCount || output.pipelineBinaryCount > MaxBinaries) {
            ++binary_errors;
            return result;
        }
        handles.resize(output.pipelineBinaryCount);
        output.pPipelineBinaries = handles.data();
        if (dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output) !=
            VK_SUCCESS) {
            ++binary_errors;
            return result;
        }
        std::vector<Binary> binaries;
        size_t total_size = 0;
        for (const auto handle : handles) {
            VkPipelineBinaryDataInfoKHR data_info{VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR};
            data_info.pipelineBinary = handle;
            vk::PipelineBinaryKeyKHR binary_key;
            size_t size = 0;
            auto* raw_key = reinterpret_cast<VkPipelineBinaryKeyKHR*>(&binary_key);
            if (dispatch.vkGetPipelineBinaryDataKHR(device, &data_info, raw_key, &size, nullptr) !=
                    VK_SUCCESS ||
                !size || size > MaxFileSize || total_size + size > MaxFileSize ||
                !ValidKey(BinaryKey(binary_key))) {
                ++binary_errors;
                return result;
            }
            total_size += size;
            Binary binary{BinaryKey(binary_key), std::vector<u8>(size)};
            if (dispatch.vkGetPipelineBinaryDataKHR(device, &data_info, raw_key, &size,
                                                    binary.data.data()) != VK_SUCCESS ||
                size > binary.data.size()) {
                ++binary_errors;
                return result;
            }
            binary.key = BinaryKey(binary_key);
            binary.data.resize(size);
            binaries.push_back(std::move(binary));
        }
        StoreShared(directory, binaries);
        const auto encoded = Encode(global, pipeline_id, 0, binaries);
        if (Save(file, encoded)) {
            ++binary_saved;
        } else {
            ++binary_errors;
        }
    } catch (const std::exception&) {
        ++binary_errors;
    }
    return result;
}

// gow3: GOW3_PARALLEL_WARMUP=1. The cache store is still read and the shader modules created in
// order on the calling thread (program_cache and its permutation checks are not thread-safe);
// only the pipeline objects, the slow part, are built here. The runtime compiler builds
// pipelines on worker threads the same way (vk_pipeline_cache.cpp).
struct PipelineCache::WarmupPool {
    explicit WarmupPool(u32 count, bool low_priority = false) {
        for (u32 i = 0; i < count; ++i) {
            threads.emplace_back([this, low_priority] {
                if (low_priority) {
                    Common::SetCurrentThreadName("GoW3:ShaderWarmup");
                    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                }
                Run();
            });
        }
    }
    ~WarmupPool() {
        {
            std::scoped_lock lock{mutex};
            jobs.clear(); // only the running ones finish
            closing = true;
        }
        cv.notify_all();
        for (auto& thread : threads) {
            thread.join();
        }
    }
    void Push(std::function<bool()> job) {
        {
            std::scoped_lock lock{mutex};
            jobs.push_back(std::move(job));
        }
        cv.notify_one();
    }
    /// Waits for every job; `tick` runs on this thread meanwhile (the loading screen).
    void Wait(const std::function<void()>& tick) {
        std::unique_lock lock{mutex};
        while (!jobs.empty() || running) {
            idle.wait_for(lock, std::chrono::milliseconds(50));
            lock.unlock();
            tick();
            lock.lock();
        }
    }
    /// Drops the queued jobs and waits for the running ones; the threads stay parked.
    void Drain() {
        std::unique_lock lock{mutex};
        jobs.clear();
        idle.wait(lock, [this] { return running == 0; });
    }
    bool Idle() {
        std::scoped_lock lock{mutex};
        return jobs.empty() && !running;
    }
    static u32 Threads() {
        const char* env = std::getenv("GOW3_PARALLEL_WARMUP");
        if (!env || !*env || *env == '0') {
            return 0;
        }
        const u32 cores = std::max(1u, std::thread::hardware_concurrency());
        return std::clamp(cores > 2 ? cores - 2 : 1u, 1u, 6u);
    }

    std::atomic<u32> built{0};
    std::atomic<u32> failed{0};

private:
    void Run() {
        std::unique_lock lock{mutex};
        while (true) {
            cv.wait(lock, [this] { return closing || !jobs.empty(); });
            if (jobs.empty()) {
                return;
            }
            auto job = std::move(jobs.front());
            jobs.pop_front();
            ++running;
            lock.unlock();
            bool ok = false;
            try {
                ok = job();
            } catch (const std::exception& e) {
                LOG_ERROR(Render_Vulkan, "gow3: warm-up pipeline failed: {}", e.what());
            } catch (...) {
                LOG_ERROR(Render_Vulkan, "gow3: warm-up pipeline failed");
            }
            (ok ? built : failed).fetch_add(1, std::memory_order_relaxed);
            lock.lock();
            --running;
            idle.notify_all();
        }
    }

    std::mutex mutex;
    std::condition_variable cv, idle;
    std::deque<std::function<bool()>> jobs;
    std::vector<std::thread> threads;
    u32 running = 0;
    bool closing = false;
};

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

// gow3 21 Oct 2026 (a tiled floor drawn flat red on one PC only): a meta and
// the binary of the same permutation are separate files. On 20 Oct a session rewrote
// 0x91304408_4.spv with another permutation's code while the rename of its meta failed (the
// warm-up was reading the old one; only that .meta.tmp was left), and every later start drew the
// floor with the wrong shader. A meta now carries the hash of the binary written just before it,
// and a binary that does not match its meta is not used (the permutation compiles again).
std::mutex g_binary_hash_mutex;
std::unordered_map<u64, u64> g_binary_hashes; // HashCombine(program, permutation) -> XXH3 of SPIR-V

u64 TakeBinaryHash(u64 perm_hash) {
    std::scoped_lock lock{g_binary_hash_mutex};
    const auto it = g_binary_hashes.find(perm_hash);
    if (it == g_binary_hashes.end()) {
        return 0;
    }
    const u64 hash = it->second;
    g_binary_hashes.erase(it);
    return hash;
}

/// Whether `spv` (the binary named by `pgm_hash`/`perm_idx`) is the one its meta was written
/// with. Metas of earlier builds have no hash (0): their files must have been written together.
bool BinaryMatchesMeta(const std::vector<u32>& spv, u64 binary_hash, u64 pgm_hash,
                       size_t perm_idx) {
    const auto meta_name = fmt::format("{:#018x}", HashCombine(pgm_hash, u64(perm_idx)));
    const auto binary_name = Serialization::ShaderBinaryName(pgm_hash, perm_idx);
    auto& db = Storage::DataBase::Instance();
    const bool matches =
        binary_hash != 0 ? XXH3_64bits(spv.data(), spv.size() * sizeof(u32)) == binary_hash
                         : db.WrittenTogether(Storage::BlobType::ShaderMeta, meta_name,
                                              Storage::BlobType::ShaderBinary, binary_name);
    if (!matches) {
        // Neither file is trusted again: the permutation compiles and saves anew when used.
        db.Remove(Storage::BlobType::ShaderMeta, meta_name);
        db.Remove(Storage::BlobType::ShaderBinary, binary_name);
        static std::atomic<u32> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 32) {
            std::printf("Pipeline cache: shader %#llx permutation %zu: its binary is not the one "
                        "its description was written with (%s); compiled again\n",
                        static_cast<unsigned long long>(pgm_hash), perm_idx,
                        binary_hash != 0 ? "hash differs" : "written at another time");
            std::fflush(stdout);
        }
    }
    return matches;
}

/// The stored binary's name, for PipelineCache::LoadStoredPermutations (vk_pipeline_cache.cpp).
std::string StoredBinaryName(u64 pgm_hash, size_t perm_idx) {
    return Serialization::ShaderBinaryName(pgm_hash, perm_idx);
}

/// gow3 12 Nov 2026 (render_size_literals.h, #5/#66): whether this cached shader was translated
/// from code the game had written another render size into. Its meta records that size; a meta
/// of an earlier build has no record and its binary is searched for another size's literals
/// (every cache before 11 Nov 2026 was translated at 1080p), and in a pixel shader for this
/// size's too: they are the ambient shadows' grid as fixed numbers, which QuarterGridPass now
/// reads from the texture (drawn at half size by tools/probe_tlou.py). Such a shader compiles
/// again. gow3 25 Dec 2026: not a pixel shader whose binary holds none of the recorded size's
/// literals: it takes the grid from the texture and serves every size.
bool StaleRenderSize(const Shader::Info& info, const std::vector<u32>& spv) {
    // GOW3_RENDER_SIZE_CACHE=0 (diagnostics): cached shaders load whatever size they were
    // translated for, as before.
    static const bool on = [] {
        const char* env = std::getenv("GOW3_RENDER_SIZE_CACHE");
        return !(env && env[0] == '0' && env[1] == 0);
    }();
    if (!on) {
        return false;
    }
    const u32 size = Shader::GameRenderSize();
    const auto fixed_grid = [&] {
        if (info.sw_stage != Shader::SwStage::Fragment ||
            !Shader::Optimization::QuarterGridOn()) {
            return false;
        }
        const auto words = Shader::RenderSizeLiteralWords();
        return std::ranges::any_of(spv, [&](u32 word) {
            return std::ranges::find(words, word) != words.end();
        });
    };
    const u32 made_for = info.render_size_literals;
    const bool stale = info.render_size_record
                           ? made_for != 0 && made_for != size &&
                                 (info.sw_stage != Shader::SwStage::Fragment ||
                                  Shader::HoldsLiteralsOf(spv, made_for))
                           : Shader::HoldsOtherRenderSizeLiterals(spv) || fixed_grid();
    if (stale) {
        static std::atomic<u32> count{0};
        const u32 n = count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || n == 100 || n == 1000) {
            std::printf("Pipeline cache: %u shader(s) cached for another render size than %ux%u "
                        "compile again (latest: %#llx)\n",
                        n, size & 0xFFFF, size >> 16,
                        static_cast<unsigned long long>(info.pgm_hash));
            std::fflush(stdout);
        }
    }
    return stale;
}

// gow3 21 Oct 2026 (#92, #95): before the compile-storm fix, two compute shaders
// (8f067540, 7d7e7206) built a new version for every set of garbage floats in buffer slots
// they don't use, and the cache kept each one: 1,268 and 383 versions here, 23,845 compute
// pipelines in one reporter's cache. The warm-up built all of them at every start (332 s in #95;
// an RX 9070 XT's driver crashed near the end in #92), and none is ever used again: those slots
// now count as empty. A shader with this many cached versions (normal ones have a few dozen at
// most, 35 here) is not warmed up and its files are removed; the versions it needs compile on
// first use and are cached anew.
constexpr size_t CrowdedShaderVersions = 100;
// Filled before a warm-up reads the store, then read by the same thread only.
std::unordered_set<u64> g_crowded_programs;

void FindCrowdedShaders() {
    g_crowded_programs.clear();
    auto& db = Storage::DataBase::Instance();
    std::unordered_map<u64, std::vector<std::string>> binaries;
    db.ForEachBlobName(Storage::BlobType::ShaderBinary, [&](const std::string& name) {
        unsigned long long pgm_hash{};
        if (std::sscanf(name.c_str(), "%llx_", &pgm_hash) == 1) {
            binaries[pgm_hash].push_back(name);
        }
    });
    for (const auto& [pgm_hash, names] : binaries) {
        if (names.size() < CrowdedShaderVersions) {
            continue;
        }
        g_crowded_programs.insert(pgm_hash);
        // Each version's binary, description and compute pipeline key (named by the same hash).
        for (const auto& name : names) {
            unsigned long long pgm{};
            size_t perm_idx{};
            if (std::sscanf(name.c_str(), "%llx_%zu", &pgm, &perm_idx) != 2) {
                continue;
            }
            const u64 perm_hash = HashCombine(pgm_hash, u64(perm_idx));
            db.Remove(Storage::BlobType::ShaderBinary, name);
            db.Remove(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", perm_hash));
            db.Remove(Storage::BlobType::PipelineKey, fmt::format("c_{:#018x}", perm_hash));
        }
        std::printf("Pipeline cache: shader %#llx has %zu cached versions (left by a compile "
                    "storm): not warmed up, removed; the ones in use compile again\n",
                    static_cast<unsigned long long>(pgm_hash), names.size());
    }
    std::fflush(stdout);
}

bool IsCrowdedShader(u64 pgm_hash) {
    return g_crowded_programs.contains(pgm_hash);
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx,
                        const VariantRecord::Inputs* inputs) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion);

    meta.Write(perm_hash);
    meta.Write(perm_idx);
    meta.Write(TakeBinaryHash(perm_hash));

    spec.Serialize(ar);
    info.Serialize(ar);
    // gow3 10 Nov 2026: trailing records, absent from older metas, which load as before.
    // The direct memory access switch the shader was translated under: a shader translated with
    // it off has no DMA buffers and uses_dma = false, which said nothing about the switch, so
    // turning it back on kept those binaries (the PS4 menu's translucent surfaces drawn wrong, and
    // pipelines of one program mixing permutations of both kinds: layout errors 07988/07990).
    {
        Serialization::Writer tail{ar};
        tail.Write(Serialization::DirectMemoryMagic);
        tail.Write(static_cast<u8>(EmulatorSettings.IsDirectMemoryAccessEnabled()));
    }
    // WorkgroupSplit: only a hint for LoadShaderMeta (whether to compile again); the dispatch
    // takes the split from the binary's LocalSize.
    if (info.sw_stage == Shader::SwStage::Compute) {
        Serialization::Writer tail{ar};
        tail.Write(Serialization::WorkgroupSplitMagic);
        tail.Write(static_cast<u8>(info.cs_split_eligible));
        tail.Write(static_cast<u8>(Shader::WorkgroupSplit(info.cs_split_eligible,
                                                          spec.runtime_info.hw.cs)));
        // SharedMemoryBoundsPass (GOW3_LDS_BOUNDS): whether its LDS accesses were checked.
        tail.Write(Serialization::LdsBoundsMagic);
        tail.Write(static_cast<u8>(Shader::Optimization::SharedMemoryBounds(info.pgm_hash)));
    }
    // The render size the game wrote into the shader's code (StaleRenderSize), in every stage.
    {
        Serialization::Writer tail{ar};
        tail.Write(Serialization::RenderSizeMagic);
        tail.Write(info.render_size_literals);
    }
    // CubeGradients: whether its cube map samples were translated with them.
    if (Serialization::ReadsCubeMap(info, spec)) {
        Serialization::Writer tail{ar};
        tail.Write(Serialization::CubeGradientsMagic);
        tail.Write(Serialization::CubeGradientsRecord());
    }
    // UniformBarrierPass (GOW3_UNIFORM_BARRIERS): whether it ran. Last, so earlier builds, which
    // stop at a record they do not know, still read the ones above.
    if (info.sw_stage == Shader::SwStage::Compute) {
        Serialization::Writer tail{ar};
        tail.Write(Serialization::UniformBarriersMagic);
        tail.Write(static_cast<u8>(Shader::Optimization::UniformBarriersOn()));
    }
    // RuntimeVertexStrides: whether a vertex shader reads its strides while it runs.
    if (info.hw_stage == Shader::HwStage::Vertex) {
        Serialization::Writer tail{ar};
        tail.Write(Serialization::RuntimeStridesMagic);
        tail.Write(static_cast<u8>(Shader::RuntimeVertexStrides()));
        tail.Write(Serialization::StepRateReadsMagic);
        tail.Write(info.step_rate_reads);
    }
    // Shader::FlatTables: a shader that reads one, or that still reads memory by address.
    if (info.uses_dma || info.reads_flat_tables) {
        Serialization::Writer tail{ar};
        tail.Write(Serialization::FlatTablesMagic);
        tail.Write(static_cast<u8>((Shader::FlatTables() ? 1 : 0) |
                                   (info.reads_flat_tables ? 2 : 0)));
    }
    // Shader::ConstBufferUniform: which of its buffers are uniform blocks depends on it, and on
    // what this build counts as a constant read.
    if (Serialization::ReadsGuestBuffers(info)) {
        Serialization::Writer tail{ar};
        tail.Write(Serialization::ConstBuffersMagic);
        tail.Write(static_cast<u8>(Shader::ConstBufferUniform()));
    }
    // gow3 6 Dec 2026 (GOW3_VARIANT_RECORD): the translation inputs, after every other record
    // (earlier builds stop at it).
    if (inputs) {
        VariantRecord::Write(ar, *inputs);
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    {
        std::scoped_lock lock{g_binary_hash_mutex};
        g_binary_hashes[HashCombine(pgm_hash, u64(perm_idx))] =
            XXH3_64bits(spv.data(), spv.size() * sizeof(u32));
    }
    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       Serialization::ShaderBinaryName(pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, size_t& perm_idx, u64& binary_hash,
                    VariantRecord::Inputs* inputs = nullptr, bool* has_inputs = nullptr,
                    int* refused_at = nullptr) {
    // gow3 7 Dec 2026: the line of a refusal, for the variant check's reasons.
    const auto refuse = [refused_at](int line) {
        if (refused_at) {
            *refused_at = line;
        }
        return false;
    };
    Serialization::Reader meta{ar};
    if (has_inputs) {
        *has_inputs = false;
    }

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion &&
        meta_version != Serialization::LegacyShaderMetaVersion) {
        return refuse(__LINE__);
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion) {
        return refuse(__LINE__);
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);
    binary_hash = 0;
    if (meta_version == Serialization::ShaderMetaVersion) {
        meta.Read(binary_hash);
    }

    spec.Deserialize(ar);
    info.Deserialize(ar);

    // gow3 10 Nov 2026: the trailing records (RegisterShaderMeta), in any order; zero padding or
    // anything else ends them.
    bool has_tail = false, has_dma_record = false, has_uniform_record = false;
    u8 eligible = 0, applied = 1, dma_at_compile = 0, lds_bounds = 0, uniform_barriers = 0;
    u8 cube_gradients = 0, runtime_strides = 0, flat_tables = 0, const_buffers = 0;
    info.render_size_record = false;
    info.render_size_literals = 0;
    info.step_rate_reads = 3;
    info.reads_flat_tables = false;
    while (ar.Remaining() >= sizeof(u32)) {
        Serialization::Reader tail{ar};
        u32 magic{};
        tail.Read(magic);
        if (magic == Serialization::WorkgroupSplitMagic && ar.Remaining() >= 2 * sizeof(u8)) {
            tail.Read(eligible);
            tail.Read(applied);
            has_tail = true;
        } else if (magic == Serialization::DirectMemoryMagic && ar.Remaining() >= sizeof(u8)) {
            tail.Read(dma_at_compile);
            has_dma_record = true;
        } else if (magic == Serialization::LdsBoundsMagic && ar.Remaining() >= sizeof(u8)) {
            tail.Read(lds_bounds);
        } else if (magic == Serialization::UniformBarriersMagic && ar.Remaining() >= sizeof(u8)) {
            tail.Read(uniform_barriers);
            has_uniform_record = true;
        } else if (magic == Serialization::CubeGradientsMagic && ar.Remaining() >= sizeof(u8)) {
            tail.Read(cube_gradients);
        } else if (magic == Serialization::RuntimeStridesMagic && ar.Remaining() >= sizeof(u8)) {
            tail.Read(runtime_strides);
        } else if (magic == Serialization::StepRateReadsMagic && ar.Remaining() >= sizeof(u8)) {
            tail.Read(info.step_rate_reads);
        } else if (magic == Serialization::FlatTablesMagic && ar.Remaining() >= sizeof(u8)) {
            tail.Read(flat_tables);
            info.reads_flat_tables = (flat_tables & 2) != 0;
        } else if (magic == Serialization::ConstBuffersMagic && ar.Remaining() >= sizeof(u8)) {
            tail.Read(const_buffers);
        } else if (magic == Serialization::RenderSizeMagic && ar.Remaining() >= sizeof(u32)) {
            tail.Read(info.render_size_literals);
            info.render_size_record = true;
        } else if (magic == VariantRecord::RecordMagic) {
            // gow3 6 Dec 2026 (GOW3_VARIANT_RECORD): the translation inputs.
            if (!VariantRecord::Read(ar, inputs)) {
                break;
            }
            if (has_inputs) {
                *has_inputs = inputs != nullptr;
            }
        } else {
            break;
        }
    }
    // gow3 28 Nov 2026: a fragment shader reading a cube map translated with the cube gradients
    // the other way (or before them: no record) compiles again.
    if (Serialization::ReadsCubeMap(info, spec) &&
        cube_gradients != Serialization::CubeGradientsRecord()) {
        return refuse(__LINE__);
    }
    // gow3 22 Dec 2026: a vertex shader with a V# read from memory, translated with the strides
    // read the other way (Shader::RuntimeVertexStrides; before the record: in the code),
    // compiles again.
    if (info.hw_stage == Shader::HwStage::Vertex && Serialization::HasStrideDword(info) &&
        (runtime_strides != 0) != Shader::RuntimeVertexStrides()) {
        return refuse(__LINE__);
    }
    // gow3 24 Dec 2026: a shader that reads memory by address, or a flat table instead, translated
    // with Shader::FlatTables the other way (before the record: off) compiles again.
    if ((info.uses_dma || info.reads_flat_tables) &&
        ((flat_tables & 1) != 0) != Shader::FlatTables()) {
        return refuse(__LINE__);
    }
    // gow3 24 Dec 2026: with Shader::ConstBufferUniform the other way (before the record: off).
    if (Serialization::ReadsGuestBuffers(info) &&
        (const_buffers != 0) != Shader::ConstBufferUniform()) {
        return refuse(__LINE__);
    }
    // A shader translated under the other direct memory access setting compiles again, either way.
    if (has_dma_record &&
        (dma_at_compile != 0) != EmulatorSettings.IsDirectMemoryAccessEnabled()) {
        return refuse(__LINE__);
    }
    // A compute shader translated with the LDS bounds checks the other way (or before them: no
    // record) compiles again once (SharedMemoryBoundsPass, GOW3_LDS_BOUNDS).
    if (info.sw_stage == Shader::SwStage::Compute &&
        (lds_bounds != 0) != Shader::Optimization::SharedMemoryBounds(info.pgm_hash)) {
        return refuse(__LINE__);
    }
    // gow3 14 Nov 2026 (#55): a compute shader translated with UniformBarrierPass the other way
    // compiles again. Metas from before the record compile again too: they were translated with
    // 4 VGPRs too few (FillComputeRuntimeInfo), which the permutation key cannot tell apart.
    if (info.sw_stage == Shader::SwStage::Compute &&
        (!has_uniform_record ||
         (uniform_barriers != 0) != Shader::Optimization::UniformBarriersOn())) {
        return refuse(__LINE__);
    }

    // WorkgroupSplit (shader_recompiler/runtime_info.h): a compute shader cached before the split
    // (no record), or cached with the switch the other way, compiles again when the split would
    // change its binary. Other shaders load as before.
    if (info.sw_stage == Shader::SwStage::Compute) {
        info.cs_split_eligible = has_tail && eligible != 0;
        const auto& cs = spec.runtime_info.hw.cs;
        const bool would_split = Shader::WorkgroupSplitSize(cs.workgroup_size) && !cs.indirect;
        if (would_split && !has_tail) {
            return refuse(__LINE__); // eligibility unknown: translated again once
        }
        if (has_tail && Shader::WorkgroupSplit(info.cs_split_eligible, cs) != applied) {
            return refuse(__LINE__);
        }
    }

    // Motion vertex shaders embed session-local buffer device addresses. They must be
    // recompiled for the current allocation, never loaded from a previous process.
    if (info.hw_stage == Shader::HwStage::Vertex && spec.runtime_info.hw.vs.motion_vectors) {
        return refuse(__LINE__);
    }
    // gow3 3 Nov 2026: shaders cached with direct memory access read guest memory by address;
    // with GOW3_DIRECT_MEMORY_ACCESS=0 they are compiled again without it (the cache holds no
    // trace of the setting, so turning it off in the launcher changed nothing).
    if (info.uses_dma && !EmulatorSettings.IsDirectMemoryAccessEnabled()) {
        return refuse(__LINE__);
    }
    // gow3 2 Nov 2026: the rain's alpha is scaled by the recompiler (GOW3_RAIN_SCALE); caches made
    // before that hold the original, and this small shader compiles in no time.
    if (info.pgm_hash == 0x2288df23) {
        return refuse(__LINE__);
    }
    // gow3 22 Dec 2026: a vertex shader numbered after its fragment shader (before
    // Info::EnterStage): the pipelines now place it elsewhere. A start the rule leaves as it is
    // was valid under both.
    {
        auto placed = spec.start;
        info.EnterStage(placed);
        if (placed.unified != spec.start.unified || placed.buffer != spec.start.buffer ||
            placed.user_data != spec.start.user_data) {
            return refuse(__LINE__);
        }
    }

    fetch_shader_data = spec.fetch_shader_data;
    return true;
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0)) {
        return false;
    }

    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    ASSERT(is_new);

    if (warmup_pool) {
        // The slot stays null until WarmUp moves the built pipeline in (the map may rehash).
        // gow3 9 Dec 2026: compute pipelines from the stored cache (with pipeline binaries
        // pipeline_cache starts empty at every launch: they were compiled again each time and
        // never reached vulkan-pipelines.bin).
        warmup_pool->Push([this, key = compute_key, info = sel.infos[0], module = sel.modules[0],
                           sdata]() mutable {
            auto pipeline = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap,
                                                              profile, StoredPipelineCache(), key,
                                                              *info, module, sdata, true);
            std::scoped_lock lock{warmup_results_mutex};
            warmup_compute.emplace_back(key, std::move(pipeline));
            return true;
        });
    } else {
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       StoredPipelineCache(), compute_key,
                                                       *sel.infos[0], sel.modules[0], sdata, true);
    }

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    sel.graphics_key.Deserialize(ar);

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = sel.graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx)) {
            return false;
        }
    }

    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    ASSERT(is_new);

    if (warmup_pool) {
        warmup_pool->Push([this, key = sel.graphics_key, infos = sel.infos,
                           runtime_infos = sel.runtime_infos, fetch = sel.fetch_shader,
                           modules = sel.modules, sdata]() mutable {
            auto pipeline = std::make_unique<GraphicsPipeline>(
                instance, scheduler, desc_heap, profile, key, *pipeline_cache, infos,
                runtime_infos, fetch, modules, sdata, true);
            std::scoped_lock lock{warmup_results_mutex};
            warmup_graphics.emplace_back(key, std::move(pipeline));
            return true;
        });
    } else {
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
            sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, true);
    }

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    u64 binary_hash{};
    if (!LoadShaderMeta(ar, program->info, sel.fetch_shader, spec, perm_idx, binary_hash) ||
        IsCrowdedShader(program->info.pgm_hash)) {
        return false;
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       Serialization::ShaderBinaryName(program->info.pgm_hash, perm_idx),
                                       spv);
    if (spv.empty() ||
        !BinaryMatchesMeta(spv, binary_hash, program->info.pgm_hash, perm_idx) ||
        StaleRenderSize(program->info, spv)) {
        return false;
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    vk::ShaderModule module{};

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = CompileSPV(EngineShaders::ModuleCode(program->info, spv), instance.GetDevice());
        it_pgm.value() = std::move(program);
    } else {
        const auto& it = std::ranges::find(it_pgm.value()->modules, spec, &Program::Module::spec);
        if (it != it_pgm.value()->modules.end()) {
            // A matching permutation is valid only at its original index. A different index means
            // the store holds entries from more than one cache generation, so this pipeline is
            // left to compile at runtime.
            const auto idx = std::distance(it_pgm.value()->modules.begin(), it);
            if (perm_idx != idx) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                            "preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash, idx);
                return false;
            }
            module = it->module;
        } else {
            module = CompileSPV(EngineShaders::ModuleCode(it_pgm.value()->info, spv),
                                instance.GetDevice());
        }
    }
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    sel.infos[stage] = &it_pgm.value()->info;
    sel.modules[stage] = module;

    return true;
}

std::filesystem::path ExecutableFolder() {
#ifdef _WIN32
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!length || length >= path.size()) {
        return {};
    }
    path.resize(length);
    return std::filesystem::path{path}.parent_path();
#else
    std::error_code error;
    const auto exe = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::filesystem::path{} : exe.parent_path();
#endif
}

std::filesystem::path ShippedShaderFolder() {
    const auto folder = ExecutableFolder();
    return folder.empty() ? folder : folder.parent_path() / "shaders";
}

namespace {
// gow3 5 Dec 2026 (GOW3_SEED_CACHE): a shader cache shipped with the game, one pack file per GPU
// shader profile (seed-cache/*.pack next to the executable, or in GOW3_SEED_CACHE_DIR; made by
// tools/make_seed_cache.py). The pack whose stored profile is this GPU's is attached to the cache
// (DataBase::AttachSeed): its shader descriptions, SPIR-V and pipeline keys are read where the
// cache has none, so those shaders need no translation, and the warm-up and the precompile see its
// pipelines. Their pipeline binaries, which depend on the driver, are made by the precompile
// (GOW3_PRECOMPILE): a seed not seen before (the blob "seed-imported" names the last one) clears
// its stamp. Copying the 30,000 files into the cache instead took 308 s (each new file is
// scanned by the antivirus).
bool AttachSeedCache(const Shader::Profile& profile) {
    const char* env = std::getenv("GOW3_SEED_CACHE");
    if (env && env[0] == '0' && !env[1]) {
        return false;
    }
    auto& db = Storage::DataBase::Instance();
    if (db.LooseFolder().empty()) {
        return false;
    }
    const char* dir_env = std::getenv("GOW3_SEED_CACHE_DIR");
    const std::filesystem::path root =
        dir_env && *dir_env ? std::filesystem::path{dir_env} : ExecutableFolder() / "seed-cache";
    std::error_code error;
    if (root.empty() || !std::filesystem::is_directory(root, error)) {
        return false;
    }
    const auto matches = [&](std::span<const u8> stored_bytes) {
        Shader::Profile stored{};
        if (stored_bytes.size() != sizeof(stored)) {
            return false;
        }
        std::memcpy(&stored, stored_bytes.data(), sizeof(stored));
        return stored == profile;
    };
    const auto started = std::chrono::steady_clock::now();
    std::string id;
    std::filesystem::path attached;
    for (std::filesystem::directory_iterator it(root, error), end; !error && it != end;
         it.increment(error)) {
        if (it->path().extension() == ".pack" && db.AttachSeed(it->path(), matches, id)) {
            attached = it->path();
            break;
        }
    }
    if (attached.empty()) {
        std::printf("Seed cache: none for this GPU's shader profile in %s\n",
                    root.string().c_str());
        return false;
    }
    bool seen = false;
    if (db.Exists(Storage::BlobType::ShaderProfile, "seed-imported")) {
        std::vector<u8> last;
        db.Load(Storage::BlobType::ShaderProfile, "seed-imported", last);
        seen = std::string_view{reinterpret_cast<const char*>(last.data()), last.size()} == id;
    }
    if (!seen) {
        db.Save(Storage::BlobType::ShaderProfile, "seed-imported",
                std::vector<u8>{id.begin(), id.end()});
        // Its pipeline keys have no binaries for this driver yet.
        ForgetPrecompile();
    }
    // The seed's order of use, for a cache without one: the background warm-up then starts with
    // the pipelines a session needs first (it warms up none without an order).
    std::vector<u8> order;
    if (!db.Exists(Storage::BlobType::ShaderProfile, "warmup-order") &&
        db.ReadSeedFile("warmup-order.bin", order)) {
        db.Save(Storage::BlobType::ShaderProfile, "warmup-order", std::move(order));
    }
    std::printf("Seed cache: %s attached%s in %.3f s\n", attached.string().c_str(),
                seen ? "" : " (new: its pipelines are precompiled)",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    std::fflush(stdout);
    return true;
}
} // namespace

void ListStoredShaders(); // vk_pipeline_cache.cpp
void RelistStoredShaders();

bool PipelineCache::CheckCacheProfile() {
    // gow3 6 Dec 2026: once per session (PrepareShaders opens the cache before the warm-up does).
    if (cache_profile_checked) {
        return *cache_profile_checked;
    }
    cache_profile_checked = [this]() -> bool {
        if (!EmulatorSettings.IsPipelineCacheEnabled()) {
            return false;
        }

        Storage::DataBase::Instance().Open();

        // Check if cache is compatible
        std::vector<u8> profile_data{};
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
        if (profile_data.empty()) {
            Storage::DataBase::Instance().FinishPreload();

            profile_data.resize(sizeof(profile));
            std::memcpy(profile_data.data(), &profile, sizeof(profile));
            Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                               std::move(profile_data));
            return AttachSeedCache(profile); // a new cache: the seed's shaders, if any
        }
        if (profile_data.size() != sizeof(Shader::Profile)) {
            LOG_WARNING(Render, "Pipeline cache profile has unexpected size ({} != {})",
                        profile_data.size(), sizeof(Shader::Profile));
        }
        Shader::Profile cached_profile{};
        if (profile_data.size() == sizeof(Shader::Profile)) {
            std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
        }
        if (profile_data.size() != sizeof(Shader::Profile) || cached_profile != profile) {
            // gow3: upstream closed the cache for the session here, so it was never rewritten
            // and every later session compiled every shader again (stutters on each new area).
            // Start a fresh cache for this build and GPU instead.
            LOG_WARNING(Render, "Pipeline cache isn't compatible with current system: rebuilding it");
            // gow3 21 Oct 2026: a profile of the same build but another GPU (hybrid laptops) is kept
            // aside instead, and this GPU's own cache comes back if it was kept (SwapCache).
            if (profile_data.size() == sizeof(Shader::Profile)) {
                const bool restored = Storage::DataBase::Instance().SwapCache(
                    [&](const std::vector<u8>& data) {
                        Shader::Profile stored{};
                        if (data.size() != sizeof(stored)) {
                            return false;
                        }
                        std::memcpy(&stored, data.data(), sizeof(stored));
                        return stored == profile;
                    });
                if (restored) {
                    AttachSeedCache(profile);
                    return true;
                }
            } else {
                Storage::DataBase::Instance().Clear();
            }
            Storage::DataBase::Instance().FinishPreload();
            profile_data.resize(sizeof(profile));
            std::memcpy(profile_data.data(), &profile, sizeof(profile));
            Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                               std::move(profile_data));
            return AttachSeedCache(profile);
        }
        AttachSeedCache(profile);
        return true;
    }();
    if (*cache_profile_checked) {
        ListStoredShaders(); // vk_pipeline_cache.cpp: the stored metas, listed from now on
    }
    return *cache_profile_checked;
}

void PipelineCache::WarmUp(const std::function<void(u32, u32)>& progress) {
    if (!CheckCacheProfile()) {
        return;
    }

    FindCrowdedShaders();
    u32 num_pipelines{};
    u32 num_total_pipelines{};
    const u32 expected =
        u32(Storage::DataBase::Instance().CountBlobs(Storage::BlobType::PipelineKey));
    const auto started = std::chrono::steady_clock::now();
    const u32 warmup_threads = WarmupPool::Threads();
    std::unique_ptr<WarmupPool> pool;
    if (warmup_threads) {
        pool = std::make_unique<WarmupPool>(warmup_threads);
        warmup_pool = pool.get();
    }
    // In parallel mode the screen follows the pipelines built, not the ones read.
    const auto report = [&] {
        if (progress) {
            const u32 done = pool ? pool->built + pool->failed : num_total_pipelines;
            progress(done, std::max(expected, num_total_pipelines));
        }
    };

    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;
            report();

            // gow3 (SpartanPort c22329f): a damaged record is skipped, and the stage selection
            // it left half filled is cleared.
            try {
                Serialization::Archive ar{std::move(data)};
                Serialization::Reader pldata{ar};

                u32 version{};
                pldata.Read(version);
                if (version != Serialization::PipelineKeyVersion) {
                    return;
                }

                u32 is_compute{};
                pldata.Read(is_compute);

                bool result{};
                if (is_compute) {
                    result = LoadComputePipeline(ar);
                } else {
                    result = LoadGraphicsPipeline(ar);
                }

                if (result) {
                    ++num_pipelines;
                }
            } catch (const std::exception&) {
                sel.infos.fill(nullptr);
                sel.modules.fill(nullptr);
                sel.fetch_shader.reset();
            }
        });

    if (pool) {
        pool->Wait(report);
        warmup_pool = nullptr;
        // Every slot was reserved by the loaders; the ones whose build failed stay out.
        for (auto& [key, pipeline] : warmup_graphics) {
            graphics_pipelines[key] = std::move(pipeline);
        }
        for (auto& [key, pipeline] : warmup_compute) {
            compute_pipelines[key] = std::move(pipeline);
        }
        for (auto it = graphics_pipelines.begin(); it != graphics_pipelines.end();) {
            it = it->second ? std::next(it) : graphics_pipelines.erase(it);
        }
        for (auto it = compute_pipelines.begin(); it != compute_pipelines.end();) {
            it = it->second ? std::next(it) : compute_pipelines.erase(it);
        }
        num_pipelines -= pool->failed;
        warmup_graphics.clear();
        warmup_compute.clear();
        pool.reset();
    }
    std::printf("Pipeline warm-up: %u of %u pipelines in %.2f s (%u threads)\n", num_pipelines,
                num_total_pipelines,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
                warmup_threads);
    LOG_INFO(Render, "Preloaded {} pipelines", num_pipelines);
    ReportPipelineBinaryCache();
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::StartOnDemand() {
    CheckCacheProfile();
    Storage::DataBase::Instance().FinishPreload();
    std::printf("Pipeline startup: on demand, no bulk warm-up\n");
}

// gow3: one cached shader stage read by the background warm-up, shared by every cached
// pipeline that uses it. A pool thread fills it; the GPU thread merges it into program_cache
// once (MergeWarmStage).
struct PipelineCache::WarmStage {
    vk::Device device;
    std::unique_ptr<Program> program;
    Shader::StageSpecialization spec{};
    std::optional<Shader::Gcn::FetchShaderData> fetch;
    size_t perm_idx{};
    vk::ShaderModule module{};
    std::once_flag loaded; ///< the first reader that needs it reads it; the others wait
    // GPU thread, from the merge on.
    bool merged = false;
    bool module_kept = false;           ///< the module now belongs to a Program
    const Shader::Info* info = nullptr; ///< null: not usable (read failed or conflict)
    vk::ShaderModule result{};

    ~WarmStage() {
        if (module && !module_kept) {
            device.destroyShaderModule(module);
        }
    }
};

// gow3: StartBackgroundWarmUp. The pool reads the store and builds the pipelines at low
// priority; the GPU thread merges the stages and publishes the pipelines a few at a time.
struct PipelineCache::BackgroundWarmup {
    struct Entry {
        std::chrono::steady_clock::time_point queued;
        bool compute = false;
        GraphicsPipelineKey graphics_key{};
        ComputePipelineKey compute_key{};
        GraphicsPipeline::SerializationSupport sdata{};
        std::array<std::shared_ptr<WarmStage>, MaxShaderStages> stages{};
    };
    struct Built {
        GraphicsPipelineKey graphics_key{};
        ComputePipelineKey compute_key{};
        std::unique_ptr<GraphicsPipeline> graphics;
        std::unique_ptr<ComputePipeline> compute;
    };

    std::unordered_map<u64, std::shared_ptr<WarmStage>> stages; ///< readers, under stages_mutex
    std::mutex stages_mutex;
    std::vector<std::string> order; ///< PipelineKey names, in reading order
    std::atomic<size_t> next_read{0};
    std::atomic<u32> readers_running{0};
    std::chrono::steady_clock::time_point reader_started{};
    WarmupInbox<Entry> read;
    WarmupInbox<Built> built;
    std::atomic<u32> total{0}, done{0};
    std::atomic<bool> reading{true}, stopping{false};
    std::atomic<u64> reader_ns{0}, entry_ns{0}, shader_io_ns{0}, module_ns{0};
    std::atomic<u64> read_queue_ns{0}, build_queue_ns{0}, build_ns{0};
    std::atomic<u32> entries{0}, modules{0}, submitted{0}, completed{0};
    std::atomic<u32> in_order{0}; ///< read first, in the last session's order of use
    u64 pump_ns = 0, pump_max_ns = 0, pump_gap_max_ns = 0;
    u32 batches = 0;
    bool finished = false;
    u32 loaded = 0, threads = 0, readers = 1;
    std::chrono::steady_clock::time_point started, last_batch;
    std::chrono::steady_clock::time_point last_pump{}, last_report{};
    // GOW3_PRECOMPILE (StartPrecompile): the names to check, shared by the precompile jobs.
    std::vector<std::string> precompile_names;
    std::atomic<size_t> precompile_next{0};
    std::atomic<u32> precompile_running{0};
    std::atomic<u32> precompile_checked{0}, precompile_compiled{0}, precompile_had{0};
    std::atomic<u32> precompile_compute{0}, precompile_unusable{0}, precompile_failed{0};
    std::atomic<u64> precompile_wait_ns{0}, precompile_pause_ns{0};
    std::chrono::steady_clock::time_point precompile_started{};
    /// PrecompileProgressName: checked in earlier sessions and in this one (progress_mutex).
    std::unordered_set<u64> precompile_done;
    std::chrono::steady_clock::time_point precompile_saved{};
    size_t precompile_saved_count = 0;
    /// CompilePrepared: nothing else runs, so no pauses, and it reports by itself.
    bool foreground = false;
    std::atomic<u32> precompile_loads{0};
    std::atomic<u64> precompile_load_ns{0}, precompile_build_ns{0};
    std::mutex progress_mutex;
    std::unique_ptr<WarmupPool> pool; ///< last: its jobs use the members above
};

bool PipelineCache::StartBackgroundWarmUp() {
    if (!Storage::DataBase::Instance().ConcurrentReads()) {
        return false;
    }
    if (!CheckCacheProfile()) {
        return true; // nothing cached yet
    }
    background = new BackgroundWarmup;
    auto& warm = *background;
    warm.started = std::chrono::steady_clock::now();
    warm.threads = WarmupThreadCount(std::max(1u, std::thread::hardware_concurrency()));
    // gow3 19 Nov 2026: restoring pipeline binaries, the NVIDIA driver serializes the work: the
    // warm-up took 49-51 s with 6, 3 or 2 threads (13,290 pipelines, GTX 1050 Ti), each restore
    // 17.9, 7.8 and 5.4 ms; six threads only kept four more cores busy while the game started
    // (gameplay 46.2 vs 47.0 FPS). With binaries two threads; compiling (no binaries: Intel, AMD
    // APUs) keeps the count above. GOW3_WARMUP_THREADS=<n> sets it; 0: the count above with
    // binaries too (as before).
    const char* threads_env = std::getenv("GOW3_WARMUP_THREADS");
    const bool old_count = threads_env && threads_env[0] == '0' && !threads_env[1];
    if (!old_count && instance.GetPipelineBinaryGlobalKey().keySize != 0) {
        warm.threads = std::min(warm.threads, 2u);
    }
    if (threads_env && std::atoi(threads_env) > 0) {
        warm.threads = std::clamp(u32(std::atoi(threads_env)), 1u, 16u);
    }
    warm.pool = std::make_unique<WarmupPool>(warm.threads, true);
    // The first job reads the whole store; with one thread the builds queue behind it.
    warm.pool->Push([this, &warm] {
        const auto reader_started = std::chrono::steady_clock::now();
        auto& db = Storage::DataBase::Instance();
        FindCrowdedShaders();
        // gow3 25 Oct 2026: the pipelines the game used last come first (SaveWarmupOrder). In
        // directory order the ones a start needs (menu, the area of the save) were spread over
        // the whole read (~16 s), and the game built ~100 of them itself in its first seconds
        // (frames of 40-130 ms).
        std::vector<std::string> names;
        db.ForEachBlobName(Storage::BlobType::PipelineKey,
                           [&](const std::string& name) { names.push_back(name); });
        warm.total = u32(names.size());
        previous_warm_order = ReadWarmupOrder();
        std::unordered_set<std::string> unread{names.begin(), names.end()};
        std::vector<std::string> order;
        order.reserve(names.size());
        for (const auto& name : previous_warm_order) {
            if (unread.erase(name)) {
                order.push_back(name);
            }
        }
        warm.in_order = u32(order.size());
        // gow3 19 Nov 2026: only the 1,000 pipelines used last are warmed up; the others load
        // on demand when the game first uses them (as GOW3_ON_DEMAND_PIPELINES=1). A session
        // uses ~520 of the ~13,700 cached. Walking route, GTX 1050 Ti, 16 GB, 2 runs each:
        // all warmed 23-25 GB private, 44-48 FPS, worst frames 357-436 ms, warm-up ~50 s; on
        // demand only 5.3 GB, 52 FPS, 644-728 ms; the last 1,000 6.2 GB, 52-53 FPS,
        // 152-191 ms, warm-up ~4 s (the last 2,500: 8 GB, no better). GOW3_WARMUP_LIMIT=<n>
        // sets the count, 0 warms up every cached pipeline as before.
        static const size_t limit = [] {
            const char* env = std::getenv("GOW3_WARMUP_LIMIT");
            return env && *env ? size_t(std::strtoull(env, nullptr, 10)) : size_t{1000};
        }();
        if (limit) {
            if (order.size() > limit) {
                order.resize(limit);
            }
            warm.in_order = u32(order.size());
            warm.total = u32(order.size());
        } else {
            for (auto& name : names) {
                if (unread.contains(name)) {
                    order.push_back(std::move(name));
                }
            }
        }
        warm.order = std::move(order);
        warm.reader_started = reader_started;
        previous_warm_order_read = true;
        // gow3 26 Oct 2026: several readers (half the pool, GOW3_WARMUP_READERS=<n>): one read
        // only ~280-400 entries a second while the game loaded (two small files per new shader
        // stage, ~2.8 ms each), and the session's first pipelines waited behind it.
        static const u32 readers_wanted = [] {
            const char* env = std::getenv("GOW3_WARMUP_READERS");
            return env && *env ? u32(std::strtoul(env, nullptr, 10)) : 0u;
        }();
        const u32 readers = std::clamp(readers_wanted ? readers_wanted : warm.threads / 2, 1u,
                                       warm.threads);
        warm.readers = readers;
        warm.readers_running = readers;
        for (u32 i = 1; i < readers; ++i) {
            warm.pool->Push([this, &warm] {
                ReadWarmEntries(warm);
                return true;
            });
        }
        ReadWarmEntries(warm);
        return true;
    });
    std::printf("Pipeline warm-up: loading in the background (%u threads)\n", warm.threads);
    return true;
}

void PipelineCache::ReadWarmEntries(BackgroundWarmup& warm) {
    auto& db = Storage::DataBase::Instance();
    for (size_t i = warm.next_read.fetch_add(1, std::memory_order_relaxed); i < warm.order.size();
         i = warm.next_read.fetch_add(1, std::memory_order_relaxed)) {
        if (warm.stopping.load(std::memory_order_relaxed)) {
            break;
        }
        std::vector<u8> data;
        db.Load(Storage::BlobType::PipelineKey, warm.order[i], data);
        if (!data.empty()) {
            // gow3: a damaged record is skipped; the reader keeps going.
            try {
                ReadWarmEntry(warm, std::move(data));
            } catch (const std::exception&) {
                warm.done.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // The last reader ends the reading (the GPU thread waits for `reading` to finish up).
    if (warm.readers_running.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        {
            std::scoped_lock lock{warm.stages_mutex};
            warm.stages.clear();
        }
        warm.reader_ns = ElapsedNs(warm.reader_started);
        warm.reading = false;
    }
}

void PipelineCache::ReadWarmEntry(BackgroundWarmup& warm, std::vector<u8>&& data) {
    const auto entry_started = std::chrono::steady_clock::now();
    SCOPE_EXIT { warm.entry_ns += ElapsedNs(entry_started); ++warm.entries; };
    const auto skip = [&] { warm.done.fetch_add(1, std::memory_order_relaxed); };
    Serialization::Archive ar{std::move(data)};
    Serialization::Reader pldata{ar};
    u32 version{};
    pldata.Read(version);
    if (version != Serialization::PipelineKeyVersion) {
        return skip();
    }
    u32 is_compute{};
    pldata.Read(is_compute);

    BackgroundWarmup::Entry entry{};
    entry.compute = is_compute != 0;
    std::array<u64, MaxShaderStages> hashes{};
    if (entry.compute) {
        entry.compute_key.Deserialize(ar);
        ComputePipeline::SerializationSupport sdata{};
        sdata.Deserialize(ar);
        hashes[0] = entry.compute_key.value;
    } else {
        entry.graphics_key.Deserialize(ar);
        entry.sdata.Deserialize(ar);
        for (u32 i = 0; i < MaxShaderStages; ++i) {
            hashes[i] = entry.graphics_key.stage_hashes[i];
        }
    }

    auto& db = Storage::DataBase::Instance();
    for (u32 i = 0; i < MaxShaderStages; ++i) {
        if (!hashes[i]) {
            continue;
        }
        std::shared_ptr<WarmStage> stage;
        {
            std::scoped_lock lock{warm.stages_mutex};
            auto& slot = warm.stages[hashes[i]];
            if (!slot) {
                slot = std::make_shared<WarmStage>();
            }
            stage = slot;
        }
        std::call_once(stage->loaded, [&] {
            stage->device = instance.GetDevice();
            stage->program = std::make_unique<Program>();
            stage->spec.info = &stage->program->info;
            const auto io_started = std::chrono::steady_clock::now();
            u64 module_time = 0;
            std::vector<u8> meta_blob;
            db.Load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", hashes[i]), meta_blob);
            if (!meta_blob.empty()) {
                Serialization::Archive meta_ar{std::move(meta_blob)};
                u64 binary_hash{};
                // gow3: a damaged meta leaves the stage unusable (no module), not thrown out of
                // call_once to every record that shares it.
                bool meta_ok = false;
                try {
                    meta_ok = LoadShaderMeta(meta_ar, stage->program->info, stage->fetch,
                                             stage->spec, stage->perm_idx, binary_hash);
                } catch (const std::exception&) {
                }
                if (meta_ok && !IsCrowdedShader(stage->program->info.pgm_hash)) {
                    std::vector<u32> spv;
                    db.Load(Storage::BlobType::ShaderBinary,
                            Serialization::ShaderBinaryName(stage->program->info.pgm_hash,
                                                            stage->perm_idx),
                            spv);
                    if (!spv.empty() &&
                        BinaryMatchesMeta(spv, binary_hash, stage->program->info.pgm_hash,
                                          stage->perm_idx) &&
                        !StaleRenderSize(stage->program->info, spv)) {
                        const auto module_started = std::chrono::steady_clock::now();
                        stage->module = CompileSPV(
                            EngineShaders::ModuleCode(stage->program->info, spv), stage->device);
                        module_time = ElapsedNs(module_started);
                        warm.module_ns += module_time;
                        ++warm.modules;
                    }
                }
            }
            warm.shader_io_ns += ElapsedNs(io_started) - module_time;
            if (!stage->module) {
                stage->merged = true; // unusable: info stays null
            }
        });
        entry.stages[i] = stage;
    }
    entry.queued = std::chrono::steady_clock::now();
    warm.read.Push(std::move(entry));
}

bool PipelineCache::MergeWarmStage(WarmStage& stage) {
    stage.merged = true;
    const u64 hash = stage.program->info.pgm_hash;
    const auto it_pgm = program_cache.find(hash);
    if (it_pgm == program_cache.end()) {
        Program* program = stage.program.get();
        program->InsertPermut(stage.module, std::move(stage.spec), stage.perm_idx);
        program_cache.emplace(hash, std::move(stage.program));
        stage.module_kept = true;
        stage.result = stage.module;
        stage.info = &program->info;
        return true;
    }
    // The game already uses this shader: its permutations are the ones that count.
    Program& program = *it_pgm->second;
    if (program.pending) {
        return false; // the game is compiling a permutation that takes the next index
    }
    const auto it = std::ranges::find(program.modules, stage.spec, &Program::Module::spec);
    if (it != program.modules.end()) {
        if (size_t(std::distance(program.modules.begin(), it)) != stage.perm_idx) {
            return false;
        }
        stage.result = it->module;
    } else {
        if (stage.perm_idx < program.modules.size() && program.modules[stage.perm_idx].module) {
            return false;
        }
        stage.spec.info = &program.info;
        program.InsertPermut(stage.module, std::move(stage.spec), stage.perm_idx);
        stage.module_kept = true;
        stage.result = stage.module;
    }
    stage.info = &program.info;
    return true;
}

void PipelineCache::PumpWarmUp() {
    if (!background || background->finished) {
        return;
    }
    auto& warm = *background;
    using namespace std::chrono_literals;
    const auto pump_started = std::chrono::steady_clock::now();
    if (warm.last_pump.time_since_epoch().count()) {
        warm.pump_gap_max_ns = std::max(warm.pump_gap_max_ns,
            u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    pump_started - warm.last_pump).count()));
    }
    warm.last_pump = pump_started;
    SCOPE_EXIT {
        const auto ns = ElapsedNs(pump_started);
        warm.pump_ns += ns;
        warm.pump_max_ns = std::max(warm.pump_max_ns, ns);
    };

    // Built pipelines: the first one ready for a key wins (the game may have compiled it).
    for (auto& built : warm.built.Take(64)) {
        const bool kept =
            built.graphics
                ? PublishFirst(graphics_pipelines, built.graphics_key, std::move(built.graphics))
                : PublishFirst(compute_pipelines, built.compute_key, std::move(built.compute));
        warm.loaded += kept;
        warm.done.fetch_add(1, std::memory_order_relaxed);
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - warm.last_batch < 4ms) {
        return;
    }
    warm.last_batch = now;
    ++warm.batches;
    const u32 done = warm.done + warm.pool->failed;
    Gow3Overlay::SetBackgroundLoading(done, std::max(warm.total.load(), done));

    static const std::array<Shader::RuntimeInfo, MaxShaderStages> no_runtime_infos{};
    for (auto& entry : warm.read.Take(32)) {
        warm.read_queue_ns += ElapsedNs(entry.queued);
        if (entry.compute ? compute_pipelines.contains(entry.compute_key)
                          : graphics_pipelines.contains(entry.graphics_key)) {
            warm.done.fetch_add(1, std::memory_order_relaxed); // the game compiled it first
            continue;
        }
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
        std::optional<Shader::Gcn::FetchShaderData> fetch;
        bool usable = true;
        {
            std::unique_lock lock{programs_mutex};
            for (u32 i = 0; i < MaxShaderStages && usable; ++i) {
                if (!entry.stages[i]) {
                    continue;
                }
                auto& stage = *entry.stages[i];
                if (!stage.merged) {
                    MergeWarmStage(stage);
                }
                usable = stage.info != nullptr;
                infos[i] = stage.info;
                modules[i] = stage.result;
                fetch = stage.fetch; // the blocking load keeps the last stage's too
            }
        }
        if (!usable) {
            warm.done.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        ++warm.submitted;
        warm.pool->Push([this, &warm, queued = std::chrono::steady_clock::now(),
                          compute = entry.compute, graphics_key = entry.graphics_key,
                         compute_key = entry.compute_key, sdata = entry.sdata, infos, modules,
                         fetch]() mutable {
            const auto build_started = std::chrono::steady_clock::now();
            warm.build_queue_ns += ElapsedNs(queued);
            SCOPE_EXIT { warm.build_ns += ElapsedNs(build_started); ++warm.completed; };
            BackgroundWarmup::Built built{graphics_key, compute_key};
            if (compute) {
                ComputePipeline::SerializationSupport compute_data{};
                // The stored cache: compute pipelines have no binaries (see LoadComputePipeline).
                built.compute = std::make_unique<ComputePipeline>(
                    instance, scheduler, desc_heap, profile, StoredPipelineCache(), compute_key,
                    *infos[0], modules[0], compute_data, true);
            } else {
                built.graphics = std::make_unique<GraphicsPipeline>(
                    instance, scheduler, desc_heap, profile, graphics_key, *pipeline_cache, infos,
                    no_runtime_infos, fetch, modules, sdata, true);
            }
            warm.built.Push(std::move(built));
            return true;
        });
    }

    if (now - warm.last_report >= 1s) {
        warm.last_report = now;
        std::printf("Warm-up progress: %.2f s, read %u, submitted %u, completed %u, done %u/%u, "
                    "batches %u, reading %u\n",
                    std::chrono::duration<double>(now - warm.started).count(),
                    warm.entries.load(), warm.submitted.load(), warm.completed.load(),
                    warm.done.load(), warm.total.load(), warm.batches, unsigned(warm.reading.load()));
    }

    if (warm.reading || !warm.read.Empty() || !warm.pool->Idle() || !warm.built.Empty()) {
        return;
    }
    std::printf("Pipeline warm-up: %u of %u pipelines in %.2f s in the background (%u threads, "
                "%u reading), %u read first in the order of their last use\n",
                warm.loaded, warm.total.load(),
                std::chrono::duration<double>(now - warm.started).count(), warm.threads,
                warm.readers, warm.in_order.load());
    LOG_INFO(Render, "Preloaded {} pipelines in the background", warm.loaded);
    ReportPipelineBinaryCache();
    std::printf("Warm-up profile: reader wall %.3f s, entries %.3f s, shader IO/meta %.3f s, "
                "modules %.3f s (%u); GPU pump %.3f s, max %.3f ms, gap max %.3f ms, "
                "batches %u; builds %.3f thread-s, read queue %.3f item-s, "
                "build queue %.3f item-s\n",
                warm.reader_ns.load() / 1e9, warm.entry_ns.load() / 1e9,
                warm.shader_io_ns.load() / 1e9, warm.module_ns.load() / 1e9, warm.modules.load(),
                warm.pump_ns / 1e9, warm.pump_max_ns / 1e6, warm.pump_gap_max_ns / 1e6,
                warm.batches, warm.build_ns.load() / 1e9, warm.read_queue_ns.load() / 1e9,
                warm.build_queue_ns.load() / 1e9);
    std::printf("Pipeline binary profile: keys %.3f thread-s, disk/decode/migration %.3f thread-s, "
                "binary handles %.3f thread-s, driver restore %.3f thread-s, "
                "driver compile %.3f thread-s\n",
                binary_key_ns.load() / 1e9, binary_load_ns.load() / 1e9,
                binary_handles_ns.load() / 1e9, binary_restore_ns.load() / 1e9,
                binary_compile_ns.load() / 1e9);
    Storage::DataBase::Instance().ReportPacks();
    Storage::DataBase::Instance().ReportPrepared();
    Storage::DataBase::Instance().ReportSeed();
    // gow3 13 Nov 2026: the packs written from the warm-up's reads, for the next start.
    Storage::DataBase::Instance().FinishPacks();
    extern std::atomic<u64> g_gow3_pipeline_total_ns, g_gow3_pipeline_driver_ns;
    extern std::atomic<u32> g_gow3_pipelines_built;
    const u32 built = std::max(1u, g_gow3_pipelines_built.load());
    std::printf("Pipeline build time: %u graphics pipelines, %.1f ms each (driver %.1f ms, the rest "
                "%.1f ms), %.1f s in all\n",
                built, g_gow3_pipeline_total_ns / 1e6 / built, g_gow3_pipeline_driver_ns / 1e6 / built,
                (g_gow3_pipeline_total_ns - g_gow3_pipeline_driver_ns) / 1e6 / built,
                g_gow3_pipeline_total_ns / 1e9);
    // The idle threads stay parked (StopWarmUp).
    warm.finished = true;
    Gow3Overlay::SetBackgroundLoading(0, 0);
    Storage::DataBase::Instance().FinishPreload();
    StartPrecompile(warm);
    CheckVariantRecords();
}

void PipelineCache::CheckVariantRecords() {
    const char* env = std::getenv("GOW3_VARIANT_CHECK_CACHE");
    if (!env || (env[0] != '1' && env[0] != '2')) {
        return;
    }
    // 2: only which metas have usable recorded inputs (no replay).
    const bool count_only = env[0] == '2';
    std::thread([this, count_only] {
        auto& db = Storage::DataBase::Instance();
        std::vector<std::string> names;
        db.ForEachBlobName(Storage::BlobType::ShaderMeta,
                           [&](const std::string& name) { names.push_back(name); });
        u32 metas = 0, with_inputs = 0, identical = 0, no_binary = 0, failed = 0, reported = 0;
        std::unordered_map<u64, u64> code_by_hash; // pgm hash -> XXH3 of its recorded code
        u32 code_conflicts = 0;
        // GOW3_VARIANT_CODE_DUMP=<file>: each recorded code once (u64 hash, u32 stage, u32 words,
        // the words), for tools/tlou_shader_locations.py --codes.
        std::FILE* code_dump = nullptr;
        if (const char* dump = std::getenv("GOW3_VARIANT_CODE_DUMP")) {
            code_dump = std::fopen(dump, "wb");
        }
        std::unordered_set<u64> dumped;
        std::map<int, u32> refused; // LoadShaderMeta's line, -1 no inputs, -2 exception
        const bool from_files = ShaderLocations::Available();
        const char* export_path = std::getenv("GOW3_SHADER_LIST_EXPORT");
        std::vector<VariantRecord::Inputs> exported;
        u32 file_identical = 0, file_failed = 0, file_missing = 0, file_other_code = 0;
        u32 file_reported = 0;
        double file_seconds = 0;
        const auto start = std::chrono::steady_clock::now();
        for (const auto& name : names) {
            // The walkers of the meta read here and of its replays never run (srt.h).
            Shader::ScratchWalkerScope scratch_walkers;
            std::vector<u8> blob;
            db.Load(Storage::BlobType::ShaderMeta, name, blob);
            if (blob.empty()) {
                continue;
            }
            ++metas;
            Program program;
            Shader::StageSpecialization spec{};
            spec.info = &program.info;
            size_t perm_idx{};
            u64 binary_hash{};
            VariantRecord::Inputs inputs;
            bool has_inputs = false;
            try {
                Serialization::Archive ar{std::move(blob)};
                std::optional<Shader::Gcn::FetchShaderData> fetch;
                int refused_at = 0;
                if (!LoadShaderMeta(ar, program.info, fetch, spec, perm_idx, binary_hash, &inputs,
                                    &has_inputs, &refused_at)) {
                    ++refused[refused_at];
                    continue;
                }
                if (!has_inputs) {
                    ++refused[-1];
                    continue;
                }
            } catch (...) {
                ++refused[-2];
                continue;
            }
            ++with_inputs;
            if (export_path) {
                exported.push_back(inputs);
            }
            const u64 code_hash = XXH3_64bits(inputs.code.data(), inputs.code.size() * sizeof(u32));
            if (const auto [it, added] = code_by_hash.try_emplace(inputs.hash, code_hash);
                !added && it->second != code_hash) {
                ++code_conflicts;
            }
            if (code_dump && dumped.insert(inputs.hash ^ code_hash).second) {
                const u32 stage = u32(inputs.hw_stage), words = u32(inputs.code.size());
                std::fwrite(&inputs.hash, sizeof(u64), 1, code_dump);
                std::fwrite(&stage, sizeof(u32), 1, code_dump);
                std::fwrite(&words, sizeof(u32), 1, code_dump);
                std::fwrite(inputs.code.data(), sizeof(u32), words, code_dump);
            }
            if (count_only) {
                continue;
            }
            std::vector<u32> stored;
            db.Load(Storage::BlobType::ShaderBinary,
                    Serialization::ShaderBinaryName(inputs.hash, perm_idx), stored);
            if (stored.empty()) {
                ++no_binary;
                continue;
            }
            const char* error = nullptr;
            const auto replayed = VariantRecord::Replay(inputs, profile, error);
            if (!error && replayed == stored) {
                ++identical;
            } else {
                ++failed;
                if (reported++ < 30) {
                    std::printf("Variant check: shader %016llx permutation %zu: %s\n",
                                static_cast<unsigned long long>(inputs.hash), perm_idx,
                                error ? error : "another binary");
                }
            }
            if (!from_files) {
                continue;
            }
            // The same translation with the code read from the game's files
            // (GOW3_SHADER_LOCATIONS, vk_shader_locations.h) instead of the recorded code.
            const auto read_start = std::chrono::steady_clock::now();
            const char* file_error = nullptr;
            auto file_code = ShaderLocations::Code(inputs.hash, file_error);
            file_seconds +=
                std::chrono::duration<double>(std::chrono::steady_clock::now() - read_start)
                    .count();
            if (file_code.empty()) {
                ++file_missing;
                if (file_reported++ < 30) {
                    std::printf("Variant check: shader %016llx from the game files: %s\n",
                                static_cast<unsigned long long>(inputs.hash), file_error);
                }
                continue;
            }
            if (file_code != inputs.code) {
                ++file_other_code;
                if (file_reported++ < 30) {
                    size_t first = 0;
                    while (first < std::min(file_code.size(), inputs.code.size()) &&
                           file_code[first] == inputs.code[first]) {
                        ++first;
                    }
                    std::printf("Variant check: shader %016llx: the game files' code differs from "
                                "the recorded one (%zu and %zu dwords, first difference at %zu)\n",
                                static_cast<unsigned long long>(inputs.hash), file_code.size(),
                                inputs.code.size(), first);
                }
            }
            auto from_file = inputs;
            from_file.code = std::move(file_code);
            const char* replay_error = nullptr;
            const auto file_replayed = VariantRecord::Replay(from_file, profile, replay_error);
            if (!replay_error && file_replayed == stored) {
                ++file_identical;
            } else {
                ++file_failed;
            }
        }
        if (code_dump) {
            std::fclose(code_dump);
        }
        if (export_path && *export_path) {
            ExportShaderList(exported, export_path);
        }
        if (from_files) {
            std::printf("Variant check from the game files: %u translated identical, %u "
                        "different, %u not found, %u with code other than the recorded one; "
                        "reading %.1f s\n",
                        file_identical, file_failed, file_missing, file_other_code, file_seconds);
        }
        for (const auto& [line, n] : refused) {
            std::printf("Variant check: %u metas left out (%s %d)\n", n,
                        line == -1 ? "no inputs" : line == -2 ? "unreadable" : "refused at line",
                        line);
        }
        std::printf("Variant check: %u metas, %u with recorded inputs: %u replayed identical, "
                    "%u different, %u without a binary; %zu shaders, %u with two codes; %.1f s\n",
                    metas, with_inputs, identical, failed, no_binary, code_by_hash.size(),
                    code_conflicts,
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        std::fflush(stdout);
    }).detach();
}

namespace {
/// The build's layouts a shader list's records and keys are stored in (vk_shader_list.h).
u64 ShaderListLayout() {
    const u64 parts[] = {sizeof(Shader::RuntimeInfo),
                         sizeof(Shader::Backend::Bindings),
                         sizeof(AmdGpu::Buffer),
                         sizeof(Shader::Gcn::VertexAttribute),
                         sizeof(GraphicsPipelineKey),
                         sizeof(ComputePipelineKey),
                         Serialization::PipelineKeyVersion};
    return XXH3_64bits(parts, sizeof(parts));
}

/// The shader stages (permutation hashes, the metas' names) a stored pipeline key combines.
bool KeyStages(const std::vector<u8>& blob, std::vector<u64>& stages) {
    stages.clear();
    try {
        Serialization::Archive ar{std::vector<u8>{blob}};
        Serialization::Reader r{ar};
        u32 version{}, kind{};
        r.Read(version);
        r.Read(kind);
        if (version != Serialization::PipelineKeyVersion) {
            return false;
        }
        if (kind == 0) {
            GraphicsPipelineKey key{};
            key.Deserialize(ar);
            for (const auto hash : key.stage_hashes) {
                if (hash) {
                    stages.push_back(hash);
                }
            }
        } else {
            ComputePipelineKey key{};
            key.Deserialize(ar);
            stages.push_back(key.value);
        }
    } catch (...) {
        return false;
    }
    return !stages.empty();
}

/// gow3 23 Dec 2026: a listed pipeline key with its stages renumbered as this cache numbers them
/// (`numbers`: listed permutation hash -> the cache's). False when a stage is not in the cache.
/// The name is the key's hash, as RegisterPipelineData gives it.
bool RenumberKey(std::string& name, std::vector<u8>& blob,
                 const std::unordered_map<u64, u64>& numbers) {
    constexpr size_t KeyAt = 2 * sizeof(u32); // after the version and the kind
    static_assert(offsetof(GraphicsPipelineKey, stage_hashes) == 0);
    static_assert(sizeof(ComputePipelineKey) == sizeof(u64));
    u32 kind{};
    if (blob.size() < KeyAt + sizeof(u64)) {
        return false;
    }
    std::memcpy(&kind, blob.data() + sizeof(u32), sizeof(kind));
    if (kind == 0 && blob.size() < KeyAt + sizeof(GraphicsPipelineKey)) {
        return false;
    }
    bool changed = false;
    for (size_t stage = 0; stage < (kind == 0 ? size_t(MaxShaderStages) : 1); ++stage) {
        u8* const at = blob.data() + KeyAt + stage * sizeof(u64);
        u64 hash{};
        std::memcpy(&hash, at, sizeof(hash));
        if (!hash) {
            continue;
        }
        const auto number = numbers.find(hash);
        if (number == numbers.end()) {
            return false;
        }
        changed |= number->second != hash;
        std::memcpy(at, &number->second, sizeof(u64));
        if (kind != 0) {
            name = fmt::format("c_{:#018x}", number->second);
        }
    }
    if (kind == 0 && changed) {
        name = fmt::format("g_{:#018x}",
                           XXH3_64bits(blob.data() + KeyAt, sizeof(GraphicsPipelineKey)));
    }
    return true;
}

/// The variants a cache already holds of one shader, by permutation number.
struct StoredVariants {
    struct Slot {
        std::optional<Shader::StageSpecialization> spec; ///< empty: could not be read
        bool loads{}; ///< this build uses it (else it would be translated again)

        bool Holds(const Shader::StageSpecialization& other) const { // as the game's own lookup
            return spec && spec->buffers.size() == other.buffers.size() &&
                   spec->images.size() == other.images.size() &&
                   spec->samplers.size() == other.samplers.size() && *spec == other;
        }
    };
    std::vector<Slot> slots;
    std::vector<std::unique_ptr<Shader::Info>> infos; ///< the specializations point at these
    Shader::Info* info{};                             ///< of the first variant that loads

    std::optional<size_t> Find(const Shader::StageSpecialization& spec) const {
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].loads && slots[i].Holds(spec)) {
                return i;
            }
        }
        return std::nullopt;
    }
    /// The slot a new variant goes to: one that held it and no longer loads, else the first one
    /// that does not load, else a new one.
    size_t Free(const Shader::StageSpecialization& spec) const {
        size_t free = slots.size();
        for (size_t i = slots.size(); i-- > 0;) {
            if (!slots[i].loads) {
                if (slots[i].Holds(spec)) {
                    return i;
                }
                free = i;
            }
        }
        return free;
    }
};

StoredVariants ReadStoredVariants(u64 hash) {
    auto& db = Storage::DataBase::Instance();
    StoredVariants stored;
    for (size_t perm = 0; perm < 1024; ++perm) {
        const auto name = fmt::format("{:#018x}", HashCombine(hash, u64(perm)));
        if (!db.Exists(Storage::BlobType::ShaderMeta, name)) {
            break;
        }
        auto& slot = stored.slots.emplace_back();
        std::vector<u8> blob;
        db.Load(Storage::BlobType::ShaderMeta, name, blob);
        if (blob.empty() ||
            !db.Exists(Storage::BlobType::ShaderBinary, StoredBinaryName(hash, perm))) {
            continue;
        }
        auto& info = *stored.infos.emplace_back(std::make_unique<Shader::Info>());
        Shader::StageSpecialization spec{};
        std::optional<Shader::Gcn::FetchShaderData> fetch;
        size_t perm_idx{};
        u64 binary_hash{};
        try {
            Serialization::Archive ar{std::move(blob)};
            slot.loads = LoadShaderMeta(ar, info, fetch, spec, perm_idx, binary_hash);
        } catch (...) {
            slot.loads = false;
            continue;
        }
        if (perm_idx != perm || info.pgm_hash != hash) {
            slot.loads = false; // refused before it was read, or another shader's
            continue;
        }
        if (slot.loads && !stored.info) {
            stored.info = &info;
        }
        spec.info = &info;
        slot.spec = std::move(spec);
    }
    return stored;
}
} // namespace

void PipelineCache::ExportShaderList(const std::vector<VariantRecord::Inputs>& variants,
                                     const char* path) {
    auto& db = Storage::DataBase::Instance();
    ShaderList::List list;
    std::unordered_set<u64> listed; // permutation hashes
    for (const auto& inputs : variants) {
        ShaderList::Listed entry;
        entry.inputs = inputs;
        entry.inputs.code.clear();
        entry.code_words = u32(inputs.code.size());
        listed.insert(HashCombine(inputs.hash, u64(inputs.permutation)));
        list.variants.push_back(std::move(entry));
    }
    std::ranges::sort(list.variants, [](const auto& a, const auto& b) {
        return std::pair{a.inputs.hash, a.inputs.permutation} <
               std::pair{b.inputs.hash, b.inputs.permutation};
    });
    std::vector<std::string> names;
    db.ForEachBlobName(Storage::BlobType::PipelineKey,
                       [&](const std::string& name) { names.push_back(name); });
    std::ranges::sort(names);
    u32 left_out = 0;
    std::vector<u64> stages;
    for (const auto& name : names) {
        std::vector<u8> blob;
        db.Load(Storage::BlobType::PipelineKey, name, blob);
        // Only pipelines whose every stage is a listed variant.
        if (blob.empty() || !KeyStages(blob, stages) ||
            !std::ranges::all_of(stages, [&](u64 hash) { return listed.contains(hash); })) {
            ++left_out;
            continue;
        }
        list.keys.emplace_back(name, std::move(blob));
    }
    if (db.Exists(Storage::BlobType::ShaderProfile, "warmup-order")) {
        db.Load(Storage::BlobType::ShaderProfile, "warmup-order", list.warmup_order);
    }
    const bool written = ShaderList::Write(std::filesystem::path{path}, list, ShaderListLayout());
    std::printf("Shader list: %zu variants, %zu pipeline keys (%u left out: a stage without "
                "recorded inputs), warm-up order of %zu bytes %s %s\n",
                list.variants.size(), list.keys.size(), left_out, list.warmup_order.size(),
                written ? "written to" : "NOT written to", path);
    std::fflush(stdout);
}

void PipelineCache::PrepareShaders(const std::function<void(u32, u32)>& progress) {
    // Opt-in since 7 Dec 2026 (GOW3_SHADER_PREP=1, a launcher option): the whole-game list takes
    // minutes at the first start (most of them in CompilePrepared).
    const char* env = std::getenv("GOW3_SHADER_PREP");
    if (!env || env[0] != '1' || env[1] || !EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }
    std::filesystem::path path;
    if (const char* list_env = std::getenv("GOW3_SHADER_LIST"); list_env && *list_env) {
        path = list_env;
    } else {
        const auto folder = ShippedShaderFolder();
        if (folder.empty()) {
            return;
        }
        path = folder / "tlou_shader_list.bin";
    }
    std::error_code fs_error;
    if (!std::filesystem::is_regular_file(path, fs_error)) {
        return;
    }
    CheckCacheProfile();
    auto& db = Storage::DataBase::Instance();
    if (!db.IsOpened()) {
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    ShaderList::List list;
    u64 id{};
    std::string error;
    if (!ShaderList::Read(path, ShaderListLayout(), list, id, error)) {
        std::printf("Shader preparation: %s: %s\n", path.string().c_str(), error.c_str());
        std::fflush(stdout);
        if (ShaderResources::OutputPath()) {
            std::_Exit(1);
        }
        return;
    }
    if (const char* output = ShaderResources::OutputPath()) {
        // gow3 22 Dec 2026: a tool run (vk_shader_resources.h); nothing goes in the cache.
        const bool written = ShaderResources::Dump(list, profile, output);
        std::fflush(stdout);
        std::_Exit(written ? 0 : 1);
    }
    // The list's id, then (gow3 23 Dec 2026) the prepared pack's, for a cache that has one: a
    // pack that is gone or damaged means preparing again. A build that does not know the pack
    // finds a longer stamp than its own and prepares too.
    const auto stamp_of = [&] {
        std::vector<u8> stamp(sizeof(u64));
        // gow3 24 Dec 2026: with what this build translates differently from the ones before it
        // (Shader::FlatTables, ConstBufferUniform, PixelCenterInputs), so a cache they prepared
        // gets those shaders at the start too (LoadShaderMeta refuses them), not while playing.
        const u64 how = (Shader::FlatTables() ? 1 : 0) | ShaderForms();
        const u64 made_as = how ? HashCombine(id, how) : id;
        std::memcpy(stamp.data(), &made_as, sizeof(made_as));
        if (const u64 pack = db.PreparedId()) {
            stamp.resize(2 * sizeof(u64));
            std::memcpy(stamp.data() + sizeof(u64), &pack, sizeof(pack));
        }
        return stamp;
    };
    if (db.Exists(Storage::BlobType::ShaderProfile, "shader-list")) {
        std::vector<u8> prepared;
        db.Load(Storage::BlobType::ShaderProfile, "shader-list", prepared);
        if (prepared == stamp_of()) {
            // gow3 11 Dec 2026: a cache prepared before the full write wait below (release
            // 0.6.6) may hold a precompile stamp written over a store whose keys were still
            // queued: its prepared pipelines never got binaries. Precompile once more.
            if (!db.Exists(Storage::BlobType::ShaderProfile, std::string{PreparedKeysWrittenName})) {
                ForgetPrecompile();
                db.Save(Storage::BlobType::ShaderProfile, std::string{PreparedKeysWrittenName},
                        std::vector<u8>{1});
                db.Flush(std::chrono::seconds(10)); // before StartPrecompile reads the stamp
                std::printf("Shader preparation: the prepared pipelines are precompiled again "
                            "(their keys were written after the last precompile)\n");
            }
            std::printf("Shader preparation: nothing to do (this cache was prepared from %s)\n",
                        path.filename().string().c_str());
            std::fflush(stdout);
            return;
        }
    }
    if (!ShaderLocations::Available()) {
        std::printf("Shader preparation: no shader location index; the shaders compile when the "
                    "game first uses them\n");
        std::fflush(stdout);
        return;
    }

    // One job per shader: its permutations in order, the first one's info written in every meta
    // (as a session writes them: the program's info, vk_pipeline_cache.cpp PublishShaders).
    std::map<u64, std::vector<const ShaderList::Listed*>> by_hash;
    for (const auto& entry : list.variants) {
        by_hash[entry.inputs.hash].push_back(&entry);
    }
    // gow3 23 Dec 2026: a shader the cache already has (played, or prepared from an earlier list)
    // keeps its permutations, numbered as they are: its pipelines name them by number. The listed
    // variants it lacks are added after them (or in place of ones this build does not load), and
    // the listed pipelines are renumbered. Until then such a shader was skipped whole, so a cache
    // prepared from one list never got the next list's variants of the same shaders.
    std::vector<u64> hashes;
    u32 total = 0;
    const bool one_pack = db.BeginPrepared(); // prepared_pack.h; else a file per blob
    for (auto& [hash, entries] : by_hash) {
        std::ranges::sort(entries, {}, [](const auto* e) { return e->inputs.permutation; });
        hashes.push_back(hash);
        total += u32(entries.size());
    }
    std::atomic<size_t> next{0};
    std::atomic<u32> done{0}, failed{0}, cached{0}, no_room{0};
    std::mutex written_mutex;
    std::unordered_map<u64, u64> numbers; // listed permutation hash -> the cache's
    std::unordered_set<u64> replaced;     // permutation hashes whose old variant did not load
    std::atomic<u32> reported{0};
    const auto work = [&] {
        Common::SetCurrentThreadName("ShaderPrep");
        for (size_t i; (i = next.fetch_add(1)) < hashes.size();) {
            const u64 hash = hashes[i];
            const auto& entries = by_hash[hash];
            // The walkers of this shader's replays are only written into its metas (srt.h); the
            // first permutation's, kept in program_info, until the last meta is written.
            Shader::ScratchWalkerScope scratch_walkers;
            const char* why = nullptr;
            const auto code = ShaderLocations::Code(hash, why);
            StoredVariants stored = ReadStoredVariants(hash);
            const size_t stored_count = stored.slots.size();
            size_t perm = 0;
            for (; perm < entries.size(); ++perm) {
                const auto& listed = *entries[perm];
                if (listed.inputs.permutation != perm) {
                    why = "its permutations are not numbered from 0";
                    break;
                }
                if (code.empty() || code.size() != listed.code_words) {
                    why = why ? why : "the game files' code has another length";
                    break;
                }
                VariantRecord::Inputs inputs = listed.inputs;
                inputs.code = code;
                VariantRecord::Replayed out;
                auto spv = VariantRecord::Replay(inputs, profile, why, &out);
                if (spv.empty() || !out.spec) {
                    why = why ? why : "no translation";
                    break;
                }
                const u64 listed_hash = HashCombine(hash, u64(perm));
                if (const auto same = stored.Find(*out.spec)) {
                    std::scoped_lock lock{written_mutex};
                    numbers.emplace(listed_hash, HashCombine(hash, u64(*same)));
                    ++cached;
                    ++done;
                    continue;
                }
                const size_t slot = stored.Free(*out.spec);
                if (stored_count != 0 && slot + 1 >= CrowdedShaderVersions) {
                    ++no_room; // one more and the next start would drop them all
                    ++done;
                    continue;
                }
                if (!stored.info) {
                    stored.info =
                        stored.infos.emplace_back(std::make_unique<Shader::Info>(std::move(*out.info)))
                            .get();
                } else {
                    if (out.info->sw_stage == Shader::SwStage::Compute) {
                        stored.info->cs_split_eligible = out.info->cs_split_eligible;
                    }
                    stored.info->flattened_ud_buf = inputs.flat;
                }
                stored.info->user_data = {};
                Shader::StageSpecialization spec = std::move(*out.spec);
                spec.info = stored.info;
                const u64 perm_hash = HashCombine(hash, u64(slot));
                RegisterShaderBinary(std::move(spv), hash, slot);
                RegisterShaderMeta(*stored.info, spec.fetch_shader_data, spec, perm_hash, slot,
                                   VariantRecord::RecordOn() ? &inputs : nullptr);
                if (slot == stored.slots.size()) {
                    stored.slots.emplace_back();
                }
                const bool another = slot < stored_count && !stored.slots[slot].Holds(spec);
                stored.slots[slot] = {std::move(spec), true};
                {
                    std::scoped_lock lock{written_mutex};
                    numbers.emplace(listed_hash, perm_hash);
                    if (another) {
                        replaced.insert(perm_hash);
                    }
                }
                ++done;
            }
            if (perm < entries.size()) {
                failed += u32(entries.size() - perm);
                done += u32(entries.size() - perm);
                if (reported.fetch_add(1) < 20) {
                    std::printf("Shader preparation: shader %016llx permutation %zu: %s\n",
                                static_cast<unsigned long long>(hash), perm,
                                why ? why : "failed");
                }
            }
        }
    };
    const u32 threads = std::clamp(std::thread::hardware_concurrency(), 3u, 64u) - 2u;
    std::vector<std::thread> workers;
    for (u32 t = 0; t < threads && t < hashes.size(); ++t) {
        workers.emplace_back(work);
    }
    if (!workers.empty()) {
        progress(0, total);
    }
    while (done.load() < total) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        progress(done.load(), total);
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const double translate_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    // The cache's own pipelines of a variant that was replaced: their number means another one now.
    std::unordered_set<std::string> removed;
    std::vector<u64> stages;
    if (!replaced.empty()) {
        std::vector<std::string> names;
        db.ForEachBlobName(Storage::BlobType::PipelineKey,
                           [&](const std::string& name) { names.push_back(name); });
        // Tens of thousands of small files: 4.5 ms each when read one at a time.
        std::atomic<size_t> next_key{0}, read{0};
        const auto check = [&] {
            std::vector<u64> combined;
            for (size_t i; (i = next_key.fetch_add(1)) < names.size(); ++read) {
                std::vector<u8> blob;
                db.Load(Storage::BlobType::PipelineKey, names[i], blob);
                if (!blob.empty() && KeyStages(blob, combined) &&
                    std::ranges::any_of(combined,
                                        [&](u64 hash) { return replaced.contains(hash); })) {
                    db.Remove(Storage::BlobType::PipelineKey, names[i]);
                    std::scoped_lock lock{written_mutex};
                    removed.insert(names[i]);
                }
            }
        };
        workers.clear();
        for (u32 t = 0; t < threads; ++t) {
            workers.emplace_back(check);
        }
        while (read.load() < names.size()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            progress(u32(read.load()), u32(names.size()));
        }
        for (auto& worker : workers) {
            worker.join();
        }
    }

    // The listed pipelines whose every stage the cache holds now (its own are kept).
    u32 keys = 0, looked = 0;
    for (const auto& [listed_name, listed_blob] : list.keys) {
        if ((++looked & 255) == 0) {
            progress(looked, u32(list.keys.size()));
        }
        std::string name = listed_name;
        std::vector<u8> blob = listed_blob;
        if (!KeyStages(blob, stages) || !RenumberKey(name, blob, numbers) ||
            (!removed.contains(name) && db.Exists(Storage::BlobType::PipelineKey, name))) {
            continue;
        }
        db.Save(Storage::BlobType::PipelineKey, name, std::move(blob));
        ++keys;
    }
    if (keys) {
        // Their pipeline binaries are made by the precompile (StartPrecompile).
        ForgetPrecompile();
    }
    if (!list.warmup_order.empty() && !db.Exists(Storage::BlobType::ShaderProfile, "warmup-order")) {
        db.Save(Storage::BlobType::ShaderProfile, "warmup-order",
                std::vector<u8>{list.warmup_order});
    }
    db.Save(Storage::BlobType::ShaderProfile, std::string{PreparedKeysWrittenName},
            std::vector<u8>{1});
    // gow3 11 Dec 2026: every write lands before the warm-up and the precompile list the store.
    // A 120 s bound timed out on a GTX 1050 Ti PC (~67,000 small files, ~200 a second, ~5 min):
    // both listed 0 pipelines and the precompile stamped the store done, so the prepared
    // pipelines were built by the game in play (a 5.7 s frame after the first load on a cold
    // driver cache). The write progress shows on the same bar; a stalled disk still ends the
    // wait after 15 minutes.
    const auto writes_started = std::chrono::steady_clock::now();
    const u32 writes_total = u32(std::max<size_t>(db.PendingWrites(), 1));
    bool stored = true;
    while (!db.Flush(std::chrono::milliseconds(250))) {
        const u32 pending = u32(std::min<size_t>(db.PendingWrites(), writes_total));
        progress(writes_total - pending, writes_total);
        if (std::chrono::steady_clock::now() - writes_started > std::chrono::minutes(15)) {
            std::printf("Shader preparation: %u cache writes still pending after 15 minutes\n",
                        pending);
            stored = false;
            break;
        }
    }
    Storage::PreparedPack::WriteResult pack;
    if (one_pack) {
        pack = db.FinishPrepared();
        stored = pack.written;
        if (pack.written) {
            std::printf("Shader preparation: %zu files in prepared.pack (%.1f MiB; %.1f MiB of new "
                        "ones before compression, %zu from the pack before)\n",
                        pack.files, pack.bytes / 1048576.0, pack.raw_bytes / 1048576.0, pack.kept);
        } else {
            std::printf("Shader preparation: prepared.pack could not be written (is the disk full?): "
                        "the shaders compile when the game first uses them\n");
        }
    }
    // The stamp last, when everything it stands for is on the disk: a game closed before it
    // prepares again.
    if (stored && (done.load() > failed.load() || hashes.empty())) {
        db.Save(Storage::BlobType::ShaderProfile, "shader-list", stamp_of());
        db.Flush(std::chrono::seconds(10));
    }
    const double write_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - writes_started).count();
    if (done.load() > failed.load() || keys) {
        cache_profile_checked = true; // the warm-up has a cache to load now
        RelistStoredShaders();        // vk_pipeline_cache.cpp: the list made at the start is old
    }
    std::printf("Shader preparation: %u variants of %zu shaders translated from the game files "
                "(%u failed, %u of them already cached, %zu replaced, %u without room) and %u pipeline "
                "keys stored (%zu old ones removed) from %s in %.1f s "
                "(translation %.1f s, %u threads; waiting for the disk writes %.1f s)\n",
                done.load() - failed.load(), hashes.size(), failed.load(), cached.load(),
                replaced.size(), no_room.load(), keys, removed.size(),
                path.filename().string().c_str(),
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
                translate_seconds, threads, write_seconds);
    std::fflush(stdout);
}

namespace {
/// The stamp of a build that keeps a file per pipeline.
std::vector<u8> PrecompileFilesStamp(const vk::PipelineBinaryKeyKHR& global) {
    std::vector<u8> stamp{global.key.begin(), global.key.begin() + global.keySize};
    if (const u64 forms = ShaderForms()) {
        constexpr std::string_view mark = "forms";
        stamp.insert(stamp.end(), mark.begin(), mark.end());
        stamp.push_back(static_cast<u8>(forms));
    }
    return stamp;
}

/// gow3 24 Dec 2026: with the pipelines in one file (pipeline_store.h) the stamp says so: a build
/// from before it does not find them there, and checks the pipelines again.
std::vector<u8> PrecompileStamp(const vk::PipelineBinaryKeyKHR& global) {
    auto stamp = PrecompileFilesStamp(global);
    if (Storage::DataBase::Instance().HasPipelineStore()) {
        constexpr std::string_view mark = "store";
        stamp.insert(stamp.end(), mark.begin(), mark.end());
    }
    return stamp;
}

/// Whether every stored pipeline was compiled for this driver. An earlier build's stamp counts:
/// its files move into the store, and are read until then.
bool PrecompileDone(const vk::PipelineBinaryKeyKHR& global) {
    auto& db = Storage::DataBase::Instance();
    const std::string name{PrecompileStampName};
    if (!db.Exists(Storage::BlobType::ShaderProfile, name)) {
        return false;
    }
    std::vector<u8> stamp;
    db.Load(Storage::BlobType::ShaderProfile, name, stamp);
    return stamp == PrecompileStamp(global) || stamp == PrecompileFilesStamp(global);
}

u64 PrecompileNameHash(std::string_view name) { // FNV-1a
    u64 hash = 0xcbf29ce484222325ull;
    for (const char c : name) {
        hash = (hash ^ u8(c)) * 0x100000001b3ull;
    }
    return hash;
}

std::unordered_set<u64> ReadPrecompileProgress(const vk::PipelineBinaryKeyKHR& global) {
    auto& db = Storage::DataBase::Instance();
    const std::string name{PrecompileProgressName};
    std::vector<u8> data;
    if (db.Exists(Storage::BlobType::ShaderProfile, name)) {
        db.Load(Storage::BlobType::ShaderProfile, name, data);
    }
    std::unordered_set<u64> done;
    for (const auto& stamp : {PrecompileStamp(global), PrecompileFilesStamp(global)}) {
        if (data.size() < stamp.size() || (data.size() - stamp.size()) % sizeof(u64) != 0 ||
            !std::equal(stamp.begin(), stamp.end(), data.begin())) {
            continue; // none, or another driver's
        }
        for (size_t at = stamp.size(); at < data.size(); at += sizeof(u64)) {
            u64 hash;
            std::memcpy(&hash, data.data() + at, sizeof(hash));
            done.insert(hash);
        }
        break;
    }
    return done;
}

void SavePrecompileProgress(const std::vector<u8>& stamp, const std::unordered_set<u64>& done) {
    std::vector<u8> data = stamp;
    data.reserve(stamp.size() + done.size() * sizeof(u64));
    for (const u64 hash : done) {
        const auto* bytes = reinterpret_cast<const u8*>(&hash);
        data.insert(data.end(), bytes, bytes + sizeof(hash));
    }
    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile,
                                       std::string{PrecompileProgressName}, std::move(data));
}

// gow3 24 Dec 2026: true while the game waits for the processor, measured twice a second: the
// draw recording thread was busy for GOW3_PRECOMPILE_LOAD percent of the time or more (86; 0: the
// precompile never pauses). A driver compile next to the game's threads costs them time wherever
// it runs (The Last of Us Remastered, university, 720p, i7-8750H at 2.2 GHz: 69.5 instead of
// 73.4 FPS, and 69.0 with the compiling thread kept off the GPU threads' cores), and a prepared
// cache has ~39,000 pipelines, about an hour of play. There the recording thread was busy for
// 90-91% of the time; at 1080p, where the GTX 1050 Ti is the limit and the precompile costs
// nothing, for 77-83%.
class ProcessorLimited {
public:
    bool operator()() {
        static const u64 limit = [] {
            const char* env = std::getenv("GOW3_PRECOMPILE_LOAD");
            return env && *env ? u64(std::strtoull(env, nullptr, 10)) : 86ull;
        }();
        const auto now = std::chrono::steady_clock::now();
        if (limit && now - sampled >= std::chrono::milliseconds(500)) {
            const u64 busy = DrawPipe::busy_cycles.load(std::memory_order_relaxed);
            const u64 tsc = __rdtsc();
            limited = last_tsc && (busy - last_busy) * 100 >= (tsc - last_tsc) * limit;
            last_busy = busy;
            last_tsc = tsc;
            sampled = now;
        }
        return limited;
    }

private:
    std::chrono::steady_clock::time_point sampled{};
    u64 last_busy = 0, last_tsc = 0;
    bool limited = false;
};

// One shader stage read for the precompile: its own Program and module, never put in
// program_cache (the GPU thread's).
struct PrecompileStage {
    vk::Device device;
    std::unique_ptr<Program> program;
    std::optional<Shader::Gcn::FetchShaderData> fetch;
    vk::ShaderModule module{};
    PrecompileStage() = default;
    PrecompileStage(const PrecompileStage&) = delete;
    PrecompileStage& operator=(const PrecompileStage&) = delete;
    ~PrecompileStage() {
        if (module) {
            device.destroyShaderModule(module);
        }
    }
};
} // namespace

void PipelineCache::StartPrecompile(BackgroundWarmup& warm) {
    const char* env = std::getenv("GOW3_PRECOMPILE");
    if (env && env[0] == '0' && !env[1]) {
        return;
    }
    const auto& global = instance.GetPipelineBinaryGlobalKey();
    if (!global.keySize || !EmulatorSettings.IsPipelineCacheEnabled()) {
        return; // no pipeline binaries: the driver's own cache (vk_driver_pipeline_cache.h)
    }
    if (PrecompileDone(global)) {
        std::printf("Pipeline precompile: nothing to do (done for this driver)\n");
        return;
    }
    static const u32 threads = [&warm] {
        const char* count = std::getenv("GOW3_PRECOMPILE_THREADS");
        const u32 wanted = count && *count ? u32(std::strtoul(count, nullptr, 10)) : 1u;
        return std::clamp(wanted, 1u, warm.threads);
    }();
    warm.precompile_started = std::chrono::steady_clock::now();
    warm.precompile_running = threads;
    // The first job lists the store (a directory walk) before the others start checking.
    warm.pool->Push([this, &warm] {
        const u32 earlier = ListPrecompileNames(warm);
        std::printf("Pipeline precompile: %zu stored pipelines to check for binaries, %u checked "
                    "in earlier sessions (%u low-priority thread(s), after the game's own compiles "
                    "and while the processor has time; GOW3_PRECOMPILE=0: off, "
                    "GOW3_PRECOMPILE_THREADS=<n>, GOW3_PRECOMPILE_LOAD=0: no pauses)\n",
                    warm.precompile_names.size(), earlier, warm.precompile_running.load());
        std::fflush(stdout);
        for (u32 i = 1; i < warm.precompile_running; ++i) {
            warm.pool->Push([this, &warm] {
                RunPrecompilePass(warm);
                return true;
            });
        }
        RunPrecompilePass(warm);
        return true;
    });
}

u32 PipelineCache::ListPrecompileNames(BackgroundWarmup& warm) {
    warm.precompile_saved = std::chrono::steady_clock::now();
    std::unordered_set<std::string> warmed{warm.order.begin(), warm.order.end()};
    std::unordered_set<std::string> listed;
    warm.precompile_done = ReadPrecompileProgress(instance.GetPipelineBinaryGlobalKey());
    warm.precompile_saved_count = warm.precompile_done.size();
    u32 earlier = 0;
    Storage::DataBase::Instance().ForEachBlobName(
        Storage::BlobType::PipelineKey, [&](const std::string& name) {
            if (warmed.contains(name)) {
                return;
            }
            if (warm.precompile_done.contains(PrecompileNameHash(name))) {
                ++earlier;
            } else {
                listed.insert(name);
            }
        });
    // The pipelines used before come first (most recent first), then the rest.
    warm.precompile_names.clear();
    warm.precompile_names.reserve(listed.size());
    for (const auto& name : previous_warm_order) {
        if (listed.erase(name)) {
            warm.precompile_names.push_back(name);
        }
    }
    for (auto& name : listed) {
        warm.precompile_names.push_back(name);
    }
    return earlier;
}

void PipelineCache::OpenPipelineStore(const std::function<bool(u32, u32)>& progress) {
    using namespace std::chrono_literals;
    const auto& global_key = instance.GetPipelineBinaryGlobalKey();
    if (!global_key.keySize || !EmulatorSettings.IsPipelineCacheEnabled() ||
        !Storage::PipelineStore::Enabled() || !CheckCacheProfile()) {
        return;
    }
    auto& db = Storage::DataBase::Instance();
    const auto global = BinaryKey(global_key);
    // The shaders' forms are part of the store's name: the pipelines compiled before them would
    // only take room in the file, and in the memory it is kept in (StartReadAhead).
    const u64 forms = ShaderForms();
    const u64 driver = XXH3_64bits(global.data(), global.size());
    db.OpenPipelineStore(forms ? HashCombine(driver, forms) : driver);
    if (!db.HasPipelineStore()) {
        return;
    }
    const auto files = db.LoosePipelines();
    if (files.empty()) {
        return;
    }
    const auto directory = files.front().parent_path();
    auto* const store = db.StoreFor(directory);
    auto* const pack = db.PackFor(directory);
    if (!store) {
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    // The disk is what takes the time: it orders the reads of eight threads.
    constexpr u32 Threads = 8;
    const u32 total = u32(files.size());
    std::atomic<u32> next{0}, handled{0}, running{0}, moved{0}, unusable{0};
    std::atomic<bool> stop{false};
    std::vector<u8> gone(total); // in the store, or of no use: the file goes
    const auto in_threads = [&](const std::function<void(u32)>& work) {
        next = 0;
        running = Threads;
        std::vector<std::thread> workers;
        for (u32 t = 0; t < Threads; ++t) {
            workers.emplace_back([&] {
                Common::SetCurrentThreadName("ShaderPrep");
                for (u32 i = next++; i < total && !stop; i = next++) {
                    work(i);
                    ++handled;
                }
                --running;
            });
        }
        while (running) {
            std::this_thread::sleep_for(20ms);
            if (!progress(handled / 2, total)) { // reading is one half, removing the other
                stop = true;
            }
        }
        for (auto& worker : workers) {
            worker.join();
        }
    };
    in_threads(
        [&](u32 i) {
            if (forms) {
                gone[i] = 1; // a build from before them made it (it kept a file per pipeline)
                ++unusable;
                return;
            }
            const auto name = files[i].filename().string();
            const auto stem = files[i].stem().string();
            PipelineBinaryCache::Key pipeline;
            for (size_t at = 0; at + 1 < stem.size(); at += 2) {
                u8 byte = 0;
                const auto [end, error] =
                    std::from_chars(stem.data() + at, stem.data() + at + 2, byte, 16);
                if (error != std::errc{} || end != stem.data() + at + 2) {
                    return; // the older names (LoadLegacyBinary)
                }
                pipeline.push_back(byte);
            }
            if (stem.size() % 2 != 0 || !PipelineBinaryCache::ValidKey(pipeline)) {
                return;
            }
            if (store->Has(name)) {
                gone[i] = 1;
                return;
            }
            std::vector<u8> bytes;
            if (!pack || !pack->Read(name, bytes)) {
                std::ifstream stream(files[i], std::ios::binary | std::ios::ate);
                const auto size = stream ? std::streamoff(stream.tellg()) : std::streamoff(-1);
                if (size < 0 || size > std::streamoff(PipelineBinaryCache::MaxFileSize)) {
                    return;
                }
                bytes.resize(size_t(size));
                stream.seekg(0);
                if (!stream.read(reinterpret_cast<char*>(bytes.data()), size)) {
                    return;
                }
            }
            auto binaries = PipelineBinaryCache::Decode(bytes, global, pipeline, 0);
            if (!binaries) {
                gone[i] = 1; // another driver's, or damaged
                ++unusable;
                return;
            }
            // A file of before the shared binaries has a 2 MiB copy of one.
            if (PipelineBinaryCache::HasLargeInline(*binaries) &&
                PipelineBinaryCache::StoreShared(directory, *binaries)) {
                bytes = PipelineBinaryCache::Encode(global, pipeline, 0, *binaries);
            }
            if (store->Add(name, bytes)) {
                gone[i] = 1;
                ++moved;
            }
        });
    const bool all = !stop;
    const auto read_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    // On the disk before the files go, and with the stamps that say where the pipelines are.
    u32 removed = 0;
    if (store->Flush()) {
        std::vector<u8> stamp;
        const std::string stamp_name{PrecompileStampName};
        if (db.Exists(Storage::BlobType::ShaderProfile, stamp_name)) {
            db.Load(Storage::BlobType::ShaderProfile, stamp_name, stamp);
        }
        if (stamp == PrecompileFilesStamp(global_key)) {
            db.Save(Storage::BlobType::ShaderProfile, stamp_name, PrecompileStamp(global_key));
        }
        if (const auto done = ReadPrecompileProgress(global_key); !done.empty()) {
            SavePrecompileProgress(PrecompileStamp(global_key), done);
        }
        db.Flush(10s);
        db.DropBinaryPack();
        std::atomic<u32> removals{0};
        stop = false;
        handled = total;
        in_threads(
            [&](u32 i) {
                std::error_code error;
                if (gone[i] && std::filesystem::remove(files[i], error)) {
                    ++removals;
                }
            });
        removed = removals;
    }
    std::printf("Pipeline store: %u of %u files moved into it in %.1f s (%u of no use, %u removed "
                "in %.1f s)%s\n",
                moved.load(), total, read_seconds, unusable.load(), removed,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() -
                    read_seconds,
                all ? "" : ", the rest at the next start");
    std::fflush(stdout);
}

void PipelineCache::CompilePrepared(const std::function<bool(u32, u32)>& progress) {
    using namespace std::chrono_literals;
    const auto off = [](const char* name) {
        const char* env = std::getenv(name);
        return env && env[0] == '0' && !env[1];
    };
    const char* prepared = std::getenv("GOW3_SHADER_PREP");
    const auto& global = instance.GetPipelineBinaryGlobalKey();
    auto& db = Storage::DataBase::Instance();
    if (!prepared || prepared[0] != '1' || prepared[1] || off("GOW3_PREP_COMPILE") ||
        off("GOW3_PRECOMPILE") || !global.keySize || !EmulatorSettings.IsPipelineCacheEnabled() ||
        !db.IsOpened() || !db.Exists(Storage::BlobType::ShaderProfile, "shader-list") ||
        PrecompileDone(global)) {
        return;
    }
    const char* count = std::getenv("GOW3_PREP_COMPILE_THREADS");
    const u32 cores = std::max(1u, std::thread::hardware_concurrency());
    const u32 threads =
        std::clamp(count && *count ? u32(std::strtoul(count, nullptr, 10)) : cores, 1u, 32u);
    BackgroundWarmup warm;
    warm.foreground = true;
    warm.threads = threads;
    warm.precompile_running = threads;
    warm.precompile_started = std::chrono::steady_clock::now();
    previous_warm_order = ReadWarmupOrder();
    const u32 earlier = ListPrecompileNames(warm);
    const u32 total = earlier + u32(warm.precompile_names.size());
    std::printf("Pipeline precompile: %zu prepared pipelines before the game starts, %u checked "
                "earlier (%u threads; GOW3_PREP_COMPILE=0: in the background instead, "
                "GOW3_PREP_COMPILE_THREADS=<n>)\n",
                warm.precompile_names.size(), earlier, threads);
    std::fflush(stdout);
    std::vector<std::thread> workers;
    for (u32 i = 0; i < threads; ++i) {
        workers.emplace_back([this, &warm] {
            Common::SetCurrentThreadName("ShaderPrep");
            RunPrecompilePass(warm);
        });
    }
    auto last_report = warm.precompile_started;
    while (warm.precompile_running.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(50ms);
        if (!progress(std::min(earlier + warm.precompile_checked.load(), total), total)) {
            warm.stopping = true;
        }
        if (const auto now = std::chrono::steady_clock::now(); now - last_report >= 30s) {
            last_report = now;
            std::printf("Pipeline precompile: %u of %zu checked, %u compiled (%.0f s)\n",
                        warm.precompile_checked.load(), warm.precompile_names.size(),
                        warm.precompile_compiled.load(),
                        std::chrono::duration<double>(now - warm.precompile_started).count());
            std::fflush(stdout);
        }
    }
    for (auto& worker : workers) {
        worker.join();
    }
    std::printf("Pipeline precompile: %u stages read in %.1f thread-s, pipelines built in %.1f "
                "thread-s, %.1f of them in the driver's compiler\n",
                warm.precompile_loads.load(), warm.precompile_load_ns.load() / 1e9,
                warm.precompile_build_ns.load() / 1e9, binary_compile_ns.load() / 1e9);
    std::fflush(stdout);
    db.Flush(10s); // the stamp, before StartPrecompile reads it
}

void PipelineCache::RunPrecompilePass(BackgroundWarmup& warm) {
    using namespace std::chrono_literals;
    auto& db = Storage::DataBase::Instance();
    const vk::Device device = instance.GetDevice();
    static const std::array<Shader::RuntimeInfo, MaxShaderStages> no_runtime_infos{};
    std::unordered_map<u64, std::unique_ptr<PrecompileStage>> stages;
    const auto load_stage = [&](PrecompileStage& stage, u64 hash) {
        // gow3 24 Dec 2026: the walkers of these metas never run (srt.h). In the shared buffer
        // they filled it after ~28,700 stages: the rest of the list failed, and the game stopped
        // at its next new shader ("code is too big").
        Shader::ScratchWalkerScope scratch_walkers;
        stage.device = device;
        stage.program = std::make_unique<Program>();
        Shader::StageSpecialization spec{};
        spec.info = &stage.program->info;
        size_t perm_idx{};
        u64 binary_hash{};
        // Old keys name metas removed since (a crowded shader): Load would log each one.
        const auto meta_name = fmt::format("{:#018x}", hash);
        if (!db.Exists(Storage::BlobType::ShaderMeta, meta_name)) {
            return;
        }
        std::vector<u8> meta_blob;
        db.Load(Storage::BlobType::ShaderMeta, meta_name, meta_blob);
        if (meta_blob.empty()) {
            return;
        }
        Serialization::Archive meta_ar{std::move(meta_blob)};
        if (!LoadShaderMeta(meta_ar, stage.program->info, stage.fetch, spec, perm_idx,
                            binary_hash) ||
            IsCrowdedShader(stage.program->info.pgm_hash)) {
            return;
        }
        std::vector<u32> spv;
        db.Load(Storage::BlobType::ShaderBinary,
                Serialization::ShaderBinaryName(stage.program->info.pgm_hash, perm_idx), spv);
        if (spv.empty() ||
            !BinaryMatchesMeta(spv, binary_hash, stage.program->info.pgm_hash, perm_idx) ||
            StaleRenderSize(stage.program->info, spv)) {
            return;
        }
        stage.module = CompileSPV(EngineShaders::ModuleCode(stage.program->info, spv), device);
    };
    const auto stamp = PrecompileStamp(instance.GetPipelineBinaryGlobalKey());
    const auto checked = [&](const std::string& name) {
        std::scoped_lock lock{warm.progress_mutex};
        warm.precompile_done.insert(PrecompileNameHash(name));
    };
    // Also called during a pause: the session may end in it, and without StopWarmUp.
    const auto save_progress = [&] {
        std::scoped_lock lock{warm.progress_mutex};
        const auto now = std::chrono::steady_clock::now();
        if (warm.precompile_done.size() != warm.precompile_saved_count &&
            now - warm.precompile_saved >= 15s) {
            warm.precompile_saved = now;
            warm.precompile_saved_count = warm.precompile_done.size();
            SavePrecompileProgress(stamp, warm.precompile_done);
        }
    };
    ProcessorLimited processor_limited;
    auto last_report = std::chrono::steady_clock::now();
    bool stopped = false;
    for (size_t i = warm.precompile_next.fetch_add(1, std::memory_order_relaxed);
         i < warm.precompile_names.size();
         i = warm.precompile_next.fetch_add(1, std::memory_order_relaxed)) {
        // The game's own compiles go first: the driver serializes much of its work.
        const auto wait_started = std::chrono::steady_clock::now();
        while (compiler && compiler->Depth() > 0 && !warm.stopping) {
            std::this_thread::sleep_for(10ms);
        }
        warm.precompile_wait_ns += ElapsedNs(wait_started);
        const auto pause_started = std::chrono::steady_clock::now();
        save_progress();
        while (!warm.foreground && processor_limited() && !warm.stopping) {
            std::this_thread::sleep_for(100ms);
            save_progress();
        }
        warm.precompile_pause_ns += ElapsedNs(pause_started);
        if (warm.stopping) {
            stopped = true;
            break;
        }
        ++warm.precompile_checked;
        std::vector<u8> data;
        db.Load(Storage::BlobType::PipelineKey, warm.precompile_names[i], data);
        if (data.empty()) {
            ++warm.precompile_unusable;
            continue;
        }
        try {
            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};
            u32 version{}, is_compute{};
            pldata.Read(version);
            if (version != Serialization::PipelineKeyVersion) {
                ++warm.precompile_unusable;
                continue;
            }
            pldata.Read(is_compute);
            if (is_compute) {
                ++warm.precompile_compute; // compute pipelines have no binaries
                checked(warm.precompile_names[i]);
                continue;
            }
            GraphicsPipelineKey key{};
            key.Deserialize(ar);
            GraphicsPipeline::SerializationSupport sdata{};
            sdata.Deserialize(ar);
            // Modules of earlier entries are kept for the ones that share them, up to a bound.
            if (stages.size() >= std::max(2048u / std::max(warm.threads, 1u), 256u)) {
                stages.clear();
            }
            std::array<const Shader::Info*, MaxShaderStages> infos{};
            std::array<vk::ShaderModule, MaxShaderStages> modules{};
            std::optional<Shader::Gcn::FetchShaderData> fetch;
            bool usable = true;
            for (u32 s = 0; s < MaxShaderStages && usable; ++s) {
                const u64 hash = key.stage_hashes[s];
                if (!hash) {
                    continue;
                }
                auto& slot = stages[hash];
                if (!slot) {
                    const auto load_started = std::chrono::steady_clock::now();
                    slot = std::make_unique<PrecompileStage>();
                    load_stage(*slot, hash);
                    warm.precompile_load_ns += ElapsedNs(load_started);
                    ++warm.precompile_loads;
                }
                usable = slot->module != vk::ShaderModule{};
                infos[s] = &slot->program->info;
                modules[s] = slot->module;
                fetch = slot->fetch; // as the warm-up: the last stage's
            }
            if (!usable) {
                ++warm.precompile_unusable;
                continue;
            }
            t_probe_had_binary = t_probe_compiled = 0;
            t_precompile_probe = true;
            SCOPE_EXIT { t_precompile_probe = false; };
            {
                const auto build_started = std::chrono::steady_clock::now();
                GraphicsPipeline pipeline(instance, scheduler, desc_heap, profile, key,
                                          *pipeline_cache, infos, no_runtime_infos, fetch,
                                          modules, sdata, true);
                warm.precompile_build_ns += ElapsedNs(build_started);
            }
            if (t_probe_compiled || t_probe_had_binary) {
                checked(warm.precompile_names[i]);
            }
            if (t_probe_compiled) {
                ++warm.precompile_compiled;
            } else if (t_probe_had_binary) {
                ++warm.precompile_had;
            } else {
                ++warm.precompile_unusable;
            }
        } catch (const std::exception& e) {
            if (warm.precompile_failed.fetch_add(1) == 0) {
                std::printf("Pipeline precompile: %s failed: %s\n",
                            warm.precompile_names[i].c_str(), e.what());
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (!warm.foreground && now - last_report >= 10s) {
            last_report = now;
            std::printf("Pipeline precompile: %u of %zu checked, %u compiled, %u had binaries, "
                        "%u unusable (%.1f s, %.1f s of them paused)\n",
                        warm.precompile_checked.load(), warm.precompile_names.size(),
                        warm.precompile_compiled.load(), warm.precompile_had.load(),
                        warm.precompile_unusable.load(),
                        std::chrono::duration<double>(now - warm.precompile_started).count(),
                        warm.precompile_pause_ns.load() / 1e9);
            std::fflush(stdout);
        }
    }
    stages.clear();
    if (stopped) {
        warm.precompile_next = warm.precompile_names.size(); // the other jobs stop too
    }
    // The last job to end reports, and stamps the store when every name was checked.
    if (warm.precompile_running.fetch_sub(1, std::memory_order_acq_rel) != 1) {
        return;
    }
    // Those that failed are tried once more in the next session, unless nothing else was left.
    const bool all = warm.precompile_checked >= warm.precompile_names.size();
    const bool complete = all && (!warm.precompile_failed ||
                                  !(warm.precompile_compiled + warm.precompile_had));
    if (complete) {
        db.Save(Storage::BlobType::ShaderProfile, std::string{PrecompileStampName},
                PrecompileStamp(instance.GetPipelineBinaryGlobalKey()));
        db.Remove(Storage::BlobType::ShaderProfile, std::string{PrecompileProgressName});
    } else {
        SavePrecompileProgress(stamp, warm.precompile_done);
    }
    std::printf("Pipeline precompile: %s; %u compiled, %u had binaries, %u compute (no binaries), "
                "%u unusable, %u failed, %.1f s (%.1f s waiting for the game's compiles, %.1f s "
                "paused while the game needed the processor)\n",
                all               ? "done"
                : warm.foreground ? "skipped by the player"
                                  : "stopped at exit",
                warm.precompile_compiled.load(),
                warm.precompile_had.load(), warm.precompile_compute.load(),
                warm.precompile_unusable.load(), warm.precompile_failed.load(),
                std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                              warm.precompile_started)
                    .count(),
                warm.precompile_wait_ns.load() / 1e9, warm.precompile_pause_ns.load() / 1e9);
    std::fflush(stdout);
}

namespace {
constexpr std::string_view WarmupOrderHeader = "gow3 warm-up order 1\n";
} // namespace

// gow3 25 Oct 2026: warmup-order.bin, a text file of PipelineKey blob names, one a line, the
// pipelines used most recently first.
std::vector<std::string> PipelineCache::ReadWarmupOrder() {
    auto& db = Storage::DataBase::Instance();
    std::vector<std::string> names;
    if (!db.Exists(Storage::BlobType::ShaderProfile, "warmup-order")) {
        return names;
    }
    std::vector<u8> data;
    db.Load(Storage::BlobType::ShaderProfile, "warmup-order", data);
    const std::string_view text{reinterpret_cast<const char*>(data.data()), data.size()};
    if (!text.starts_with(WarmupOrderHeader)) {
        return names;
    }
    for (size_t at = WarmupOrderHeader.size(); at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        if (end > at) {
            names.emplace_back(text.substr(at, end - at));
        }
        at = end + 1;
    }
    return names;
}

void PipelineCache::NoteWarmupOrder() {
    // Every 4096 lookups a clock read; a save a minute after the warm-up and every minute on.
    if ((++warm_order_calls & 4095) != 0 || (background && !background->finished)) {
        return;
    }
    auto& db = Storage::DataBase::Instance();
    if (!db.IsOpened() || !db.ConcurrentReads()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (warm_order_saved == std::chrono::steady_clock::time_point{}) {
        warm_order_saved = now;
        return;
    }
    if (now - warm_order_saved < std::chrono::seconds(60)) {
        return;
    }
    warm_order_saved = now;
    SaveWarmupOrder();
    // gow3 13 Nov 2026: without a background warm-up, the packs written from the reads so far are
    // completed a minute in (blob_pack.h; once a session).
    db.FinishPacks();
    SaveDriverPipelineCache(false);
}

void PipelineCache::SaveWarmupOrder() {
    const auto started = std::chrono::steady_clock::now();
    if (!previous_warm_order_read) {
        previous_warm_order = ReadWarmupOrder();
        previous_warm_order_read = true;
    }
    std::vector<std::pair<u64, std::string>> used;
    used.reserve(graphics_pipelines.size() + compute_pipelines.size());
    for (const auto& [key, pipeline] : graphics_pipelines) {
        if (pipeline && pipeline->last_use) {
            used.emplace_back(pipeline->last_use,
                              fmt::format("g_{:#018x}", std::hash<GraphicsPipelineKey>{}(key)));
        }
    }
    for (const auto& [key, pipeline] : compute_pipelines) {
        if (pipeline && pipeline->last_use) {
            used.emplace_back(pipeline->last_use, fmt::format("c_{:#018x}", key.value));
        }
    }
    std::ranges::stable_sort(used, std::greater{}, &std::pair<u64, std::string>::first);
    // The ones this session did not use keep their place after it.
    std::unordered_set<std::string_view> listed;
    std::string text{WarmupOrderHeader};
    for (const auto& [tick, name] : used) {
        if (listed.insert(name).second) {
            text += name;
            text += '\n';
        }
    }
    u32 kept = 0;
    for (const auto& name : previous_warm_order) {
        if (listed.insert(name).second) {
            text += name;
            text += '\n';
            ++kept;
        }
    }
    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "warmup-order",
                                       std::vector<u8>(text.begin(), text.end()));
    static bool reported = false;
    if (!reported) {
        reported = true;
        std::printf("Pipeline warm-up order: %zu used this session, %u kept from before (%.1f ms; "
                    "saved every minute)\n",
                    used.size(), kept, ElapsedNs(started) / 1e6);
    }
}

void PipelineCache::StopWarmUp() {
    if (!background) {
        return;
    }
    background->stopping = true;
    background->pool->Drain();
    // ponytail: leaked with its parked threads (this runs at exit only): a thread that ended
    // while the game ran crashed in ntdll (RtlWakeAllConditionVariable). Join them once the
    // cause is known.
    background = nullptr;
    Gow3Overlay::SetBackgroundLoading(0, 0);
}

void PipelineCache::Sync() {
    StopWarmUp();
    FinishCompilations();
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(flattened_ud_buf);
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);

    return srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(reinterpret_cast<void*>(walker_func), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        // gow3: truncated walker code is rejected before registering bytes past the record.
        if (walker_func_size > ar.Remaining()) {
            walker_func = nullptr;
            throw Serialization::CorruptData{};
        }
        walker_func = RegisterWalkerCode(ar.CurrPtr(), walker_func_size);
        ar.Advance(walker_func_size);
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (fetch_shader_data) {
        spec.Write(sizeof(*fetch_shader_data));
        fetch_shader_data->Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    bitset = std::bitset<MaxStageResources>(bits);

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);
    IgnoreUnusedSrgb(); // metas stored before 22 Dec 2026 hold it

    return true;
}

} // namespace Shader
