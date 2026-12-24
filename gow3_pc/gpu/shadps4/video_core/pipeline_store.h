// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// gow3 24 Dec 2026: the driver's compiled pipelines (vk_pipeline_serialization.cpp, VK_KHR_pipeline_
// binary) in one file. The shader preparation compiles ~31,000 of them (433 MiB), and as one file
// each they came late in play on a hard disk: opening one that Windows had not in memory took
// 21 ms (56 ms with the game reading too), and a new area of The Last of Us Remastered needs ~500
// at once, so its objects appeared over ~35 seconds with every pipeline compiled before.
//
// <directory>/compiled-<driver>.pack holds the files' bytes one after another, and
// compiled-<driver>.index one record for each; both only grow, so a game that is killed loses
// nothing that was added (a record cut in half is dropped at the next start). A file added again
// is served from its last record. `driver` names the driver the pipelines are for: another driver
// gets a store of its own, and only the one used last beside this one is kept.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "video_core/mapped_file.h"

namespace Storage {

class PipelineStore {
public:
    PipelineStore(std::filesystem::path directory, uint64_t driver);
    ~PipelineStore();
    PipelineStore(const PipelineStore&) = delete;
    PipelineStore& operator=(const PipelineStore&) = delete;

    /// GOW3_PIPELINE_STORE=0: one file per pipeline.
    static bool Enabled();

    /// False when the store can be neither made nor read. A second game on the same cache only
    /// reads it (Add returns false). Call once, before the functions below, which are thread-safe.
    bool Open();

    bool Has(std::string_view file_name) const;
    /// False without it, or when its bytes are damaged (then it is not served again).
    bool Read(std::string_view file_name, std::vector<uint8_t>& out);
    /// False: the caller writes a file.
    bool Add(std::string_view file_name, std::span<const uint8_t> bytes);
    /// What was added is on the disk, not only with the system.
    bool Flush();
    /// Maps the file again, with what was added since the last time.
    void Remap();
    /// The mapped part, null without one.
    std::shared_ptr<const MappedFile> View() const;

    size_t Count() const;
    uint64_t Bytes() const {
        return size.load(std::memory_order_relaxed);
    }
    uint64_t Reads() const {
        return reads.load(std::memory_order_relaxed);
    }
    uint64_t Added() const {
        return added.load(std::memory_order_relaxed);
    }

private:
    struct Entry {
        uint64_t offset;
        uint64_t hash;
        uint32_t size;
    };
    struct FileCloser {
        void operator()(std::FILE* file) const {
            std::fclose(file);
        }
    };
    using File = std::unique_ptr<std::FILE, FileCloser>;

    bool ReadIndex();
    void RemoveOldStores() const;

    std::filesystem::path directory, pack_path, index_path;
    uint64_t driver;

    mutable std::shared_mutex mutex; ///< entries, view
    std::unordered_map<std::string, Entry> entries;
    std::shared_ptr<const MappedFile> view;

    std::mutex write_mutex; ///< pack_file, index_file: this session appends
    File pack_file, index_file;
    std::mutex tail_mutex; ///< tail_file: reads what was added after the mapping
    File tail_file;

    std::atomic<uint64_t> size{0}, reads{0}, added{0};
};

} // namespace Storage
