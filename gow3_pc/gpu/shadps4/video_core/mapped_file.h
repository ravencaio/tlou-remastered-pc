// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// gow3 23 Dec 2026: a whole file mapped read-only, for the cache packs (blob_pack.h,
// prepared_pack.h).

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

} // namespace Storage
