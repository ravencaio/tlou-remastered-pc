// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// gow3 23 Dec 2026: a whole file mapped read-only, for the cache packs (blob_pack.h,
// prepared_pack.h) and the pipeline store (pipeline_store.h).

#include <cstdint>
#include <filesystem>

namespace Storage {

struct MappedFile {
    MappedFile() = default;
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    /// False when `path` cannot be mapped or is not between `min_size` (exclusive) and `max_size`.
    /// `whole`: most of it is read soon, so ask the system for all of it now.
    bool Map(const std::filesystem::path& path, uint64_t min_size, uint64_t max_size, bool whole);

    /// Brings a part of it into memory and into this process's working set, where the system's
    /// file cache does not push it out while memory is free. Large reads, in the file's order.
    void Bring(uint64_t offset, uint64_t bytes) const;

    const uint8_t* base = nullptr;
    uint64_t size = 0;

private:
#ifdef _WIN32
    void* file = nullptr;
    void* section = nullptr;
#else
    int fd = -1;
#endif
};

/// Physical memory a program can still take without others being swapped out, 0 if unknown.
uint64_t AvailableMemory();

} // namespace Storage
