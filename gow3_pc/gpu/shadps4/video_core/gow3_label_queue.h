// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <deque>

#include "common/types.h"

namespace VideoCore {

/// gow3 23 Dec 2026: fence labels that are still to be written, in order: added at the back,
/// written from the front. A GPU wait looks for the newest write over the 4 bytes it reads; there
/// are ~1,500 a frame in The Last of Us (one per skinned mesh) and most waits find none. Reading
/// a list through for each wait was 4% of the GPU command thread, and an unordered_map of the
/// labels 3% of the draw recording thread. The writes whose label hashes to the same bucket are
/// chained instead, newest first.
class LabelQueue {
public:
    struct Entry {
        VAddr address;
        u64 value;
        u64 at; ///< the caller's: when it is written
        u32 bytes;
        std::array<u64, 2> older{}; ///< the next in the chains of its first and last 8 bytes
    };

    /// A write of up to 8 bytes.
    void Add(VAddr address, u64 value, u32 bytes, u64 at) {
        bytes = std::clamp(bytes, 1u, 8u);
        const u64 number = ++newest;
        Entry& entry = entries.emplace_back(Entry{address, value, at, bytes});
        const u32 first = Bucket(address);
        const u32 last = Bucket(address + bytes - 1);
        entry.older[0] = heads[first];
        heads[first] = number;
        if (last != first) {
            entry.older[1] = heads[last];
            heads[last] = number;
        }
    }

    /// The newest write over the 4 bytes at `address`, or null.
    [[nodiscard]] const Entry* Find(VAddr address) const {
        const u64 oldest = newest - entries.size() + 1;
        const u32 bucket = Bucket(address);
        // (Numbers only fall along a chain; what was written already ends it.)
        for (u64 number = heads[bucket]; number >= oldest;) {
            const Entry& entry = entries[number - oldest];
            if (address >= entry.address && address + sizeof(u32) <= entry.address + entry.bytes) {
                return &entry;
            }
            number = entry.older[Bucket(entry.address) == bucket ? 0 : 1];
        }
        return nullptr;
    }

    [[nodiscard]] bool Empty() const {
        return entries.empty();
    }
    [[nodiscard]] const Entry& Front() const {
        return entries.front();
    }
    void PopFront() {
        entries.pop_front();
    }

private:
    static u32 Bucket(VAddr address) {
        return static_cast<u32>(((address >> 3) * 0x9E3779B97F4A7C15ull) >> 53);
    }

    std::deque<Entry> entries;
    u64 newest = 0; ///< the number of the last one added (the first is 1)
    std::array<u64, 2048> heads{};
};

} // namespace VideoCore
