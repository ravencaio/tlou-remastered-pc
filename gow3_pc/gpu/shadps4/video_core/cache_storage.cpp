// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "core/emulator_settings.h"

#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"

#include <miniz.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <functional>
#include <mutex>
#include <fstream>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace {

// gow3 (SpartanPort c22329f): one mutex guards queued and running writes; a stop drains them.
// gow3 11 Dec 2026: four writers, each with its own queue; a file always goes to the same one
// (by its name), so the writes and removals of one file keep their order. One writer made
// ~365 small files a second: the shader preparation's ~67,000 took 184 s on a GTX 1050 Ti PC
// (a Python test on that disk: 573 files/s with 1 thread, 969 with 2, 1,154 with 4).
constexpr size_t IoShards = 4;
struct IoShard {
    std::condition_variable_any request_cv{};
    std::queue<std::function<void()>> queue{};
    bool busy{};
};
std::array<IoShard, IoShards> io_shards{};
std::condition_variable idle_cv{};
std::mutex m_request{};

bool AllIoIdle() {
    return std::ranges::all_of(io_shards,
                               [](const IoShard& shard) { return shard.queue.empty() && !shard.busy; });
}

mz_zip_archive zip_ar{};
bool ar_is_read_only{true};

} // namespace

namespace Storage {

// GOW3_CACHE_WRITERS=<1-4> sets how many write (default 4).
size_t IoWriters() {
    static const size_t writers = [] {
        const char* env = std::getenv("GOW3_CACHE_WRITERS");
        const size_t wanted = env && *env ? std::strtoul(env, nullptr, 10) : IoShards;
        return std::clamp<size_t>(wanted, 1, IoShards);
    }();
    return writers;
}

// The writer of a file: the archive (one zip writer) has only the first.
size_t IoShardOf(const std::filesystem::path& path) {
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        return 0;
    }
    return std::hash<std::string>{}(path.filename().string()) % IoWriters();
}

void QueueIo(size_t index, std::function<void()>&& request) {
    {
        std::scoped_lock lock{m_request};
        io_shards[index].queue.emplace(std::move(request));
    }
    io_shards[index].request_cv.notify_one();
}

void ProcessIO(const std::stop_token& stoken, size_t index) {
    Common::SetCurrentThreadName("shadPS4:PipelineCacheIO");
    auto& shard = io_shards[index];

    // gow3: a stop drains accepted writes; idle includes the write currently running.
    for (;;) {
        std::function<void()> request;
        {
            std::unique_lock lk{m_request};
            shard.busy = false;
            idle_cv.notify_all();
            Common::CondvarWait(shard.request_cv, lk, stoken, [&] { return !shard.queue.empty(); });
            if (shard.queue.empty()) {
                return;
            }
            request = std::move(shard.queue.front());
            shard.queue.pop();
            shard.busy = true;
        }
        try {
            request();
        } catch (const std::exception& e) {
            LOG_ERROR(Render, "Cache write failed: {}", e.what());
        }
    }
}

constexpr std::string GetBlobFileExtension(BlobType type) {
    switch (type) {
    case BlobType::ShaderMeta: {
        return "meta";
    }
    case BlobType::ShaderBinary: {
        return "spv";
    }
    case BlobType::PipelineKey: {
        return "key";
    }
    case BlobType::ShaderProfile: {
        return "bin";
    }
    default:
        UNREACHABLE();
    }
}

// gow3 5 Dec 2026 (GOW3_SEED_CACHE): the attached seed pack. Its index and the cache folder's
// listing at attach time never change; `shadowed` holds the blobs the session saved or removed.
// Layout (tools/make_seed_cache.py, little endian): "GOW3SEED", u32 version 1, u32 profile size,
// the profile, u32 id size, the id, u32 count, then per file u16 name size, the name, u64 offset
// (from the start of the file), u64 size; then the data.
struct DataBase::Seed {
    std::filesystem::path file;
    std::unordered_map<std::string, std::pair<u64, u64>> entries; ///< file name -> offset, size
    std::unordered_set<std::string> loose; ///< the cache folder's files at attach time
    mutable std::mutex shadow_mutex;
    std::unordered_set<std::string> shadowed;
    std::mutex stream_mutex;
    std::ifstream stream;
    std::atomic<u64> reads{0};

    /// The seed's copy of a cache blob is the one to read.
    bool Serves(const std::string& file_name) const {
        if (!entries.contains(file_name) || loose.contains(file_name)) {
            return false;
        }
        std::scoped_lock lock{shadow_mutex};
        return !shadowed.contains(file_name);
    }
    void Shadow(const std::string& file_name) {
        if (entries.contains(file_name)) {
            std::scoped_lock lock{shadow_mutex};
            shadowed.insert(file_name);
        }
    }
    template <typename T>
    bool Read(const std::string& file_name, std::vector<T>& out) {
        out.clear();
        const auto it = entries.find(file_name);
        if (it == entries.end() || it->second.second % sizeof(T) != 0) {
            return false;
        }
        out.resize(it->second.second / sizeof(T));
        std::scoped_lock lock{stream_mutex};
        stream.clear();
        stream.seekg(std::streamoff(it->second.first));
        stream.read(reinterpret_cast<char*>(out.data()), std::streamsize(it->second.second));
        if (!stream) {
            out.clear();
            return false;
        }
        ++reads;
        return true;
    }
};

void DataBase::Open() {
    if (opened) {
        return;
    }

    const auto& game_info = Common::ElfInfo::Instance();

    using namespace Common::FS;
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_zero_struct(&zip_ar);

        cache_path = GetUserPath(PathType::CacheDir) /
                     std::filesystem::path{game_info.GameSerial()}.replace_extension(".zip");

        if (!mz_zip_reader_init_file(&zip_ar, cache_path.string().c_str(),
                                     MZ_ZIP_FLAG_READ_ALLOW_WRITING) ||
            !mz_zip_validate_archive(&zip_ar, 0)) {
            LOG_INFO(Render, "Cache archive {} is not found or archive is corrupted",
                     cache_path.string().c_str());
            mz_zip_reader_end(&zip_ar);
            mz_zip_writer_init_file(&zip_ar, cache_path.string().c_str(), 0);
        }
    } else {
        cache_path = GetUserPath(PathType::CacheDir) / game_info.GameSerial();
        // gow3: no cache on a directory error, rather than an exception at startup.
        std::error_code error;
        std::filesystem::create_directories(cache_path, error);
        if (error) {
            LOG_WARNING(Render, "Shader cache unavailable at {}: {}", cache_path.string(),
                        error.message());
            return;
        }
        // gow3 13 Nov 2026 (blob_pack.h): packed copies of the small files, read first.
        shader_pack = std::make_unique<BlobPack>(cache_path, "shaders.pack", [](std::string_view file) {
            return file.ends_with(".meta") || file.ends_with(".spv") || file.ends_with(".key");
        });
        binary_pack = std::make_unique<BlobPack>(cache_path / "pipeline-binaries", "binaries.pack",
                                                 [](std::string_view file) {
                                                     return file.ends_with(".bin");
                                                 });
        // gow3 23 Dec 2026 (prepared_pack.h): the shader preparation's blobs.
        prepared = std::make_unique<PreparedPack>(cache_path);
        prepared->Open();
    }

    io_workers.clear();
    for (size_t index = 0; index < IoShards; ++index) {
        io_workers.emplace_back(
            [index](const std::stop_token& stoken) { ProcessIO(stoken, index); });
    }
    opened = true;
}

void DataBase::Close() {
    if (!IsOpened()) {
        return;
    }

    for (auto& worker : io_workers) {
        worker.request_stop();
    }
    io_workers.clear(); // joins: each drains its queue first
    ReportPacks();

    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_writer_finalize_archive(&zip_ar);
        mz_zip_writer_end(&zip_ar);
    }

    opened = false;
    read_ahead = {}; // stops and joins
    shader_pack.reset();
    binary_pack.reset();
    prepared.reset();
    pipeline_store.reset();
    seed.reset();
    LOG_INFO(Render, "Cache dumped");
}

// gow3: waits for queued and running writes, bounded: the worker may be blocked on the disk.
bool DataBase::Flush(std::chrono::milliseconds timeout) {
    if (!IsOpened()) {
        return true;
    }
    std::unique_lock lk{m_request};
    return idle_cv.wait_for(lk, timeout, [] { return AllIoIdle(); });
}

size_t DataBase::PendingWrites() {
    std::scoped_lock lk{m_request};
    size_t pending = 0;
    for (const auto& shard : io_shards) {
        pending += shard.queue.size() + (shard.busy ? 1 : 0);
    }
    return pending;
}

template <typename T>
bool WriteVector(const BlobType type, std::filesystem::path&& path_, std::vector<T>&& v,
                 std::function<void()>&& before = {}) {
    {
        // gow3: the payload moves into the queue instead of being copied on the GPU thread.
        const size_t shard =
            IoShardOf(std::filesystem::path{path_}.replace_extension(GetBlobFileExtension(type)));
        std::function<void()> request = [type, path_ = std::move(path_), v = std::move(v),
                                         before = std::move(before)]() {
            if (before) {
                before();
            }
            auto path{path_};
            path.replace_extension(GetBlobFileExtension(type));
            if (EmulatorSettings.IsPipelineCacheArchived()) {
                ASSERT_MSG(!ar_is_read_only,
                           "The archive is read-only. Did you forget to call `FinishPreload`?");
                if (!mz_zip_writer_add_mem(&zip_ar, path.string().c_str(), v.data(),
                                           v.size() * sizeof(T), MZ_BEST_COMPRESSION)) {
                    LOG_ERROR(Render, "Failed to add {} to the archive", path.string().c_str());
                }
            } else {
                // gow3: write beside and rename into place, so a game that ends during the
                // write (an exit flush may time out) never leaves a truncated blob that
                // the next start would load.
                using namespace Common::FS;
                auto temp{path};
                temp += ".tmp";
                {
                    const auto file = IOFile{temp, FileAccessMode::Create};
                    if (!file.IsOpen() || file.Write(v) != v.size()) {
                        return;
                    }
                }
                // gow3 21 Oct 2026: the rename fails while another thread reads the old blob
                // (the background warm-up): retry, then drop the write rather than leave a
                // half-replaced meta/binary pair behind (WrittenTogether finds those).
                std::error_code error;
                for (int attempt = 0; attempt < 20; ++attempt) {
                    std::filesystem::rename(temp, path, error);
                    if (!error) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                if (error) {
                    static std::atomic<u32> reported{0};
                    if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
                        LOG_WARNING(Render, "Pipeline cache: {} not replaced ({})",
                                    path.filename().string(), error.message());
                    }
                    std::error_code ignored;
                    std::filesystem::remove(temp, ignored);
                }
            }
        };
        QueueIo(shard, std::move(request));
    }
    return true;
}

template <typename T>
void LoadVector(BlobType type, std::filesystem::path& path, std::vector<T>& v) {
    using namespace Common::FS;
    path.replace_extension(GetBlobFileExtension(type));
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        int index{-1};
        index = mz_zip_reader_locate_file(&zip_ar, path.string().c_str(), nullptr, 0);
        if (index < 0) {
            LOG_WARNING(Render, "File {} is not found in the archive", path.string().c_str());
            return;
        }
        mz_zip_archive_file_stat stat{};
        mz_zip_reader_file_stat(&zip_ar, index, &stat);
        v.resize(stat.m_uncomp_size / sizeof(T));
        mz_zip_reader_extract_to_mem(&zip_ar, index, v.data(), stat.m_uncomp_size, 0);
    } else {
        // gow3: a failed or partial load stays a cache miss (an empty vector).
        v.clear();
        const auto file = IOFile{path, FileAccessMode::Read};
        if (!file.IsOpen()) {
            return;
        }
        const auto bytes = file.GetSize();
        if (bytes % sizeof(T) != 0) {
            return;
        }
        v.resize(bytes / sizeof(T));
        if (file.Read(v) != v.size()) {
            v.clear();
            return;
        }
    }
}

bool DataBase::PreparedServes(const std::string& file_name) const {
    return prepared && prepared->Serves(file_name);
}

bool DataBase::SeedServes(const std::string& file_name) const {
    return seed && seed->Serves(file_name) && !PreparedServes(file_name);
}

template <typename T>
bool DataBase::SaveBlob(BlobType type, const std::string& name, std::vector<T>&& data) {
    if (!opened) {
        return false;
    }
    const auto file_name = name + "." + GetBlobFileExtension(type);
    std::function<void()> before;
    if (prepared && type != BlobType::ShaderProfile) {
        const std::span<const u8> bytes{reinterpret_cast<const u8*>(data.data()),
                                        data.size() * sizeof(T)};
        if (prepared->Same(file_name, bytes)) {
            return true; // a pipeline built in play that the preparation listed
        }
        if (prepared->Writing()) {
            // A loose file is read before the pack, so the blob that replaces one stays loose.
            std::error_code error;
            if (!std::filesystem::exists(cache_path / file_name, error) &&
                prepared->Add(file_name, bytes)) {
                if (seed) {
                    seed->Shadow(file_name);
                }
                return true;
            }
        }
        before = prepared->Hide(file_name);
    }
    if (shader_pack && type != BlobType::ShaderProfile) {
        shader_pack->Invalidate(file_name);
    }
    if (seed) {
        seed->Shadow(file_name);
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data), std::move(before));
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u8>&& data) {
    return SaveBlob(type, name, std::move(data));
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u32>&& data) {
    return SaveBlob(type, name, std::move(data));
}

template <typename T>
void DataBase::LoadBlob(BlobType type, const std::string& name, std::vector<T>& data) {
    if (!opened) {
        return;
    }
    const bool packed = shader_pack && type != BlobType::ShaderProfile;
    const auto file_name = name + "." + GetBlobFileExtension(type);
    if (packed && PreparedServes(file_name)) {
        prepared->Read(file_name, data); // a damaged copy is a miss, as an unreadable file
        return;
    }
    if (packed && shader_pack->Read(file_name, data)) {
        return;
    }
    if (type != BlobType::ShaderProfile && SeedServes(file_name)) {
        seed->Read(file_name, data);
        return;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    LoadVector(type, path, data);
    if (packed && !data.empty()) {
        shader_pack->Keep(file_name, {reinterpret_cast<const u8*>(data.data()),
                                      data.size() * sizeof(data[0])});
    }
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u8>& data) {
    LoadBlob(type, name, data);
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u32>& data) {
    LoadBlob(type, name, data);
}

size_t DataBase::CountBlobs(BlobType type) {
    const auto& ext = GetBlobFileExtension(type);
    size_t count = 0;
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        const auto num_files = mz_zip_reader_get_num_files(&zip_ar);
        for (int index = 0; index < num_files; ++index) {
            std::array<char, MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE> file_name{};
            mz_zip_reader_get_filename(&zip_ar, index, file_name.data(), file_name.size());
            count += std::string{file_name.data()}.ends_with(ext);
        }
        return count;
    }
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator{cache_path, error}) {
        count += entry.path().extension().string().ends_with(ext);
    }
    if (prepared) {
        prepared->ForEach("." + ext, [&](const std::string&) {
            ++count;
            return true;
        });
    }
    if (seed) {
        for (const auto& [file_name, place] : seed->entries) {
            count += file_name.ends_with("." + ext) && SeedServes(file_name);
        }
    }
    return count;
}

void DataBase::ForEachBlobName(BlobType type,
                               const std::function<void(const std::string& name)>& func) {
    const auto ext = "." + GetBlobFileExtension(type);
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        const auto num_files = mz_zip_reader_get_num_files(&zip_ar);
        for (int index = 0; index < num_files; ++index) {
            std::array<char, MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE> file_name{};
            mz_zip_reader_get_filename(&zip_ar, index, file_name.data(), file_name.size());
            const std::string name{file_name.data()};
            if (name.ends_with(ext)) {
                func(name.substr(0, name.size() - ext.size()));
            }
        }
        return;
    }
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator{cache_path, error}) {
        if (entry.path().extension().string() == ext) {
            func(entry.path().stem().string());
        }
    }
    if (prepared) {
        prepared->ForEach(ext, [&](const std::string& file_name) {
            func(file_name.substr(0, file_name.size() - ext.size()));
            return true;
        });
    }
    if (seed) {
        for (const auto& [file_name, place] : seed->entries) {
            if (file_name.ends_with(ext) && SeedServes(file_name)) {
                func(file_name.substr(0, file_name.size() - ext.size()));
            }
        }
    }
}

bool DataBase::Exists(BlobType type, const std::string& name) const {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return false;
    }
    const auto file_name = name + "." + GetBlobFileExtension(type);
    if (type != BlobType::ShaderProfile && PreparedServes(file_name)) {
        return true;
    }
    auto path = cache_path / name;
    path.replace_extension(GetBlobFileExtension(type));
    std::error_code error;
    if (std::filesystem::exists(path, error)) {
        return true;
    }
    return type != BlobType::ShaderProfile && SeedServes(file_name);
}

std::filesystem::path DataBase::LooseFolder() const {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return {};
    }
    return cache_path;
}

bool DataBase::ConcurrentReads() const {
    return !EmulatorSettings.IsPipelineCacheArchived();
}

void DataBase::ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func,
                           const std::function<bool()>& stop) {
    const auto& ext = GetBlobFileExtension(type);
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        const auto num_files = mz_zip_reader_get_num_files(&zip_ar);
        for (int index = 0; index < num_files; ++index) {
            std::array<char, MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE> file_name{};
            file_name.fill(0);
            mz_zip_reader_get_filename(&zip_ar, index, file_name.data(), file_name.size());
            if (std::string{file_name.data()}.ends_with(ext)) {
                mz_zip_archive_file_stat stat{};
                mz_zip_reader_file_stat(&zip_ar, index, &stat);
                std::vector<u8> data(stat.m_uncomp_size);
                mz_zip_reader_extract_to_mem(&zip_ar, index, data.data(), data.size(), 0);
                func(std::move(data));
            }
        }
    } else {
        for (const auto& file_name : std::filesystem::directory_iterator{cache_path}) {
            if (stop && stop()) {
                return;
            }
            if (file_name.path().extension().string().ends_with(ext)) {
                std::vector<u8> data;
                if (shader_pack && type != BlobType::ShaderProfile) {
                    const auto name = file_name.path().filename().string();
                    if (shader_pack->Read(name, data)) {
                        func(std::move(data));
                        continue;
                    }
                }
                using namespace Common::FS;
                const auto& file = IOFile{file_name, FileAccessMode::Read};
                if (file.IsOpen()) {
                    data.resize(file.GetSize());
                    file.Read(data);
                    if (shader_pack && type != BlobType::ShaderProfile) {
                        shader_pack->Keep(file_name.path().filename().string(), data);
                    }
                    func(std::move(data));
                }
            }
        }
        if (prepared && type != BlobType::ShaderProfile) {
            std::vector<std::string> names;
            prepared->ForEach("." + ext, [&](const std::string& file_name) {
                names.push_back(file_name);
                return true;
            });
            for (const auto& file_name : names) {
                if (stop && stop()) {
                    return;
                }
                std::vector<u8> data;
                if (prepared->Read(file_name, data)) {
                    func(std::move(data));
                }
            }
        }
        if (seed && type != BlobType::ShaderProfile) {
            for (const auto& [file_name, place] : seed->entries) {
                if (stop && stop()) {
                    return;
                }
                std::vector<u8> data;
                if (file_name.ends_with("." + ext) && SeedServes(file_name) &&
                    seed->Read(file_name, data)) {
                    func(std::move(data));
                }
            }
        }
    }
}

void DataBase::Clear() {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return;
    }
    // gow3 13 Nov 2026: a mapped pack can be neither deleted nor moved.
    shader_pack->Close();
    binary_pack->Close();
    prepared->Close();
    std::error_code ec;
    u64 removed = 0;
    for (const auto& entry : std::filesystem::directory_iterator(cache_path, ec)) {
        if (entry.is_regular_file(ec) && std::filesystem::remove(entry.path(), ec)) {
            ++removed;
        }
    }
    LOG_WARNING(Render, "Pipeline cache cleared ({} files): it is rebuilt for this build", removed);
}

// gow3 21 Oct 2026: the cache holds one GPU's shaders. A laptop that runs the game on its
// integrated GPU one time and on its graphics card the next lost the whole cache at every switch
// (4478 files on the laptop, then 0.5 s compile freezes for minutes). The other GPU's
// cache now waits beside this one (<serial>.gpu-<n>, at most MaxKept) and comes back on a switch.
bool DataBase::SwapCache(const std::function<bool(const std::vector<u8>&)>& matches) {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return false;
    }
    shader_pack->Close();
    binary_pack->Close();
    prepared->Close();
    namespace fs = std::filesystem;
    constexpr size_t MaxKept = 2;
    const fs::path parent = cache_path.parent_path();
    const std::string prefix = cache_path.filename().string() + ".gpu-";
    const auto stored_profile = [&](const fs::path& dir) {
        std::vector<u8> data;
        using namespace Common::FS;
        const IOFile file{dir / ("profile." + GetBlobFileExtension(BlobType::ShaderProfile)),
                          FileAccessMode::Read};
        if (file.IsOpen()) {
            data.resize(file.GetSize());
            file.Read(data);
        }
        return data;
    };
    std::error_code ec;
    std::vector<fs::path> kept;
    for (const auto& entry : fs::directory_iterator(parent, ec)) {
        if (entry.is_directory(ec) && entry.path().filename().string().starts_with(prefix)) {
            kept.push_back(entry.path());
        }
    }
    fs::path aside;
    for (u32 n = 1; aside.empty() || fs::exists(aside, ec); ++n) {
        aside = parent / fmt::format("{}{}", prefix, n);
    }
    fs::rename(cache_path, aside, ec);
    if (ec) {
        LOG_WARNING(Render, "Pipeline cache: could not put the other GPU's cache aside ({})",
                    ec.message());
        Clear();
        return false;
    }
    // This GPU's most recently used cache comes back. A build without this swap (it clears the
    // cache instead) run in between can leave two of one GPU (21 Oct, laptop): the older
    // one goes, so it neither comes back stale later nor holds a place.
    const auto stamp = [](const fs::path& dir) {
        std::error_code time_ec;
        return fs::last_write_time(dir, time_ec);
    };
    std::vector<fs::path> mine;
    for (const auto& dir : kept) {
        if (matches(stored_profile(dir))) {
            mine.push_back(dir);
        }
    }
    std::ranges::sort(mine, std::ranges::greater{}, stamp);
    bool restored = false;
    if (!mine.empty()) {
        fs::rename(mine.front(), cache_path, ec);
        restored = !ec;
        if (restored) {
            std::erase(kept, mine.front());
            for (size_t i = 1; i < mine.size(); ++i) {
                std::error_code remove_ec;
                fs::remove_all(mine[i], remove_ec);
                LOG_WARNING(Render, "Pipeline cache: an older cache of this GPU removed ({})",
                            mine[i].filename().string());
                std::erase(kept, mine[i]);
            }
        }
    }
    if (!restored) {
        fs::create_directories(cache_path, ec);
    }
    // The least recently used caches of other GPUs go once more than MaxKept wait (this one
    // counts). A folder's write time moves only when a shader is added, so the one just put aside
    // (used last, maybe without new shaders) is stamped now and never goes; the others are ranked
    // by the stamp they got when they were put aside.
    std::error_code stamp_ec;
    fs::last_write_time(aside, fs::file_time_type::clock::now(), stamp_ec);
    std::ranges::sort(kept, {}, [&](const fs::path& dir) {
        std::error_code time_ec;
        return fs::last_write_time(dir, time_ec);
    });
    kept.push_back(aside);
    while (kept.size() > MaxKept) {
        fs::remove_all(kept.front(), ec);
        kept.erase(kept.begin());
    }
    LOG_WARNING(Render, "Pipeline cache: another GPU's cache put aside as {}; {}",
                aside.filename().string(),
                restored ? "this GPU's earlier cache restored" : "this GPU starts a new cache");
    prepared->Open();
    return restored;
}

void DataBase::Remove(BlobType type, const std::string& name) {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return;
    }
    if (shader_pack && type != BlobType::ShaderProfile) {
        shader_pack->Invalidate(name + "." + GetBlobFileExtension(type));
    }
    if (seed) {
        seed->Shadow(name + "." + GetBlobFileExtension(type));
    }
    std::function<void()> before;
    if (prepared && type != BlobType::ShaderProfile) {
        before = prepared->Hide(name + "." + GetBlobFileExtension(type));
    }
    auto path = cache_path / (name + "." + GetBlobFileExtension(type));
    const size_t shard = IoShardOf(path);
    QueueIo(shard, [path = std::move(path), before = std::move(before)] {
        if (before) {
            before();
        }
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(std::filesystem::path{path} += ".tmp", ignored);
    });
}

bool DataBase::WrittenTogether(BlobType type_a, const std::string& name_a, BlobType type_b,
                               const std::string& name_b) const {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return true;
    }
    {
        // The preparation wrote its pairs together; one half replaced since then was not.
        const bool pack_a = PreparedServes(name_a + "." + GetBlobFileExtension(type_a));
        const bool pack_b = PreparedServes(name_b + "." + GetBlobFileExtension(type_b));
        if (pack_a || pack_b) {
            return pack_a && pack_b;
        }
    }
    if (seed) {
        // A seed's pair was made together; a pair of a seed blob and a cache blob was not.
        const bool seed_a = seed->Serves(name_a + "." + GetBlobFileExtension(type_a));
        const bool seed_b = seed->Serves(name_b + "." + GetBlobFileExtension(type_b));
        if (seed_a || seed_b) {
            return seed_a && seed_b;
        }
    }
    namespace fs = std::filesystem;
    const auto path_a = cache_path / (name_a + "." + GetBlobFileExtension(type_a));
    const auto path_b = cache_path / (name_b + "." + GetBlobFileExtension(type_b));
    std::error_code ec;
    if (fs::exists(fs::path{path_a} += ".tmp", ec) || fs::exists(fs::path{path_b} += ".tmp", ec)) {
        return false;
    }
    const auto time_a = fs::last_write_time(path_a, ec);
    if (ec) {
        return true; // the load fails on its own
    }
    const auto time_b = fs::last_write_time(path_b, ec);
    if (ec) {
        return true;
    }
    // Both are saved by one compile, the binary first: milliseconds apart (seconds when the
    // IO thread is busy). One rewritten by a later session is minutes or days apart.
    const auto apart = time_a > time_b ? time_a - time_b : time_b - time_a;
    return apart <= std::chrono::seconds(30);
}

bool DataBase::AttachSeed(const std::filesystem::path& file,
                          const std::function<bool(std::span<const u8> profile)>& matches,
                          std::string& id) {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return false;
    }
    auto attached = std::make_shared<Seed>();
    attached->file = file;
    auto& in = attached->stream;
    in.open(file, std::ios::binary | std::ios::ate);
    if (!in) {
        return false;
    }
    const u64 file_size = u64(in.tellg());
    in.seekg(0);
    const auto read_u = [&](auto& value) {
        in.read(reinterpret_cast<char*>(&value), sizeof(value));
        return bool(in);
    };
    const auto read_bytes = [&](u32 size, auto& out) {
        if (size > (64u << 20)) {
            return false;
        }
        out.resize(size);
        in.read(reinterpret_cast<char*>(out.data()), size);
        return bool(in);
    };
    char magic[8]{};
    in.read(magic, sizeof(magic));
    u32 version{}, profile_size{}, id_size{}, count{};
    std::vector<u8> profile;
    if (!in || std::string_view{magic, 8} != "GOW3SEED" || !read_u(version) || version != 1 ||
        !read_u(profile_size) || !read_bytes(profile_size, profile) || !matches(profile) ||
        !read_u(id_size) || !read_bytes(id_size, id) || !read_u(count) || count > (1u << 22)) {
        return false;
    }
    attached->entries.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        u16 name_size{};
        std::string name;
        u64 offset{}, size{};
        if (!read_u(name_size) || !read_bytes(name_size, name) || !read_u(offset) ||
            !read_u(size) || offset > file_size || size > file_size - offset) {
            return false;
        }
        attached->entries.emplace(std::move(name), std::pair{offset, size});
    }
    std::error_code error;
    for (std::filesystem::directory_iterator it(cache_path, error), end; !error && it != end;
         it.increment(error)) {
        attached->loose.insert(it->path().filename().string());
    }
    seed = std::move(attached);
    return true;
}

bool DataBase::ReadSeedFile(const std::string& file_name, std::vector<u8>& data) {
    return seed && seed->Read(file_name, data);
}

void DataBase::ReportSeed() const {
    if (!seed) {
        return;
    }
    size_t served = 0;
    for (const auto& [file_name, place] : seed->entries) {
        served += seed->Serves(file_name);
    }
    std::printf("Seed cache: %llu reads from %s (%zu of its %zu files still served from it)\n",
                static_cast<unsigned long long>(seed->reads.load()), seed->file.string().c_str(),
                served, seed->entries.size());
    std::fflush(stdout);
}

bool DataBase::BeginPrepared() {
    if (!opened || !prepared) {
        return false;
    }
    // A blob still on its way to a loose file would not be seen as one (SaveBlob).
    Flush(std::chrono::seconds(10));
    return prepared->Begin();
}

PreparedPack::WriteResult DataBase::FinishPrepared() {
    if (!opened || !prepared || !prepared->Writing()) {
        return {};
    }
    // The removals queued meanwhile end first: a loose file left with the name of a blob now in
    // the pack would look like another build's (PreparedPack::Open).
    if (!Flush(std::chrono::seconds(30))) {
        prepared->Open(); // the new pack is given up, the old one stays
        return {};
    }
    return prepared->Finish();
}

u64 DataBase::PreparedId() const {
    return prepared ? prepared->Id() : 0;
}

void DataBase::ReportPrepared() const {
    if (!prepared || prepared->Id() == 0) {
        return;
    }
    std::printf("Prepared shaders: %llu reads from prepared.pack (GOW3_PREPARED_PACK=0: off)\n",
                static_cast<unsigned long long>(prepared->Reads()));
    std::fflush(stdout);
}

BlobPack* DataBase::PackFor(const std::filesystem::path& directory) const {
    if (!opened || !binary_pack) {
        return nullptr;
    }
    return directory.lexically_normal() == (cache_path / "pipeline-binaries").lexically_normal()
               ? binary_pack.get()
               : nullptr;
}

void DataBase::OpenPipelineStore(u64 driver) {
    if (!opened || pipeline_store || EmulatorSettings.IsPipelineCacheArchived() ||
        !PipelineStore::Enabled()) {
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    auto store = std::make_unique<PipelineStore>(cache_path / "pipeline-binaries", driver);
    if (!store->Open()) {
        std::printf("Pipeline store: not available, one file per pipeline\n");
        std::fflush(stdout);
        return;
    }
    std::printf("Pipeline store: %zu compiled pipelines in one file, %.1f MiB (opened in %.0f ms; "
                "GOW3_PIPELINE_STORE=0: one file each)\n",
                store->Count(), store->Bytes() / 1048576.0,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                          started)
                    .count());
    std::fflush(stdout);
    pipeline_store = std::move(store);
}

PipelineStore* DataBase::StoreFor(const std::filesystem::path& directory) const {
    if (!opened || !pipeline_store) {
        return nullptr;
    }
    return directory.lexically_normal() == (cache_path / "pipeline-binaries").lexically_normal()
               ? pipeline_store.get()
               : nullptr;
}

std::vector<std::filesystem::path> DataBase::LoosePipelines() const {
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    std::error_code error;
    for (std::filesystem::directory_iterator it(cache_path / "pipeline-binaries", error), end;
         !error && it != end; it.increment(error)) {
        std::error_code time_error;
        if (it->path().extension() == ".bin") {
            files.emplace_back(it->last_write_time(time_error), it->path());
        }
    }
    std::ranges::sort(files);
    std::vector<std::filesystem::path> paths;
    paths.reserve(files.size());
    for (auto& [time, path] : files) {
        paths.push_back(std::move(path));
    }
    return paths;
}

void DataBase::DropBinaryPack() {
    if (!binary_pack) {
        return;
    }
    binary_pack->Close();
    std::error_code error;
    std::filesystem::remove(cache_path / "pipeline-binaries" / "binaries.pack", error);
    std::filesystem::remove(cache_path / "pipeline-binaries" / "binaries.pack.new", error);
}

void DataBase::StartReadAhead() {
    if (!opened || read_ahead.joinable()) {
        return;
    }
    if (pipeline_store) {
        pipeline_store->Remap(); // with what the preparation added
    }
    const char* env = std::getenv("GOW3_CACHE_READ_AHEAD");
    if (env && env[0] == '0') {
        return;
    }
    const auto views = [this] {
        std::vector<std::shared_ptr<const MappedFile>> list;
        for (auto view : {pipeline_store ? pipeline_store->View() : nullptr,
                          prepared ? prepared->View() : nullptr}) {
            if (view) {
                list.push_back(std::move(view));
            }
        }
        return list;
    };
    u64 total = 0;
    for (const auto& view : views()) {
        total += view->size;
    }
    if (!total) {
        return;
    }
    // The game's working set grows to 5-6.5 GiB after this, but when memory runs short these pages
    // are the cheapest to give up (nothing to write). With 3.2 GiB available, as beside a browser
    // on a 16 GB PC, the objects of a new area still came at once, at the same frame rate.
    constexpr u64 GameBytes = 2ull << 30;
    const u64 available = AvailableMemory();
    if (!env && available < total + GameBytes) {
        std::printf("Cache read ahead: off, %.1f GiB of memory available (%.0f MiB to read; "
                    "GOW3_CACHE_READ_AHEAD=1: read anyway)\n",
                    available / 1073741824.0, total / 1048576.0);
        std::fflush(stdout);
        return;
    }
    read_ahead = std::jthread([views, total](const std::stop_token& stop) {
        Common::SetCurrentThreadName("GoW3:CacheReadAhead");
        const auto sleep = [&](auto time) { Common::StoppableTimedWait(stop, time); };
        constexpr u64 PartBytes = 8ull << 20;
        const auto started = std::chrono::steady_clock::now();
        for (bool first = true; !stop.stop_requested(); first = false) {
            // Later rounds only touch the pages, so that they stay the last to be given up, while
            // the system has memory to spare.
            if (!first && AvailableMemory() < (1536ull << 20)) {
                sleep(std::chrono::seconds(60));
                continue;
            }
            for (const auto& view : views()) {
                for (u64 at = 0; at < view->size && !stop.stop_requested(); at += PartBytes) {
                    view->Bring(at, PartBytes);
                    if (!first) {
                        sleep(std::chrono::milliseconds(5));
                    }
                }
            }
            if (first && !stop.stop_requested()) {
                std::printf("Cache read ahead: %.0f MiB in memory in %.1f s "
                            "(GOW3_CACHE_READ_AHEAD=0: off)\n",
                            total / 1048576.0,
                            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                          started)
                                .count());
                std::fflush(stdout);
            }
            sleep(std::chrono::seconds(60));
        }
    });
}

void DataBase::FinishPacks() {
    if (!opened || !shader_pack || !BlobPack::Enabled() || packs_finished.exchange(true)) {
        return;
    }
    for (auto* pack : {shader_pack.get(), binary_pack.get()}) {
        const auto result = pack->Finish();
        if (result.built) {
            std::printf("Cache pack: %zu files packed from this session's reads (%.1f MiB; %zu of "
                        "%zu were in the old pack), used from the next start\n",
                        result.written, result.bytes / 1048576.0, result.covered,
                        result.loose_files);
        }
    }
    std::fflush(stdout);
}

void DataBase::ReportPacks() const {
    if (!shader_pack || !BlobPack::Enabled()) {
        return;
    }
    std::printf("Cache pack: shaders %llu reads packed, %llu from files; pipeline binaries %llu "
                "packed, %llu from files (GOW3_CACHE_PACK=0: off)\n",
                static_cast<unsigned long long>(shader_pack->Hits()),
                static_cast<unsigned long long>(shader_pack->Misses()),
                static_cast<unsigned long long>(binary_pack->Hits()),
                static_cast<unsigned long long>(binary_pack->Misses()));
    if (pipeline_store) {
        std::printf("Pipeline store: %llu reads, %llu pipelines added\n",
                    static_cast<unsigned long long>(pipeline_store->Reads()),
                    static_cast<unsigned long long>(pipeline_store->Added()));
    }
    std::fflush(stdout);
}

void DataBase::FinishPreload() {
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_writer_init_from_reader(&zip_ar, cache_path.string().c_str());
        ar_is_read_only = false;
    }
}

} // namespace Storage
