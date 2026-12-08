// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <miniz.h>

#include "shader_recompiler/render_size_literals.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_shader_locations.h"

extern "C" int runtime_file_translate(const char* guest, char* out, size_t size);

namespace Vulkan::ShaderLocations {

namespace {

u32 Be(const u8* p, int bytes) {
    u32 v = 0;
    for (int i = 0; i < bytes; ++i) {
        v = v << 8 | p[i];
    }
    return v;
}

u64 Be40(const u8* p) {
    return u64(p[0]) << 32 | Be(p + 1, 4);
}

/// A PSARC of the game (zlib blocks): byte ranges of its stored files, inflating only the blocks
/// that cover them. The last block read is kept (a level's shaders sit next to each other).
class Psarc {
public:
    explicit Psarc(std::string guest) : guest_path{std::move(guest)} {}
    ~Psarc() {
        if (file) {
            std::fclose(file);
        }
    }

    /// Bytes [from, from + count) of entry `index`.
    bool Read(u32 index, u64 from, u64 count, std::vector<u8>& out, const char*& error) {
        std::scoped_lock lock{mutex};
        if (!Open(error)) {
            return false;
        }
        if (index == 0 || index >= entries) {
            error = "no such PSARC entry";
            return false;
        }
        const u8* e = toc.data() + size_t(index) * entry_size;
        const u32 first = Be(e + 16, 4);
        const u64 length = Be40(e + 20), offset = Be40(e + 25);
        if (count == 0 || from + count > length) {
            error = "range outside the PSARC entry";
            return false;
        }
        out.clear();
        const u64 first_block = from / block, last_block = (from + count - 1) / block;
        u64 position = offset;
        for (u64 b = 0; b < first_block; ++b) {
            const u32 stored = sizes.at(first + b);
            position += stored ? stored : block;
        }
        for (u64 b = first_block; b <= last_block; ++b) {
            const u64 id = first + b;
            if (id >= sizes.size()) {
                error = "PSARC block table too short";
                return false;
            }
            const u32 stored = sizes[id];
            const u64 plain_size = std::min<u64>(block, length - b * block);
            if (cached_block != id) {
                packed.resize(stored ? stored : block);
#ifdef _WIN32
                const int seek = _fseeki64(file, int64_t(position), SEEK_SET);
#else
                const int seek = fseeko(file, off_t(position), SEEK_SET);
#endif
                if (seek || std::fread(packed.data(), 1, packed.size(), file) != packed.size()) {
                    error = "PSARC read failed";
                    cached_block = ~u64{};
                    return false;
                }
                if (packed.size() == plain_size) {
                    plain.assign(packed.begin(), packed.end());
                } else {
                    plain.resize(plain_size);
                    mz_ulong size = mz_ulong(plain_size);
                    if (mz_uncompress(plain.data(), &size, packed.data(), mz_ulong(packed.size())) !=
                            MZ_OK ||
                        size != plain_size) {
                        error = "PSARC block does not inflate";
                        cached_block = ~u64{};
                        return false;
                    }
                }
                cached_block = id;
            }
            position += stored ? stored : block;
            const u64 start = b == first_block ? from % block : 0;
            const u64 end = b == last_block ? (from + count - 1) % block + 1 : plain_size;
            out.insert(out.end(), plain.begin() + start, plain.begin() + end);
        }
        return true;
    }

private:
    bool Open(const char*& error) {
        if (file) {
            return true;
        }
        if (failed) {
            error = "game file missing";
            return false;
        }
        failed = true;
        char host[1024];
        if (runtime_file_translate(guest_path.c_str(), host, sizeof(host)) != 0) {
            error = "game file missing";
            return false;
        }
        file = std::fopen(host, "rb");
        u8 header[32];
        if (!file || std::fread(header, 1, sizeof(header), file) != sizeof(header) ||
            std::memcmp(header, "PSAR", 4) != 0 || std::memcmp(header + 8, "zlib", 4) != 0) {
            error = "not a zlib PSARC";
            return false;
        }
        const u32 toc_length = Be(header + 12, 4);
        entry_size = Be(header + 16, 4);
        entries = Be(header + 20, 4);
        block = Be(header + 24, 4);
        if (toc_length < 32 || entry_size < 30 || block == 0 ||
            u64(entries) * entry_size > toc_length - 32) {
            error = "bad PSARC header";
            return false;
        }
        toc.resize(toc_length - 32);
        if (std::fread(toc.data(), 1, toc.size(), file) != toc.size()) {
            error = "PSARC read failed";
            return false;
        }
        const int width = block <= 0x10000 ? 2 : block <= 0x1000000 ? 3 : 4;
        for (size_t at = size_t(entries) * entry_size; at + width <= toc.size(); at += width) {
            sizes.push_back(Be(toc.data() + at, width));
        }
        failed = false;
        return true;
    }

    std::string guest_path;
    std::mutex mutex;
    std::FILE* file = nullptr;
    bool failed = false;
    u32 entry_size = 0, entries = 0, block = 0;
    std::vector<u8> toc;
    std::vector<u32> sizes;
    std::vector<u8> packed, plain;
    u64 cached_block = ~u64{};
};

struct Location {
    u32 package;
    u32 entry;
    u64 offset;
    u32 bytes;
    u64 footer;
    std::vector<std::pair<u32, u32>> patches; ///< dword, xor
};

constexpr const char* DefaultFile = "shader_locations_CUSA00552.txt";

struct Index {
    std::vector<std::unique_ptr<Psarc>> packages;
    std::unordered_map<u64, Location> shaders;
};

Index* Load() {
    static Index* index = []() -> Index* {
        // GOW3_SHADER_LOCATIONS=<file>, else the shipped index (gow3_pc/shaders beside the
        // executable's gow3_pc/out, in a checkout and in a package).
        std::string chosen;
        if (const char* env = std::getenv("GOW3_SHADER_LOCATIONS"); env && env[0]) {
            chosen = env;
        } else {
            const auto folder = ShippedShaderFolder();
            std::error_code error;
            if (folder.empty() || !std::filesystem::is_regular_file(folder / DefaultFile, error)) {
                return nullptr;
            }
            chosen = (folder / DefaultFile).string();
        }
        const char* path = chosen.c_str();
        std::FILE* f = std::fopen(path, "rb");
        if (!f) {
            std::printf("Shader locations: cannot open %s\n", path);
            std::fflush(stdout);
            return nullptr;
        }
        auto* out = new Index;
        std::unordered_map<std::string, u32> package_ids;
        char line[16384];
        u32 bad = 0;
        while (std::fgets(line, sizeof(line), f)) {
            if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') {
                continue;
            }
            unsigned long long hash = 0, offset = 0, footer = 0;
            unsigned entry = 0, bytes = 0;
            char guest[512];
            int used = 0;
            if (std::sscanf(line, "%llx %511s %u %llu %u %llu%n", &hash, guest, &entry, &offset,
                            &bytes, &footer, &used) != 6 ||
                bytes == 0 || bytes % 4 != 0 || footer < offset + bytes) {
                ++bad;
                continue;
            }
            const auto [it, added] = package_ids.try_emplace(guest, u32(out->packages.size()));
            if (added) {
                out->packages.push_back(std::make_unique<Psarc>(guest));
            }
            Location location{it->second, entry, offset, bytes, footer, {}};
            const char* p = std::strstr(line + used, "p=");
            if (p) {
                p += 2;
                unsigned dword = 0, mask = 0;
                int n = 0;
                while (std::sscanf(p, "%x:%x%n", &dword, &mask, &n) == 2) {
                    if (dword < bytes / 4) {
                        location.patches.emplace_back(dword, mask);
                    }
                    p += n;
                    if (*p != ',') {
                        break;
                    }
                    ++p;
                }
            }
            out->shaders.emplace(hash, std::move(location));
        }
        std::fclose(f);
        std::printf("Shader locations: %zu shaders in %zu game files (%s)%s\n",
                    out->shaders.size(), out->packages.size(), path,
                    bad ? ", some lines not understood" : "");
        std::fflush(stdout);
        return out;
    }();
    return index;
}

} // namespace

bool Available() {
    return Load() != nullptr;
}

size_t Count() {
    const Index* index = Load();
    return index ? index->shaders.size() : 0;
}

std::vector<u32> Code(u64 hash, const char*& error) {
    error = nullptr;
    Index* index = Load();
    if (!index) {
        error = "no shader location index";
        return {};
    }
    const auto it = index->shaders.find(hash);
    if (it == index->shaders.end()) {
        error = "not in the shader location index";
        return {};
    }
    const Location& at = it->second;
    // The code and its footer, read together: the footer must name this shader.
    std::vector<u8> bytes;
    constexpr u64 FooterBytes = 24;
    if (!index->packages[at.package]->Read(at.entry, at.offset, at.footer + FooterBytes - at.offset,
                                           bytes, error)) {
        return {};
    }
    const u8* footer = bytes.data() + (at.footer - at.offset);
    u64 footer_hash;
    std::memcpy(&footer_hash, footer + 16, sizeof(footer_hash));
    const u32 length = u32(footer[9]) | u32(footer[10]) << 8 | u32(footer[11]) << 16;
    if (std::memcmp(footer, "OrbShdr", 7) != 0 || footer_hash != hash || length != at.bytes) {
        error = "the game file holds another shader there";
        return {};
    }
    std::vector<u32> code(at.bytes / 4);
    std::memcpy(code.data(), bytes.data(), at.bytes);
    if (code.back() != 0xBF810000u) { // s_endpgm
        error = "the code does not end there";
        return {};
    }
    for (const auto& [dword, mask] : at.patches) {
        code[dword] ^= mask;
    }
    try {
        Shader::WriteRenderSizeLiterals(code);
    } catch (...) {
        error = "the code does not decode";
        return {};
    }
    return code;
}

} // namespace Vulkan::ShaderLocations
