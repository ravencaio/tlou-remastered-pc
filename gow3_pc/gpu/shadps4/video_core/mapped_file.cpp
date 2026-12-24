// SPDX-License-Identifier: GPL-2.0-or-later
// gow3 23 Dec 2026: see mapped_file.h (the mapping of blob_pack.cpp, 13 Nov 2026).

#include "video_core/mapped_file.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Storage {

namespace {
/// Large reads of a mapped range (a hint, failures are harmless).
void Prefetch(const uint8_t* at, uint64_t bytes) {
#ifdef _WIN32
    using PrefetchFn = BOOL(WINAPI*)(HANDLE, ULONG_PTR, PWIN32_MEMORY_RANGE_ENTRY, ULONG);
    // Windows 8 and later.
    static const auto prefetch = reinterpret_cast<PrefetchFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "PrefetchVirtualMemory")));
    if (prefetch) {
        WIN32_MEMORY_RANGE_ENTRY range{const_cast<uint8_t*>(at), size_t(bytes)};
        prefetch(GetCurrentProcess(), 1, &range, 0);
    }
#else
    madvise(const_cast<uint8_t*>(at), bytes, MADV_WILLNEED);
#endif
}
} // namespace

MappedFile::~MappedFile() {
#ifdef _WIN32
    if (base) {
        UnmapViewOfFile(base);
    }
    if (section) {
        CloseHandle(section);
    }
    if (file) {
        CloseHandle(file);
    }
#else
    if (base) {
        munmap(const_cast<uint8_t*>(base), size);
    }
    if (fd >= 0) {
        close(fd);
    }
#endif
}

bool MappedFile::Map(const std::filesystem::path& path, uint64_t min_size, uint64_t max_size,
                     bool whole) {
#ifdef _WIN32
    // Shared for writing: the pipeline store grows while it is mapped.
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    file = handle;
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length) || length.QuadPart <= LONGLONG(min_size) ||
        uint64_t(length.QuadPart) > max_size) {
        return false;
    }
    size = uint64_t(length.QuadPart);
    section = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!section) {
        return false;
    }
    base = static_cast<const uint8_t*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0));
    if (!base) {
        return false;
    }
    if (whole) {
        Prefetch(base, size);
    }
    return true;
#else
    fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size <= off_t(min_size) || uint64_t(st.st_size) > max_size) {
        return false;
    }
    const auto length = uint64_t(st.st_size);
    void* view = mmap(nullptr, length, PROT_READ, MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED) {
        return false;
    }
    size = length;
    base = static_cast<const uint8_t*>(view);
    if (whole) {
        Prefetch(base, size);
    }
    return true;
#endif
}

void MappedFile::Bring(uint64_t offset, uint64_t bytes) const {
    constexpr uint64_t PageBytes = 4096;
    offset &= ~(PageBytes - 1);
    if (!base || offset >= size) {
        return;
    }
    bytes = std::min(bytes, size - offset);
    Prefetch(base + offset, bytes);
    for (uint64_t at = 0; at < bytes; at += PageBytes) {
        static_cast<void>(*static_cast<const volatile uint8_t*>(base + offset + at));
    }
}

uint64_t AvailableMemory() {
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    return GlobalMemoryStatusEx(&status) ? status.ullAvailPhys : 0;
#else
    std::ifstream info{"/proc/meminfo"};
    for (std::string line; std::getline(info, line);) {
        unsigned long long kib = 0;
        if (std::sscanf(line.c_str(), "MemAvailable: %llu kB", &kib) == 1) {
            return uint64_t(kib) * 1024;
        }
    }
    return 0;
#endif
}

} // namespace Storage
