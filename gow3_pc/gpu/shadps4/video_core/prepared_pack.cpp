// SPDX-License-Identifier: GPL-2.0-or-later
// gow3 23 Dec 2026: see prepared_pack.h.

#include "video_core/prepared_pack.h"

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>
#include <unordered_set>

#include <miniz.h>
#include <xxhash.h>

#include "video_core/mapped_file.h"

namespace Storage {

namespace {

constexpr uint32_t PackMagic = 0x45525047u; // "GPRE"
constexpr uint32_t PackVersion = 1;
constexpr uint64_t MaxEntryBytes = 64ull << 20;
constexpr uint64_t MaxPackBytes = 4ull << 30;

struct Header {
    uint32_t magic;
    uint32_t version;
    uint64_t entry_count;
    uint64_t index_offset;
    uint64_t index_size;
    uint64_t index_hash; ///< names, places and content hashes: the pack's id
};
static_assert(sizeof(Header) == 40);

// Index record: u64 offset, u64 stored bytes, u64 size, u64 hash, u16 name length, name bytes.
constexpr size_t RecordFixed = 4 * sizeof(uint64_t) + sizeof(uint16_t);

constexpr const char* PackName = "prepared.pack";
constexpr const char* TempName = "prepared.pack.tmp";
constexpr const char* LogName = "prepared.log";

} // namespace

struct PreparedPack::Mapping : MappedFile {
    std::unordered_map<std::string, uint32_t> index;
    std::vector<Entry> entries;
    std::unique_ptr<std::atomic<uint8_t>[]> hidden;
    uint64_t id = 0;

    /// The index, checked against the file's bounds and its hash.
    bool Parse() {
        Header header{};
        std::memcpy(&header, base, sizeof(header));
        if (header.magic != PackMagic || header.version != PackVersion ||
            header.index_offset < sizeof(Header) || header.index_offset > size ||
            header.index_size != size - header.index_offset || header.entry_count > (1u << 24)) {
            return false;
        }
        const uint8_t* at = base + header.index_offset;
        const uint8_t* const end = at + header.index_size;
        if (XXH3_64bits(at, header.index_size) != header.index_hash) {
            return false;
        }
        id = header.index_hash;
        entries.reserve(header.entry_count);
        index.reserve(header.entry_count);
        for (uint64_t i = 0; i < header.entry_count; ++i) {
            if (size_t(end - at) < RecordFixed) {
                return false;
            }
            Entry entry;
            uint16_t name_size;
            std::memcpy(&entry, at, sizeof(entry));
            std::memcpy(&name_size, at + sizeof(entry), sizeof(name_size));
            at += RecordFixed;
            if (size_t(end - at) < name_size || entry.offset < sizeof(Header) ||
                entry.offset > header.index_offset ||
                entry.stored > header.index_offset - entry.offset || entry.size > MaxEntryBytes) {
                return false;
            }
            std::string file_name(reinterpret_cast<const char*>(at), name_size);
            at += name_size;
            if (!index.try_emplace(std::move(file_name), uint32_t(entries.size())).second) {
                return false;
            }
            entries.push_back(entry);
        }
        hidden = std::make_unique<std::atomic<uint8_t>[]>(entries.size());
        return at == end;
    }

    /// The entry served under `file_name`, or null.
    const Entry* Find(std::string_view file_name, uint32_t& slot) const {
        const auto it = index.find(std::string{file_name});
        if (it == index.end() || hidden[it->second].load(std::memory_order_relaxed)) {
            return nullptr;
        }
        slot = it->second;
        return &entries[slot];
    }
};

PreparedPack::PreparedPack(std::filesystem::path directory_) : directory{std::move(directory_)} {}

PreparedPack::~PreparedPack() {
    Close();
}

bool PreparedPack::Enabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_PREPARED_PACK");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

std::shared_ptr<PreparedPack::Mapping> PreparedPack::Current() const {
    std::scoped_lock lock{mutex};
    return mapping;
}

void PreparedPack::Open() {
    std::scoped_lock lock{mutex};
    AbandonLocked();
    mapping.reset();
    mapping = Load();
}

std::shared_ptr<PreparedPack::Mapping> PreparedPack::Load() const {
    if (!Enabled()) {
        return nullptr;
    }
    const auto path = directory / PackName;
    std::error_code error;
    std::filesystem::remove(directory / TempName, error); // a preparation that did not end
    if (!std::filesystem::exists(path, error)) {
        return nullptr;
    }
    const auto drop = [&](const char* why) {
        std::printf("Prepared shaders: %s: %s, dropped (the preparation makes it again)\n",
                    PackName, why);
        std::fflush(stdout);
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(directory / LogName, ignored);
    };
    auto map = std::make_shared<Mapping>();
    if (!map->Map(path, sizeof(Header), MaxPackBytes, false) || !map->Parse()) {
        map.reset();
        drop("damaged, or of another version");
        return nullptr;
    }
    // What the sessions after the preparation took over ("<pack id> <file name>" lines).
    {
        std::ifstream log{directory / LogName};
        for (std::string line; std::getline(log, line);) {
            std::istringstream fields{line};
            uint64_t id = 0;
            std::string file_name;
            if (!(fields >> std::hex >> id >> file_name) || id != map->id) {
                continue;
            }
            if (const auto it = map->index.find(file_name); it != map->index.end()) {
                map->hidden[it->second].store(1, std::memory_order_relaxed);
            }
        }
    }
    std::string stranger;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error)) {
        const auto file_name = it->path().filename().string();
        uint32_t slot;
        if (map->Find(file_name, slot)) {
            stranger = file_name;
            break;
        }
    }
    if (!stranger.empty()) {
        map.reset();
        drop(("a build without it wrote " + stranger).c_str());
        return nullptr;
    }
    return map;
}

void PreparedPack::Close() {
    std::scoped_lock lock{mutex};
    AbandonLocked();
    mapping.reset();
}

uint64_t PreparedPack::Id() const {
    const auto map = Current();
    return map ? map->id : 0;
}

std::shared_ptr<const MappedFile> PreparedPack::View() const {
    return Current();
}

bool PreparedPack::Serves(std::string_view file_name) const {
    const auto map = Current();
    uint32_t slot;
    return map && map->Find(file_name, slot);
}

template <typename T>
bool PreparedPack::ReadAs(std::string_view file_name, std::vector<T>& out) {
    out.clear();
    const auto map = Current();
    uint32_t slot{};
    const Entry* const entry = map ? map->Find(file_name, slot) : nullptr;
    if (!entry || entry->size % sizeof(T) != 0) {
        return false;
    }
    out.resize(entry->size / sizeof(T));
    const uint8_t* const stored = map->base + entry->offset;
    bool good = true;
    if (entry->stored == entry->size) {
        std::memcpy(out.data(), stored, entry->size);
    } else {
        mz_ulong size = mz_ulong(entry->size);
        good = mz_uncompress(reinterpret_cast<unsigned char*>(out.data()), &size, stored,
                             mz_ulong(entry->stored)) == MZ_OK &&
               size == entry->size;
    }
    if (!good || XXH3_64bits(out.data(), entry->size) != entry->hash) {
        map->hidden[slot].store(1, std::memory_order_relaxed);
        out.clear();
        std::printf("Prepared shaders: %.*s is damaged in %s: made again when used\n",
                    int(file_name.size()), file_name.data(), PackName);
        std::fflush(stdout);
        return false;
    }
    reads.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool PreparedPack::Read(std::string_view file_name, std::vector<uint8_t>& out) {
    return ReadAs(file_name, out);
}

bool PreparedPack::Read(std::string_view file_name, std::vector<uint32_t>& out) {
    return ReadAs(file_name, out);
}

bool PreparedPack::Same(std::string_view file_name, std::span<const uint8_t> bytes) {
    const auto map = Current();
    uint32_t slot;
    const Entry* const entry = map ? map->Find(file_name, slot) : nullptr;
    return entry && entry->size == bytes.size() &&
           XXH3_64bits(bytes.data(), bytes.size()) == entry->hash;
}

void PreparedPack::ForEach(std::string_view ending,
                           const std::function<bool(const std::string& file_name)>& func) const {
    const auto map = Current();
    if (!map) {
        return;
    }
    for (const auto& [file_name, slot] : map->index) {
        if (file_name.ends_with(ending) && !map->hidden[slot].load(std::memory_order_relaxed) &&
            !func(file_name)) {
            return;
        }
    }
}

std::function<void()> PreparedPack::Hide(std::string_view file_name) {
    const auto map = Current();
    {
        std::scoped_lock lock{mutex};
        if (writer) {
            writer->entries.erase(std::string{file_name});
        }
    }
    uint32_t slot;
    if (!map || !map->Find(file_name, slot) || map->hidden[slot].exchange(1)) {
        return {};
    }
    // While a new pack is written, the one it replaces stays whole on disk: a preparation that
    // does not end leaves the cache as it was.
    if (Writing()) {
        return {};
    }
    char line[32];
    std::snprintf(line, sizeof(line), "%016" PRIx64 " ", map->id);
    return [log = directory / LogName, line = line + std::string{file_name} + "\n"] {
        static std::mutex log_mutex;
        std::scoped_lock lock{log_mutex};
        std::ofstream{log, std::ios::binary | std::ios::app} << line;
    };
}

bool PreparedPack::Begin() {
    if (!Enabled()) {
        return false;
    }
    std::scoped_lock lock{mutex};
    AbandonLocked();
    auto fresh = std::make_unique<Writer>();
    fresh->out.open(directory / TempName, std::ios::binary | std::ios::trunc);
    const Header header{};
    fresh->out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    if (!fresh->out) {
        fresh.reset();
        std::error_code error;
        std::filesystem::remove(directory / TempName, error);
        return false;
    }
    fresh->offset = sizeof(Header);
    writer = std::move(fresh);
    writing = true;
    return true;
}

bool PreparedPack::Add(std::string_view file_name, std::span<const uint8_t> bytes) {
    // Compressed on the calling thread (the preparation has one per core).
    mz_ulong stored = mz_compressBound(mz_ulong(bytes.size()));
    std::vector<uint8_t> packed(stored);
    std::span<const uint8_t> data = bytes;
    if (mz_compress2(packed.data(), &stored, bytes.data(), mz_ulong(bytes.size()),
                     MZ_BEST_SPEED) == MZ_OK &&
        stored < bytes.size()) {
        data = {packed.data(), stored};
    }
    const uint64_t hash = XXH3_64bits(bytes.data(), bytes.size());
    std::scoped_lock lock{mutex};
    if (!writer) {
        return false;
    }
    writer->out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    writer->entries.insert_or_assign(std::string{file_name},
                                     Entry{writer->offset, data.size(), bytes.size(), hash});
    writer->offset += data.size();
    writer->raw_bytes += bytes.size();
    return true;
}

PreparedPack::WriteResult PreparedPack::Finish() {
    WriteResult result;
    // Held to the end: a reader waits for the new pack instead of finding none.
    std::scoped_lock lock{mutex};
    if (!writer) {
        return result;
    }
    auto old = std::move(mapping);
    auto& out = writer->out;
    if (old) {
        for (const auto& [file_name, slot] : old->index) {
            const Entry& entry = old->entries[slot];
            if (old->hidden[slot].load(std::memory_order_relaxed) ||
                writer->entries.contains(file_name)) {
                continue;
            }
            out.write(reinterpret_cast<const char*>(old->base + entry.offset),
                      std::streamsize(entry.stored));
            writer->entries.emplace(file_name,
                                    Entry{writer->offset, entry.stored, entry.size, entry.hash});
            writer->offset += entry.stored;
            ++result.kept;
        }
    }
    std::vector<uint8_t> index;
    for (const auto& [file_name, entry] : writer->entries) {
        const auto name_size = uint16_t(file_name.size());
        const size_t at = index.size();
        index.resize(at + RecordFixed + name_size);
        std::memcpy(index.data() + at, &entry, sizeof(entry));
        std::memcpy(index.data() + at + sizeof(entry), &name_size, sizeof(name_size));
        std::memcpy(index.data() + at + RecordFixed, file_name.data(), name_size);
    }
    const Header header{.magic = PackMagic,
                        .version = PackVersion,
                        .entry_count = writer->entries.size(),
                        .index_offset = writer->offset,
                        .index_size = index.size(),
                        .index_hash = XXH3_64bits(index.data(), index.size())};
    out.write(reinterpret_cast<const char*>(index.data()), std::streamsize(index.size()));
    out.seekp(0);
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    out.close();
    const bool complete = bool(out) && header.index_offset + header.index_size <= MaxPackBytes;
    result.files = writer->entries.size();
    result.raw_bytes = writer->raw_bytes;
    result.bytes = header.index_offset + header.index_size;
    std::error_code error;
    if (complete) {
        // A mapped file cannot be replaced on Windows: the last reader of the old pack ends first,
        // and an antivirus may still hold the new one.
        for (int wait = 0; old.use_count() > 1 && wait < 1000; ++wait) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        old.reset();
        for (int attempt = 0; attempt < 100; ++attempt) {
            std::filesystem::rename(directory / TempName, directory / PackName, error);
            if (!error) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        result.written = !error;
    }
    if (result.written) {
        writer.reset();
        writing = false;
        std::filesystem::remove(directory / LogName, error); // its lines name the old pack
    } else {
        AbandonLocked();
    }
    old.reset();
    mapping = Load();
    result.written = result.written && mapping && mapping->id == header.index_hash;
    return result;
}

void PreparedPack::AbandonLocked() {
    writing = false;
    if (!writer) {
        return;
    }
    writer.reset();
    std::error_code error;
    std::filesystem::remove(directory / TempName, error);
}

} // namespace Storage
