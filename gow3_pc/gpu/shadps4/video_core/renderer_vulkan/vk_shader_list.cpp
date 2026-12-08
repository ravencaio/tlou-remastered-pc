// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <cstring>

#include <miniz.h>
#include <xxhash.h>

#include "common/serdes.h"
#include "video_core/renderer_vulkan/vk_shader_list.h"

namespace Vulkan::ShaderList {

namespace {
constexpr char Magic[4] = {'G', 'S', 'H', 'L'};
constexpr u32 Version = 1;
constexpr size_t HeaderBytes = 4 + 4 + 8 + 8;

bool ReadFile(const std::filesystem::path& path, std::vector<u8>& out) {
    std::FILE* f = nullptr;
#ifdef _WIN32
    f = _wfopen(path.c_str(), L"rb");
#else
    f = std::fopen(path.c_str(), "rb");
#endif
    if (!f) {
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize(size > 0 ? size_t(size) : 0);
    const bool ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}
} // namespace

bool Write(const std::filesystem::path& path, const List& list, u64 layout) {
    Serialization::Archive payload;
    {
        Serialization::Writer w{payload};
        w.Write(u32(list.variants.size()));
    }
    for (const auto& listed : list.variants) {
        Serialization::Archive record;
        auto inputs = listed.inputs;
        // WriteListed keeps the code's length: a placeholder of that length, never the code.
        inputs.code.assign(listed.code_words, 0);
        VariantRecord::WriteListed(record, inputs);
        auto bytes = record.TakeOff();
        Serialization::Writer w{payload};
        w.Write(bytes.data(), bytes.size()); // WriteListed starts with its byte count
    }
    {
        Serialization::Writer w{payload};
        w.Write(u32(list.keys.size()));
        for (const auto& [name, blob] : list.keys) {
            w.Write(u16(name.size()));
            w.Write(name.data(), name.size());
            w.Write(u32(blob.size()));
            w.Write(blob.data(), blob.size());
        }
        w.Write(u32(list.warmup_order.size()));
        w.Write(list.warmup_order.data(), list.warmup_order.size());
    }
    const auto raw = payload.TakeOff();
    mz_ulong packed_size = mz_compressBound(mz_ulong(raw.size()));
    std::vector<u8> packed(packed_size);
    if (mz_compress2(packed.data(), &packed_size, raw.data(), mz_ulong(raw.size()), 9) != MZ_OK) {
        return false;
    }
    packed.resize(packed_size);
    std::FILE* f = nullptr;
#ifdef _WIN32
    f = _wfopen(path.c_str(), L"wb");
#else
    f = std::fopen(path.c_str(), "wb");
#endif
    if (!f) {
        return false;
    }
    const u64 raw_size = raw.size();
    bool ok = std::fwrite(Magic, 1, 4, f) == 4;
    ok = ok && std::fwrite(&Version, 4, 1, f) == 1;
    ok = ok && std::fwrite(&layout, 8, 1, f) == 1;
    ok = ok && std::fwrite(&raw_size, 8, 1, f) == 1;
    ok = ok && std::fwrite(packed.data(), 1, packed.size(), f) == packed.size();
    return std::fclose(f) == 0 && ok;
}

bool Read(const std::filesystem::path& path, u64 layout, List& list, u64& id, std::string& error) {
    std::vector<u8> file;
    if (!ReadFile(path, file)) {
        error = "cannot read it";
        return false;
    }
    u32 version{};
    u64 file_layout{}, raw_size{};
    if (file.size() < HeaderBytes || std::memcmp(file.data(), Magic, 4) != 0) {
        error = "not a shader list";
        return false;
    }
    std::memcpy(&version, file.data() + 4, 4);
    std::memcpy(&file_layout, file.data() + 8, 8);
    std::memcpy(&raw_size, file.data() + 16, 8);
    if (version != Version || file_layout != layout) {
        error = "made by another build (its records do not fit this one)";
        return false;
    }
    if (raw_size > (u64{1} << 31)) {
        error = "too large";
        return false;
    }
    std::vector<u8> raw(raw_size);
    mz_ulong size = mz_ulong(raw_size);
    if (mz_uncompress(raw.data(), &size, file.data() + HeaderBytes,
                      mz_ulong(file.size() - HeaderBytes)) != MZ_OK ||
        size != raw_size) {
        error = "damaged (does not inflate)";
        return false;
    }
    id = XXH3_64bits(file.data(), file.size());
    list = {};
    try {
        Serialization::Archive ar{std::move(raw)};
        Serialization::Reader r{ar};
        u32 count{};
        r.Read(count);
        list.variants.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            Listed listed;
            if (!VariantRecord::ReadListed(ar, listed.inputs, listed.code_words)) {
                error = "a variant record does not read";
                return false;
            }
            list.variants.push_back(std::move(listed));
        }
        Serialization::Reader r2{ar};
        r2.Read(count);
        list.keys.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            u16 name_size{};
            u32 blob_size{};
            r2.Read(name_size);
            std::string name(name_size, '\0');
            r2.Read(name.data(), name_size);
            r2.Read(blob_size);
            if (blob_size > ar.Remaining()) {
                error = "a pipeline key does not read";
                return false;
            }
            std::vector<u8> blob(blob_size);
            r2.Read(blob.data(), blob_size);
            list.keys.emplace_back(std::move(name), std::move(blob));
        }
        u32 order_size{};
        r2.Read(order_size);
        if (order_size > ar.Remaining()) {
            error = "the warm-up order does not read";
            return false;
        }
        list.warmup_order.resize(order_size);
        r2.Read(list.warmup_order.data(), order_size);
    } catch (...) {
        error = "cut short";
        return false;
    }
    return true;
}

} // namespace Vulkan::ShaderList
