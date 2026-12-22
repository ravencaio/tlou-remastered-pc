// SPDX-FileCopyrightText: Copyright 2026 gow3_pc contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>

#include "common/serdes.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "video_core/renderer_vulkan/vk_variant_record.h"

namespace Vulkan::VariantRecord {

namespace {
std::atomic<u64> g_verified{0};
std::atomic<u64> g_identical{0};
std::atomic<u64> g_failed{0};
std::atomic<u32> g_reported{0};

const char* StageName(Shader::HwStage stage) {
    switch (stage) {
    case Shader::HwStage::Fragment:
        return "ps";
    case Shader::HwStage::Vertex:
        return "vs";
    case Shader::HwStage::Geometry:
        return "gs";
    case Shader::HwStage::Export:
        return "es";
    case Shader::HwStage::Hull:
        return "hs";
    case Shader::HwStage::Local:
        return "ls";
    case Shader::HwStage::Compute:
        return "cs";
    }
    return "?";
}

void Summary() {
    const u64 verified = g_verified.load();
    if (verified % 50 == 0) {
        std::printf("Variant replay: %llu translations replayed from their recorded inputs, %llu "
                    "identical, %llu failed\n",
                    static_cast<unsigned long long>(verified),
                    static_cast<unsigned long long>(g_identical.load()),
                    static_cast<unsigned long long>(g_failed.load()));
        std::fflush(stdout);
    }
}
} // namespace

bool RecordOn() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_VARIANT_RECORD");
        const bool enabled = (env && env[0] == '1') || VerifyOn();
        if (env && env[0] == '1') {
            std::printf("Variant record: shader metas keep their translation inputs "
                        "(GOW3_VARIANT_RECORD)\n");
            std::fflush(stdout);
        }
        return enabled;
    }();
    return on;
}

bool VerifyOn() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_VARIANT_VERIFY");
        const bool enabled = env && env[0] == '1';
        if (enabled) {
            std::printf("Variant replay: every translation is repeated from its recorded inputs "
                        "and compared (GOW3_VARIANT_VERIFY)\n");
            std::fflush(stdout);
        }
        return enabled;
    }();
    return on;
}

Inputs Begin(const Shader::Info& info, std::span<const u32> code, const Shader::RuntimeInfo& runtime,
             const Shader::Backend::Bindings& binding, size_t permutation) {
    Inputs in;
    in.hash = info.pgm_hash;
    in.hw_stage = info.hw_stage;
    in.sw_stage = info.sw_stage;
    in.permutation = permutation;
    in.code.assign(code.begin(), code.end());
    const auto ud = info.user_data;
    std::copy_n(ud.begin(), std::min(ud.size(), in.user_data.size()), in.user_data.begin());
    in.runtime = runtime;
    if (info.hw_stage == Shader::HwStage::Geometry) {
        in.geometry_code.assign(runtime.hw.gs.vs_copy.begin(), runtime.hw.gs.vs_copy.end());
    }
    in.runtime.hw.gs.vs_copy = {};
    in.binding = binding;
    return in;
}

void End(Inputs& in, const Shader::Info& info, const Shader::Gcn::FetchShaderSnapshot* fetch) {
    in.flat = info.flattened_ud_buf;
    if (fetch) {
        in.fetch.fetch = fetch->fetch;
        in.fetch.buffers = fetch->buffers;
    } else {
        Shader::Gcn::FetchShaderSnapshot taken;
        taken.Capture(info);
        in.fetch.fetch = std::move(taken.fetch);
        in.fetch.buffers = std::move(taken.buffers);
    }
    in.fetch.info = nullptr;
}

std::vector<u32> Replay(const Inputs& in, const Shader::Profile& profile, const char*& error,
                        Replayed* out) {
    std::vector<u32> replayed;
    error = nullptr;
    std::optional<Shader::Info> local_info;
    auto& info_slot = out ? out->info : local_info;
    try {
        Shader::ShaderParams params{
            .user_data = std::span<const u32, Shader::ShaderParams::NumShaderUserData>{in.user_data},
            .code = in.code,
            .hash = in.hash,
        };
        info_slot.emplace(in.hw_stage, in.sw_stage, params);
        Shader::Info& info = *info_slot;
        Shader::RuntimeInfo runtime = in.runtime;
        if (!in.geometry_code.empty()) {
            runtime.hw.gs.vs_copy = in.geometry_code;
        }
        Shader::Gcn::FetchShaderSnapshot fetch;
        fetch.info = &info;
        fetch.fetch = in.fetch.fetch;
        fetch.buffers = in.fetch.buffers;
        Shader::Gcn::ScopedFetchShaderSnapshot scoped_fetch{fetch};
        struct FlatReplay {
            explicit FlatReplay(const std::vector<u32>* flat) { Shader::g_flatbuf_replay = flat; }
            ~FlatReplay() { Shader::g_flatbuf_replay = nullptr; }
        } flat_replay{&in.flat};
        Shader::g_replay_guest_reads = 0;
        thread_local auto pools = std::make_unique<Shader::Pools>();
        // The pools' contents go back after each translation (after the IR below, which points
        // into them, even when it throws): kept, they grew with every replay until allocations
        // failed (7 Dec 2026: from about the 13,000th variant of a check, every later meta
        // "unreadable"; the shader preparation of a long list the same).
        struct ReleasePools {
            Shader::Pools& pools;
            ~ReleasePools() { pools.ReleaseContents(); }
        } release_pools{*pools};
        auto ir = Shader::TranslateProgram(in.code, *pools, info, runtime, profile);
        auto binding = in.binding;
        // Records hold the running bindings (lists made before 22 Dec 2026 for every
        // permutation): placed as the shader cache places them (Info::EnterStage).
        info.EnterStage(binding);
        const auto start = binding;
        replayed = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, ir, binding);
        if (out) {
            // As the shader cache makes it after a translation: the runtime info the translation
            // left, the bindings it started from (vk_pipeline_cache.cpp QueueShader).
            out->spec.emplace(info, runtime, profile, start);
        }
        if (Shader::g_replay_guest_reads != 0) {
            error = "read guest memory";
            replayed.clear();
        }
    } catch (...) {
        error = "exception";
        replayed.clear();
    }
    return replayed;
}

void Verify(const Inputs& in, const Shader::Profile& profile, std::span<const u32> spv) {
    const char* error = nullptr;
    std::vector<u32> replayed;
    {
        Shader::ScratchWalkerScope scratch_walkers; // the replay's walker never runs (srt.h)
        replayed = Replay(in, profile, error);
    }
    ++g_verified;
    const bool same = !error && replayed.size() == spv.size() &&
                      std::memcmp(replayed.data(), spv.data(), spv.size_bytes()) == 0;
    if (same) {
        ++g_identical;
    } else {
        ++g_failed;
        if (g_reported.fetch_add(1) < 40) {
            size_t first = 0;
            while (first < std::min(replayed.size(), spv.size()) && replayed[first] == spv[first]) {
                ++first;
            }
            std::printf("Variant replay: %s %016llx permutation %zu differs: %s (%zu words, "
                        "replayed %zu, first difference at word %zu)\n",
                        StageName(in.hw_stage), static_cast<unsigned long long>(in.hash),
                        in.permutation, error ? error : "other binary", spv.size(),
                        replayed.size(), first);
            std::fflush(stdout);
        }
    }
    Summary();
}

namespace {
constexpr u32 RecordVersion = 1;

void WriteWords(Serialization::Writer& w, const std::vector<u32>& v) {
    w.Write(u32(v.size()));
    w.Write(v.data(), v.size() * sizeof(u32));
}

void ReadWords(Serialization::Reader& r, Serialization::Archive& ar, std::vector<u32>& v) {
    u32 n{};
    r.Read(n);
    if (size_t(n) * sizeof(u32) > ar.Remaining()) {
        throw Serialization::CorruptData{};
    }
    v.resize(n);
    r.Read(v.data(), size_t(n) * sizeof(u32));
}
} // namespace

namespace {
constexpr u32 ListedVersion = 0x10001; // RecordVersion's layout, the code's length only

void WriteBody(Serialization::Archive& ar, const Inputs& in, bool with_code) {
    Serialization::Archive body;
    {
        Serialization::Writer w{body};
        w.Write(with_code ? RecordVersion : ListedVersion);
        w.Write(in.hash);
        w.Write(u32(in.hw_stage));
        w.Write(u32(in.sw_stage));
        w.Write(u64(in.permutation));
        if (with_code) {
            WriteWords(w, in.code);
        } else {
            w.Write(u32(in.code.size()));
        }
        w.Write(in.user_data.data(), sizeof(in.user_data));
        WriteWords(w, in.flat);
        Shader::RuntimeInfo runtime = in.runtime;
        runtime.hw.gs.vs_copy = {};
        w.Write(u32(sizeof(runtime)));
        w.Write(&runtime, sizeof(runtime));
        WriteWords(w, in.geometry_code);
        w.Write(in.binding);
        w.Write(u8(in.fetch.fetch.has_value()));
    }
    if (in.fetch.fetch) {
        in.fetch.fetch->Serialize(body);
        Serialization::Writer w{body};
        w.Write(u32(in.fetch.buffers.size()));
        w.Write(in.fetch.buffers.data(), in.fetch.buffers.size() * sizeof(AmdGpu::Buffer));
    }
    auto bytes = body.TakeOff();
    Serialization::Writer w{ar};
    w.Write(u32(bytes.size()));
    w.Write(bytes.data(), bytes.size());
}

/// `code_words` null: the record holds the code.
bool ReadBody(Serialization::Archive& ar, Inputs* in, u32* code_words) {
    Serialization::Reader r{ar};
    u32 size{};
    if (ar.Remaining() < sizeof(size)) {
        return false;
    }
    r.Read(size);
    if (size > ar.Remaining()) {
        return false;
    }
    if (!in) {
        ar.Advance(size);
        return true;
    }
    std::vector<u8> bytes(size);
    r.Read(bytes.data(), size);
    try {
        Serialization::Archive body{std::move(bytes)};
        Serialization::Reader b{body};
        u32 version{}, hw{}, sw{}, runtime_size{};
        u64 perm{};
        b.Read(version);
        if (version != (code_words ? ListedVersion : RecordVersion)) {
            return false;
        }
        b.Read(in->hash);
        b.Read(hw);
        b.Read(sw);
        b.Read(perm);
        in->hw_stage = Shader::HwStage(hw);
        in->sw_stage = Shader::SwStage(sw);
        in->permutation = size_t(perm);
        if (code_words) {
            b.Read(*code_words);
            in->code.clear();
        } else {
            ReadWords(b, body, in->code);
        }
        b.Read(in->user_data.data(), sizeof(in->user_data));
        ReadWords(b, body, in->flat);
        b.Read(runtime_size);
        if (runtime_size != sizeof(in->runtime)) {
            return false; // another build's RuntimeInfo
        }
        b.Read(&in->runtime, sizeof(in->runtime));
        in->runtime.hw.gs.vs_copy = {};
        ReadWords(b, body, in->geometry_code);
        b.Read(in->binding);
        u8 has_fetch{};
        b.Read(has_fetch);
        in->fetch = {};
        if (has_fetch) {
            Shader::Gcn::FetchShaderData data{};
            if (!data.Deserialize(body)) {
                return false;
            }
            in->fetch.fetch = std::move(data);
            Serialization::Reader b2{body};
            u32 n{};
            b2.Read(n);
            if (size_t(n) * sizeof(AmdGpu::Buffer) > body.Remaining()) {
                return false;
            }
            in->fetch.buffers.resize(n);
            b2.Read(in->fetch.buffers.data(), size_t(n) * sizeof(AmdGpu::Buffer));
        }
    } catch (...) {
        return false;
    }
    return true;
}
} // namespace

void Write(Serialization::Archive& ar, const Inputs& in) {
    {
        Serialization::Writer w{ar};
        w.Write(RecordMagic);
    }
    WriteBody(ar, in, true);
}

void WriteListed(Serialization::Archive& ar, const Inputs& in) {
    WriteBody(ar, in, false);
}

bool ReadListed(Serialization::Archive& ar, Inputs& in, u32& code_words) {
    return ReadBody(ar, &in, &code_words);
}

bool Read(Serialization::Archive& ar, Inputs* in) {
    return ReadBody(ar, in, nullptr);
}

} // namespace Vulkan::VariantRecord
