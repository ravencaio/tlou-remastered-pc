// The one file of the driver's compiled pipelines (video_core/pipeline_store.h).
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>
#include "video_core/pipeline_store.h"

namespace fs = std::filesystem;
using Storage::PipelineStore;

namespace {

std::vector<uint8_t> Content(int i, int turn = 0) {
    std::vector<uint8_t> bytes;
    unsigned state = unsigned(i + 7919 * turn) * 2654435761u + 1;
    for (int n = 0; n < 1000 + 37 * i; ++n) {
        state = state * 1664525u + 1013904223u;
        bytes.push_back(uint8_t(state >> 24));
    }
    return bytes;
}

std::string Name(int i) {
    return "p" + std::to_string(i) + ".bin";
}

bool Is(PipelineStore& store, int i, int turn = 0) {
    std::vector<uint8_t> bytes;
    return store.Read(Name(i), bytes) && bytes == Content(i, turn);
}

bool None(PipelineStore& store, int i) {
    std::vector<uint8_t> bytes{1};
    return !store.Read(Name(i), bytes) && bytes.empty();
}

void FillFrom(PipelineStore& store, int first, int last) {
    std::atomic<int> next{first};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = next++; i < last; i = next++) {
                assert(store.Add(Name(i), Content(i)));
                assert(Is(store, i));
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
}

size_t Stores(const fs::path& dir) {
    size_t count = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        count += entry.path().extension() == ".pack";
    }
    return count;
}

} // namespace

int main() {
    const auto dir = fs::temp_directory_path() / "gow3-pipeline-store-test";
    fs::remove_all(dir);
    const auto pack = dir / "compiled-00000000000000ab.pack";
    const auto index = dir / "compiled-00000000000000ab.index";
    { // a new store: added from four threads, read back mapped and not
        PipelineStore store{dir, 0xab};
        assert(store.Open() && store.Count() == 0 && None(store, 0));
        FillFrom(store, 0, 300);
        assert(store.Count() == 300 && store.Added() == 300 && store.Flush());
        store.Remap();
        assert(store.View() && store.View()->size == store.Bytes());
        store.View()->Bring(0, 1ull << 30);
        store.View()->Bring(store.Bytes(), 10);
        for (int i = 0; i < 300; ++i) {
            assert(Is(store, i));
        }
        assert(store.Add(Name(5), Content(5, 1)) && Is(store, 5, 1)); // the last one counts
        assert(!store.Add("", Content(1)) && !store.Add("x", {}));
        // Another game reads it and leaves the writing to the first.
        PipelineStore second{dir, 0xab};
        assert(second.Open() && second.Count() == 300 && Is(second, 5, 1));
        assert(!second.Add(Name(900), Content(900)));
        assert(store.Add(Name(300), Content(300)));
    }
    { // the next start
        PipelineStore store{dir, 0xab};
        assert(store.Open() && store.Count() == 301 && Is(store, 5, 1) && Is(store, 300));
        assert(store.Has(Name(7)) && !store.Has(Name(301)));
    }
    { // killed while a record was written: the rest is served, and later ones are kept
        fs::resize_file(index, fs::file_size(index) - 3);
        {
            PipelineStore store{dir, 0xab};
            assert(store.Open() && store.Count() == 300 && None(store, 300) && Is(store, 299));
            assert(store.Add(Name(300), Content(300)) && store.Add(Name(301), Content(301)));
        }
        PipelineStore store{dir, 0xab};
        assert(store.Open() && store.Count() == 302 && Is(store, 300) && Is(store, 301));
    }
    { // damaged bytes are not served, and can be added again
        std::fstream file(pack, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(20);
        file.put('!').put('?').put('!');
        file.close();
        PipelineStore store{dir, 0xab};
        assert(store.Open());
        int lost = -1;
        for (int i = 0; i < 302; ++i) {
            if (!Is(store, i, i == 5)) {
                assert(lost < 0 && !store.Has(Name(i)));
                lost = i;
            }
        }
        assert(lost >= 0 && store.Add(Name(lost), Content(lost)) && Is(store, lost));
    }
    { // a pack cut short (the disk lost what came last)
        fs::resize_file(pack, fs::file_size(pack) / 2);
        PipelineStore store{dir, 0xab};
        assert(store.Open() && store.Count() > 50 && store.Count() < 302);
        assert(store.Add(Name(500), Content(500)) && Is(store, 500));
    }
    { // another driver: a store of its own; the one used last beside it stays
        PipelineStore other{dir, 0xcd};
        assert(other.Open() && other.Count() == 0 && Stores(dir) == 2);
    }
    {
        PipelineStore third{dir, 0xef};
        assert(third.Open() && Stores(dir) == 2);
        assert(!fs::exists(pack) && !fs::exists(index));
    }
    { // not a store: it starts over
        std::ofstream{dir / "compiled-00000000000000ef.pack", std::ios::binary} << "short";
        PipelineStore store{dir, 0xef};
        assert(store.Open() && store.Count() == 0 && store.Add(Name(1), Content(1)));
    }
    assert(Storage::AvailableMemory() > 0);
    fs::remove_all(dir);
    std::puts("pipeline store: ok");
}
