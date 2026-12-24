// SPDX-License-Identifier: GPL-2.0-or-later
// gow3 24 Dec 2026: see pipeline_store.h.

#include "video_core/pipeline_store.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <optional>

#include <xxhash.h>

#ifdef _WIN32
#include <io.h>
#include <share.h>
#else
#include <sys/file.h>
#include <unistd.h>
#endif

namespace Storage {

namespace {

constexpr uint32_t PackMagic = 0x504C5047u;  // "GPLP"
constexpr uint32_t IndexMagic = 0x494C5047u; // "GPLI"
constexpr uint32_t Version = 1;
constexpr uint64_t MaxPackBytes = 8ull << 30;
constexpr uint32_t MaxEntryBytes = 64u << 20;
constexpr size_t MaxNameBytes = 1024;

struct Header {
    uint32_t magic;
    uint32_t version;
    uint64_t driver;
};
static_assert(sizeof(Header) == 16);

// Index record: this, the name, then the low half of the XXH3 of both.
struct Record {
    uint64_t offset;
    uint64_t hash; ///< XXH3 of the file's bytes
    uint32_t size;
    uint32_t name_size;
};
static_assert(sizeof(Record) == 24);

/// Opened to append. Only one process has it at a time.
std::FILE* OpenAppend(const std::filesystem::path& path) {
#ifdef _WIN32
    return _wfsopen(path.c_str(), L"ab", _SH_DENYWR);
#else
    std::FILE* file = std::fopen(path.c_str(), "ab");
    if (file && flock(fileno(file), LOCK_EX | LOCK_NB) != 0) {
        std::fclose(file);
        return nullptr;
    }
    return file;
#endif
}

std::FILE* OpenRead(const std::filesystem::path& path) {
#ifdef _WIN32
    return _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

bool SeekTo(std::FILE* file, uint64_t offset) {
#ifdef _WIN32
    return _fseeki64(file, int64_t(offset), SEEK_SET) == 0;
#else
    return fseeko(file, off_t(offset), SEEK_SET) == 0;
#endif
}

/// Cuts a file opened to append.
bool CutTo(std::FILE* file, uint64_t size) {
    std::fflush(file);
#ifdef _WIN32
    return _chsize_s(_fileno(file), int64_t(size)) == 0;
#else
    return ftruncate(fileno(file), off_t(size)) == 0;
#endif
}

bool ToDisk(std::FILE* file) {
    if (std::fflush(file) != 0) {
        return false;
    }
#ifdef _WIN32
    return _commit(_fileno(file)) == 0;
#else
    return fsync(fileno(file)) == 0;
#endif
}

uint64_t SizeOf(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    return error ? 0 : uint64_t(size);
}

bool HasHeader(const std::filesystem::path& path, uint32_t magic, uint64_t driver) {
    std::FILE* file = OpenRead(path);
    Header header{};
    const bool read = file && std::fread(&header, sizeof(header), 1, file) == 1;
    if (file) {
        std::fclose(file);
    }
    return read && header.magic == magic && header.version == Version && header.driver == driver;
}

std::string Hex(uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
    return text;
}

} // namespace

PipelineStore::PipelineStore(std::filesystem::path directory_, uint64_t driver_)
    : directory{std::move(directory_)},
      pack_path{directory / ("compiled-" + Hex(driver_) + ".pack")},
      index_path{directory / ("compiled-" + Hex(driver_) + ".index")}, driver{driver_} {}

PipelineStore::~PipelineStore() = default;

bool PipelineStore::Enabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_PIPELINE_STORE");
        return !(env && env[0] == '0' && !env[1]);
    }();
    return enabled;
}

bool PipelineStore::Open() {
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    pack_file.reset(OpenAppend(pack_path));
    index_file.reset(pack_file ? OpenAppend(index_path) : nullptr);
    const bool writer = pack_file && index_file;
    if (!writer) {
        pack_file.reset();
        index_file.reset();
    }
    const bool usable = HasHeader(pack_path, PackMagic, driver) &&
                        HasHeader(index_path, IndexMagic, driver) && ReadIndex();
    if (!usable) {
        if (!writer) {
            return false;
        }
        // New, or not a store: both files start over.
        entries.clear();
        const Header pack{PackMagic, Version, driver}, index{IndexMagic, Version, driver};
        if (!CutTo(pack_file.get(), 0) || !CutTo(index_file.get(), 0) ||
            std::fwrite(&pack, sizeof(pack), 1, pack_file.get()) != 1 ||
            std::fwrite(&index, sizeof(index), 1, index_file.get()) != 1 ||
            std::fflush(pack_file.get()) != 0 || std::fflush(index_file.get()) != 0) {
            pack_file.reset();
            index_file.reset();
            return false;
        }
        RemoveOldStores();
    }
    size = SizeOf(pack_path);
    Remap();
    return true;
}

/// False when the index is not one of this pack. Entries of a game that was killed while it wrote
/// them are dropped, with whatever follows them.
bool PipelineStore::ReadIndex() {
    const uint64_t pack_size = SizeOf(pack_path);
    std::vector<uint8_t> bytes(SizeOf(index_path));
    {
        const File file{OpenRead(index_path)};
        if (!file || bytes.size() < sizeof(Header) ||
            std::fread(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()) {
            return false;
        }
    }
    size_t at = sizeof(Header);
    while (bytes.size() - at >= sizeof(Record)) {
        Record record;
        std::memcpy(&record, bytes.data() + at, sizeof(record));
        uint32_t check;
        if (record.name_size == 0 || record.name_size > MaxNameBytes ||
            bytes.size() - at - sizeof(record) < record.name_size + sizeof(check)) {
            break;
        }
        const size_t record_size = sizeof(record) + record.name_size;
        std::memcpy(&check, bytes.data() + at + record_size, sizeof(check));
        if (check != uint32_t(XXH3_64bits(bytes.data() + at, record_size)) ||
            record.offset < sizeof(Header) || record.offset > pack_size ||
            record.size > pack_size - record.offset) {
            break;
        }
        entries.insert_or_assign(
            std::string{reinterpret_cast<const char*>(bytes.data() + at + sizeof(record)),
                        record.name_size},
            Entry{record.offset, record.hash, record.size});
        at += record_size + sizeof(check);
    }
    if (at != bytes.size() && index_file && !CutTo(index_file.get(), at)) {
        // Records added after a broken one would never be read.
        pack_file.reset();
        index_file.reset();
    }
    return true;
}

/// The stores of other drivers, but for the one written last (a driver put back finds it).
void PipelineStore::RemoveOldStores() const {
    std::error_code error;
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> others;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error)) {
        const auto name = it->path().filename().string();
        if (name.starts_with("compiled-") && name.ends_with(".pack") &&
            it->path() != pack_path) {
            std::error_code time_error;
            others.emplace_back(it->last_write_time(time_error), it->path());
        }
    }
    std::ranges::sort(others, std::ranges::greater{});
    for (size_t i = 1; i < others.size(); ++i) {
        auto path = others[i].second;
        std::filesystem::remove(path, error);
        std::filesystem::remove(path.replace_extension(".index"), error);
    }
}

void PipelineStore::Remap() {
    auto fresh = std::make_shared<MappedFile>();
    const bool mapped = fresh->Map(pack_path, sizeof(Header), MaxPackBytes, false);
    std::unique_lock lock{mutex};
    view = mapped ? std::move(fresh) : nullptr;
}

std::shared_ptr<const MappedFile> PipelineStore::View() const {
    std::shared_lock lock{mutex};
    return view;
}

size_t PipelineStore::Count() const {
    std::shared_lock lock{mutex};
    return entries.size();
}

bool PipelineStore::Has(std::string_view file_name) const {
    std::shared_lock lock{mutex};
    return entries.contains(std::string{file_name});
}

bool PipelineStore::Read(std::string_view file_name, std::vector<uint8_t>& out) {
    out.clear();
    const std::string name{file_name};
    Entry entry;
    std::shared_ptr<const MappedFile> map;
    {
        std::shared_lock lock{mutex};
        const auto it = entries.find(name);
        if (it == entries.end()) {
            return false;
        }
        entry = it->second;
        map = view;
    }
    out.resize(entry.size);
    bool good = true;
    if (map && entry.offset + entry.size <= map->size) {
        std::memcpy(out.data(), map->base + entry.offset, entry.size);
    } else {
        std::scoped_lock lock{tail_mutex};
        if (!tail_file) {
            tail_file.reset(OpenRead(pack_path));
        }
        good = tail_file && SeekTo(tail_file.get(), entry.offset) &&
               std::fread(out.data(), 1, entry.size, tail_file.get()) == entry.size;
    }
    if (!good || XXH3_64bits(out.data(), out.size()) != entry.hash) {
        out.clear();
        std::unique_lock lock{mutex};
        if (const auto it = entries.find(name);
            it != entries.end() && it->second.offset == entry.offset) {
            entries.erase(it);
        }
        return false;
    }
    reads.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool PipelineStore::Add(std::string_view file_name, std::span<const uint8_t> bytes) {
    if (file_name.empty() || file_name.size() > MaxNameBytes || bytes.empty() ||
        bytes.size() > MaxEntryBytes) {
        return false;
    }
    Record record{0, XXH3_64bits(bytes.data(), bytes.size()), uint32_t(bytes.size()),
                  uint32_t(file_name.size())};
    std::vector<uint8_t> line(sizeof(record) + file_name.size() + sizeof(uint32_t));
    std::memcpy(line.data() + sizeof(record), file_name.data(), file_name.size());
    std::scoped_lock write_lock{write_mutex};
    if (!pack_file || !index_file) {
        return false;
    }
    record.offset = size.load(std::memory_order_relaxed);
    if (record.offset + bytes.size() > MaxPackBytes) {
        return false;
    }
    std::memcpy(line.data(), &record, sizeof(record));
    const size_t checked = sizeof(record) + file_name.size();
    const uint32_t check = uint32_t(XXH3_64bits(line.data(), checked));
    std::memcpy(line.data() + checked, &check, sizeof(check));
    // The bytes before the record that names them.
    if (std::fwrite(bytes.data(), 1, bytes.size(), pack_file.get()) != bytes.size() ||
        std::fflush(pack_file.get()) != 0 ||
        std::fwrite(line.data(), 1, line.size(), index_file.get()) != line.size() ||
        std::fflush(index_file.get()) != 0) {
        // A full disk: the rest of the session writes files, which fail the same way.
        pack_file.reset();
        index_file.reset();
        return false;
    }
    size.store(record.offset + bytes.size(), std::memory_order_relaxed);
    added.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock{mutex};
    entries.insert_or_assign(std::string{file_name},
                             Entry{record.offset, record.hash, record.size});
    return true;
}

bool PipelineStore::Flush() {
    std::scoped_lock lock{write_mutex};
    return pack_file && index_file && ToDisk(pack_file.get()) && ToDisk(index_file.get());
}

} // namespace Storage
