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
std::condition_variable_any request_cv{};
std::condition_variable idle_cv{};
std::queue<std::function<void()>> req_queue{};
bool io_busy{};
std::mutex m_request{};

mz_zip_archive zip_ar{};
bool ar_is_read_only{true};

} // namespace

namespace Storage {

void ProcessIO(const std::stop_token& stoken) {
    Common::SetCurrentThreadName("shadPS4:PipelineCacheIO");

    // gow3: a stop drains accepted writes; idle includes the write currently running.
    for (;;) {
        std::function<void()> request;
        {
            std::unique_lock lk{m_request};
            io_busy = false;
            idle_cv.notify_all();
            Common::CondvarWait(request_cv, lk, stoken, [&] { return !req_queue.empty(); });
            if (req_queue.empty()) {
                return;
            }
            request = std::move(req_queue.front());
            req_queue.pop();
            io_busy = true;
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

// gow3 15 Dec 2026: shader preparation's blobs on their way into a prepared pack (BeginCapture).
// The data goes to <pack>.data as it comes; EndCapture writes the header and index, then the data.
struct DataBase::Capture {
    std::filesystem::path pack;
    std::filesystem::path data_path;
    std::ofstream data;
    std::mutex mutex;
    std::unordered_map<std::string, std::pair<u64, u64>> entries; ///< file name -> offset, size
    u64 size = 0;
    bool failed = false;
};

DataBase::Seed* DataBase::Server(const std::string& file_name) const {
    for (const auto& attached : seeds) {
        if (attached->Serves(file_name)) {
            return attached.get();
        }
    }
    return nullptr;
}

void DataBase::ShadowSeeds(const std::string& file_name) {
    for (const auto& attached : seeds) {
        attached->Shadow(file_name);
    }
}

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
    }

    io_worker = std::jthread{ProcessIO};
    opened = true;
}

void DataBase::Close() {
    if (!IsOpened()) {
        return;
    }

    io_worker.request_stop();
    io_worker.join();
    ReportPacks();

    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_writer_finalize_archive(&zip_ar);
        mz_zip_writer_end(&zip_ar);
    }

    opened = false;
    shader_pack.reset();
    binary_pack.reset();
    seeds.clear();
    capture.reset();
    LOG_INFO(Render, "Cache dumped");
}

// gow3: waits for queued and running writes, bounded: the worker may be blocked on the disk.
bool DataBase::Flush(std::chrono::milliseconds timeout) {
    if (!IsOpened()) {
        return true;
    }
    std::unique_lock lk{m_request};
    return idle_cv.wait_for(lk, timeout, [] { return req_queue.empty() && !io_busy; });
}

template <typename T>
bool WriteVector(const BlobType type, std::filesystem::path&& path_, std::vector<T>&& v) {
    {
        // gow3: the payload moves into the queue instead of being copied on the GPU thread.
        std::function<void()> request = [type, path_ = std::move(path_), v = std::move(v)]() {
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
        std::scoped_lock lock{m_request};
        req_queue.emplace(std::move(request));
    }
    request_cv.notify_one();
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

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u8>&& data) {
    if (!opened) {
        return false;
    }
    if (shader_pack && type != BlobType::ShaderProfile) {
        shader_pack->Invalidate(name + "." + GetBlobFileExtension(type));
    }
    ShadowSeeds(name + "." + GetBlobFileExtension(type));
    if (capture && Captured(type, name, {reinterpret_cast<const u8*>(data.data()),
                                         data.size() * sizeof(data[0])})) {
        return true;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data));
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u32>&& data) {
    if (!opened) {
        return false;
    }
    if (shader_pack && type != BlobType::ShaderProfile) {
        shader_pack->Invalidate(name + "." + GetBlobFileExtension(type));
    }
    ShadowSeeds(name + "." + GetBlobFileExtension(type));
    if (capture && Captured(type, name, {reinterpret_cast<const u8*>(data.data()),
                                         data.size() * sizeof(data[0])})) {
        return true;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data));
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u8>& data) {
    if (!opened) {
        return;
    }
    const bool packed = shader_pack && type != BlobType::ShaderProfile;
    const auto file_name = packed ? name + "." + GetBlobFileExtension(type) : std::string{};
    if (packed && shader_pack->Read(file_name, data)) {
        return;
    }
    if (!seeds.empty() && type != BlobType::ShaderProfile) {
        const auto seed_name = name + "." + GetBlobFileExtension(type);
        if (auto* server = Server(seed_name)) {
            server->Read(seed_name, data);
            return;
        }
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    LoadVector(type, path, data);
    if (packed && !data.empty()) {
        shader_pack->Keep(file_name, {reinterpret_cast<const u8*>(data.data()),
                                      data.size() * sizeof(data[0])});
    }
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u32>& data) {
    if (!opened) {
        return;
    }
    const bool packed = shader_pack && type != BlobType::ShaderProfile;
    const auto file_name = packed ? name + "." + GetBlobFileExtension(type) : std::string{};
    if (packed && shader_pack->Read(file_name, data)) {
        return;
    }
    if (!seeds.empty() && type != BlobType::ShaderProfile) {
        const auto seed_name = name + "." + GetBlobFileExtension(type);
        if (auto* server = Server(seed_name)) {
            server->Read(seed_name, data);
            return;
        }
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    LoadVector(type, path, data);
    if (packed && !data.empty()) {
        shader_pack->Keep(file_name, {reinterpret_cast<const u8*>(data.data()),
                                      data.size() * sizeof(data[0])});
    }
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
    for (const auto& attached : seeds) {
        for (const auto& [file_name, place] : attached->entries) {
            count += file_name.ends_with("." + ext) && Server(file_name) == attached.get();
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
    for (const auto& attached : seeds) {
        for (const auto& [file_name, place] : attached->entries) {
            if (file_name.ends_with(ext) && Server(file_name) == attached.get()) {
                func(file_name.substr(0, file_name.size() - ext.size()));
            }
        }
    }
}

bool DataBase::Exists(BlobType type, const std::string& name) const {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return false;
    }
    auto path = cache_path / name;
    path.replace_extension(GetBlobFileExtension(type));
    std::error_code error;
    if (std::filesystem::exists(path, error)) {
        return true;
    }
    return type != BlobType::ShaderProfile &&
           Server(name + "." + GetBlobFileExtension(type)) != nullptr;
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
        for (const auto& attached : seeds) {
            if (type == BlobType::ShaderProfile) {
                break;
            }
            for (const auto& [file_name, place] : attached->entries) {
                if (stop && stop()) {
                    return;
                }
                std::vector<u8> data;
                if (file_name.ends_with("." + ext) && Server(file_name) == attached.get() &&
                    attached->Read(file_name, data)) {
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
    // gow3 13 Nov 2026: a mapped pack can be neither deleted nor moved (nor an attached one).
    shader_pack->Close();
    binary_pack->Close();
    seeds.clear();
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
    seeds.clear();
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
    return restored;
}

void DataBase::Remove(BlobType type, const std::string& name) {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return;
    }
    if (shader_pack && type != BlobType::ShaderProfile) {
        shader_pack->Invalidate(name + "." + GetBlobFileExtension(type));
    }
    ShadowSeeds(name + "." + GetBlobFileExtension(type));
    auto path = cache_path / (name + "." + GetBlobFileExtension(type));
    {
        std::scoped_lock lock{m_request};
        req_queue.emplace([path = std::move(path)] {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
            std::filesystem::remove(std::filesystem::path{path} += ".tmp", ignored);
        });
    }
    request_cv.notify_one();
}

bool DataBase::WrittenTogether(BlobType type_a, const std::string& name_a, BlobType type_b,
                               const std::string& name_b) const {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return true;
    }
    if (!seeds.empty()) {
        // A pack's pair was made together; a pair from two packs, or of a pack blob and a cache
        // blob, was not.
        const auto* seed_a = Server(name_a + "." + GetBlobFileExtension(type_a));
        const auto* seed_b = Server(name_b + "." + GetBlobFileExtension(type_b));
        if (seed_a || seed_b) {
            return seed_a == seed_b;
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
    seeds.push_back(std::move(attached));
    return true;
}

bool DataBase::ReadSeedFile(const std::string& file_name, std::vector<u8>& data) {
    for (const auto& attached : seeds) {
        if (attached->Read(file_name, data)) {
            return true;
        }
    }
    return false;
}

void DataBase::ReportSeed() const {
    for (const auto& attached : seeds) {
        size_t served = 0;
        for (const auto& [file_name, place] : attached->entries) {
            served += Server(file_name) == attached.get();
        }
        std::printf("Seed cache: %llu reads from %s (%zu of its %zu files still served from it)\n",
                    static_cast<unsigned long long>(attached->reads.load()),
                    attached->file.string().c_str(), served, attached->entries.size());
    }
    std::fflush(stdout);
}

namespace {
constexpr std::string_view PreparedPrefix = "prepared-";
constexpr std::string_view PreparedExtension = ".pack";

bool IsPreparedPack(const std::filesystem::path& file) {
    const auto name = file.filename().string();
    return name.starts_with(PreparedPrefix) && name.ends_with(PreparedExtension);
}
} // namespace

bool DataBase::BeginCapture() {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived() || capture) {
        return false;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    // A capture that ended with the game: its data and a pack never renamed into place.
    for (fs::directory_iterator it(cache_path, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (name.starts_with(PreparedPrefix) && (name.ends_with(".data") || name.ends_with(".tmp"))) {
            std::error_code ignored;
            fs::remove(it->path(), ignored);
        }
    }
    auto started = std::make_shared<Capture>();
    // A new name each time: an attached pack is an open file that cannot be replaced.
    const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    started->pack = cache_path / fmt::format("{}{}{}", PreparedPrefix, stamp, PreparedExtension);
    started->data_path = fs::path{started->pack} += ".data";
    started->data.open(started->data_path, std::ios::binary | std::ios::trunc);
    if (!started->data) {
        LOG_WARNING(Render, "Shader preparation: cannot write {}; loose files instead",
                    started->data_path.string());
        return false;
    }
    capture = std::move(started);
    return true;
}

bool DataBase::Captured(BlobType type, const std::string& name, std::span<const u8> bytes) {
    if (type == BlobType::ShaderProfile) {
        return false;
    }
    const auto file_name = name + "." + GetBlobFileExtension(type);
    // A blob the cache folder has stays a loose file: the folder's copy would win over the pack's.
    std::error_code ec;
    if (std::filesystem::exists(cache_path / file_name, ec)) {
        return false;
    }
    std::scoped_lock lock{capture->mutex};
    if (capture->failed) {
        return true; // EndCapture keeps nothing
    }
    capture->data.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    if (!capture->data) {
        capture->failed = true;
        return true;
    }
    capture->entries.insert_or_assign(file_name, std::pair{capture->size, u64(bytes.size())});
    capture->size += bytes.size();
    return true;
}

bool DataBase::EndCapture(std::span<const u8> profile, const std::string& id,
                          const std::function<void(u64 done, u64 total)>& progress) {
    if (!capture) {
        return false;
    }
    namespace fs = std::filesystem;
    const auto done = std::move(capture);
    done->data.close();
    std::error_code ec;
    const fs::path temp = fs::path{done->pack} += ".tmp";
    const auto discard = [&](const char* why) {
        LOG_WARNING(Render, "Shader preparation: {} not written ({})", done->pack.string(), why);
        std::error_code ignored;
        fs::remove(done->data_path, ignored);
        fs::remove(temp, ignored);
        return false;
    };
    if (done->failed || done->data.fail()) {
        return discard("its data could not be written");
    }
    if (done->entries.empty()) {
        fs::remove(done->data_path, ec);
        return true;
    }
    // The header and index (the layout AttachSeed reads), then the data.
    std::vector<u8> header;
    const auto put = [&](const void* p, size_t n) {
        header.insert(header.end(), static_cast<const u8*>(p), static_cast<const u8*>(p) + n);
    };
    const auto put_u32 = [&](u32 value) { put(&value, sizeof(value)); };
    put("GOW3SEED", 8);
    put_u32(1);
    put_u32(u32(profile.size()));
    put(profile.data(), profile.size());
    put_u32(u32(id.size()));
    put(id.data(), id.size());
    put_u32(u32(done->entries.size()));
    u64 index_size = 0;
    for (const auto& [file_name, place] : done->entries) {
        index_size += sizeof(u16) + file_name.size() + 2 * sizeof(u64);
    }
    const u64 data_start = header.size() + index_size;
    for (const auto& [file_name, place] : done->entries) {
        const u16 name_size = u16(file_name.size());
        put(&name_size, sizeof(name_size));
        put(file_name.data(), file_name.size());
        const u64 offset = data_start + place.first;
        put(&offset, sizeof(offset));
        put(&place.second, sizeof(place.second));
    }
    {
        std::ofstream out{temp, std::ios::binary | std::ios::trunc};
        std::ifstream in{done->data_path, std::ios::binary};
        if (!out || !in) {
            return discard("cannot open its files");
        }
        out.write(reinterpret_cast<const char*>(header.data()), std::streamsize(header.size()));
        std::vector<char> chunk(8u << 20);
        u64 copied = 0;
        progress(0, done->size);
        while (copied < done->size) {
            in.read(chunk.data(), std::streamsize(chunk.size()));
            const auto got = in.gcount();
            if (got <= 0) {
                break;
            }
            out.write(chunk.data(), got);
            copied += u64(got);
            progress(copied, done->size);
        }
        out.flush();
        if (copied != done->size || !out) {
            return discard("disk full or write error");
        }
    }
    fs::rename(temp, done->pack, ec);
    if (ec) {
        return discard("the rename failed");
    }
    fs::remove(done->data_path, ec);
    std::string attached_id;
    if (!AttachSeed(done->pack, [](std::span<const u8>) { return true; }, attached_id)) {
        LOG_WARNING(Render, "Shader preparation: {} written but not attached", done->pack.string());
        return false;
    }
    return true;
}

size_t DataBase::AttachPrepared(const std::function<bool(std::span<const u8> profile)>& matches) {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return 0;
    }
    std::vector<std::filesystem::path> packs;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(cache_path, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (IsPreparedPack(it->path())) {
            packs.push_back(it->path());
        }
    }
    std::ranges::sort(packs);
    size_t attached = 0;
    for (const auto& pack : packs) {
        if (std::ranges::any_of(seeds, [&](const auto& s) { return s->file == pack; })) {
            continue;
        }
        std::string id;
        if (AttachSeed(pack, matches, id)) {
            ++attached;
        } else {
            LOG_WARNING(Render, "Shader preparation: {} is not a pack of this cache; left alone",
                        pack.filename().string());
        }
    }
    return attached;
}

BlobPack* DataBase::PackFor(const std::filesystem::path& directory) const {
    if (!opened || !binary_pack) {
        return nullptr;
    }
    return directory.lexically_normal() == (cache_path / "pipeline-binaries").lexically_normal()
               ? binary_pack.get()
               : nullptr;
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
    std::fflush(stdout);
}

void DataBase::FinishPreload() {
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_writer_init_from_reader(&zip_ar, cache_path.string().c_str());
        ar_is_read_only = false;
    }
}

} // namespace Storage
