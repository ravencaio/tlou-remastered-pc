// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// gow3 23 Dec 2026: the shader preparation's output in one file. The preparation
// (PipelineCache::PrepareShaders) stored one small file per shader description, SPIR-V and
// pipeline key: ~103,000 for the whole-game list, 273 s of the 337 s it took on an SSD. They go
// into <cache>/prepared.pack instead, each compressed, and the cache reads them from it as if
// they were files (DataBase, cache_storage.cpp).
//
// The pack is written once, whole (a temporary file renamed into place), and never changed. What
// a session saves or removes later is a loose file as before, and wins over the pack: the names
// it takes over are listed in prepared.log, so the pack's copies stay hidden in later sessions. A
// loose file with a pack entry's name that is not in that list was written by a build that does
// not know the pack; its numbering of a shader's variants may be another one, so the pack is
// dropped and the preparation runs again.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "video_core/mapped_file.h"

namespace Storage {

class PreparedPack {
public:
    struct WriteResult {
        bool written = false;
        size_t files = 0;       ///< entries of the new pack
        size_t kept = 0;        ///< of those, copied from the pack it replaces
        uint64_t raw_bytes = 0; ///< before compression, without the kept ones
        uint64_t bytes = 0;     ///< the file
    };

    explicit PreparedPack(std::filesystem::path directory);
    ~PreparedPack();
    PreparedPack(const PreparedPack&) = delete;
    PreparedPack& operator=(const PreparedPack&) = delete;

    /// GOW3_PREPARED_PACK=0: the preparation writes loose files, a pack is not read.
    static bool Enabled();

    /// Opens the directory's pack, if it has a usable one. Call while no write is queued.
    void Open();
    /// Unmaps it and drops one being written (the directory is cleared or moved).
    void Close();
    /// Names this pack's content, 0 without one: what the preparation's stamp refers to.
    uint64_t Id() const;
    /// The mapped file, null without one. Held only for short: Finish waits for it.
    std::shared_ptr<const MappedFile> View() const;

    /// Whether the pack's copy of a cache file is the one to read. Thread-safe, as all below.
    bool Serves(std::string_view file_name) const;
    /// False (and no longer served) when the copy is damaged.
    bool Read(std::string_view file_name, std::vector<uint8_t>& out);
    bool Read(std::string_view file_name, std::vector<uint32_t>& out);
    /// Whether it serves exactly these bytes (a save that changes nothing).
    bool Same(std::string_view file_name, std::span<const uint8_t> bytes);
    /// The names it serves that end in `ending`; `func` returns false to stop, and does not call
    /// the pack (Finish waits for the walk to end).
    void ForEach(std::string_view ending,
                 const std::function<bool(const std::string& file_name)>& func) const;

    /// The copy is not served any more: a loose file takes over, or the blob was removed. Returns
    /// what must be done before that write or removal reaches the disk (null: nothing).
    std::function<void()> Hide(std::string_view file_name);

    /// Starts a new pack. False (the caller writes loose files) when it cannot be created.
    bool Begin();
    bool Writing() const {
        return writing.load(std::memory_order_relaxed);
    }
    /// False when no pack is being written (any more): the caller writes a loose file.
    bool Add(std::string_view file_name, std::span<const uint8_t> bytes);
    /// Completes the new pack with what the old one still serves and puts it in its place.
    WriteResult Finish();

    /// Reads served since the start (for the log).
    uint64_t Reads() const {
        return reads.load(std::memory_order_relaxed);
    }

private:
    struct Mapping;
    struct Entry {
        uint64_t offset;
        uint64_t stored; ///< bytes in the pack; the same as `size`: not compressed
        uint64_t size;
        uint64_t hash; ///< of the uncompressed bytes
    };
    struct Writer {
        std::ofstream out;
        std::unordered_map<std::string, Entry> entries;
        uint64_t offset = 0;
        uint64_t raw_bytes = 0;
    };
    std::shared_ptr<Mapping> Current() const;
    std::shared_ptr<Mapping> Load() const;
    template <typename T>
    bool ReadAs(std::string_view file_name, std::vector<T>& out);
    void AbandonLocked();

    std::filesystem::path directory;
    mutable std::mutex mutex; ///< `mapping` (the pointer) and `writer`
    std::shared_ptr<Mapping> mapping;
    std::unique_ptr<Writer> writer;
    std::atomic<bool> writing{false};
    std::atomic<uint64_t> reads{0};
};

} // namespace Storage
