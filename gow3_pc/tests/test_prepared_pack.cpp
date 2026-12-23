// The shader preparation's pack (video_core/prepared_pack.h).
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "video_core/prepared_pack.h"

namespace fs = std::filesystem;
using Storage::PreparedPack;

namespace {

void Write(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

std::span<const uint8_t> Span(const std::string& text) {
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// Compressible for even numbers, random for odd ones; whole words.
std::string Content(int i) {
    std::string text;
    unsigned state = unsigned(i) * 2654435761u + 1;
    for (int n = 0; n < 4000 + 4 * i; ++n) {
        state = state * 1664525u + 1013904223u;
        text.push_back(i % 2 ? char(state >> 24) : char('a' + (n / 50) % 7));
    }
    return text;
}

std::string Get(PreparedPack& pack, const std::string& name) {
    std::vector<uint8_t> data;
    if (!pack.Read(name, data)) {
        assert(data.empty());
        return "(none)";
    }
    return {data.begin(), data.end()};
}

std::set<std::string> Names(const PreparedPack& pack, std::string_view ending) {
    std::set<std::string> names;
    pack.ForEach(ending, [&](const std::string& name) {
        assert(names.insert(name).second);
        return true;
    });
    return names;
}

void FillFrom(PreparedPack& pack, int first, int last) {
    std::atomic<int> next{first};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i; (i = next++) < last;) {
                pack.Add("s" + std::to_string(i) + ".spv", Span(Content(i)));
                pack.Add("s" + std::to_string(i) + ".meta", Span("meta-" + std::to_string(i)));
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
}

} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / ("prepared-pack-test-" + std::to_string(std::rand()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    uint64_t first_id = 0;
    { // no pack: nothing served, nothing hidden; then one is written by several threads
        PreparedPack pack{dir};
        pack.Open();
        assert(pack.Id() == 0 && !pack.Serves("s1.spv") && !pack.Hide("s1.spv") && !pack.Writing());
        assert(!pack.Finish().written && !pack.Add("s1.spv", Span("x")));
        assert(pack.Begin() && pack.Writing());
        FillFrom(pack, 0, 200);
        assert(!pack.Serves("s1.spv")); // not before the end
        pack.Add("gone.key", Span("x"));
        assert(!pack.Hide("gone.key")); // removed while the pack is written: not in it
        const auto result = pack.Finish();
        assert(result.written && result.files == 400 && result.kept == 0 && !pack.Writing());
        assert(result.bytes == fs::file_size(dir / "prepared.pack") && result.bytes < result.raw_bytes);
        assert(!fs::exists(dir / "prepared.pack.tmp"));
        first_id = pack.Id();
        assert(first_id != 0 && !pack.Serves("gone.key"));
        for (int i = 0; i < 200; ++i) {
            assert(Get(pack, "s" + std::to_string(i) + ".spv") == Content(i));
        }
        assert(pack.Reads() == 200);
    }
    { // the next session: the same pack; what it saves or removes hides the pack's copy
        PreparedPack pack{dir};
        pack.Open();
        assert(pack.Id() == first_id && Names(pack, ".meta").size() == 200);
        std::vector<uint32_t> words;
        assert(pack.Read("s3.spv", words) && words.size() * 4 == Content(3).size());
        assert(!pack.Read("s7.meta", words)); // 6 bytes: not whole words
        assert(pack.Serves("s7.meta"));
        assert(pack.Same("s7.meta", Span("meta-7")) && !pack.Same("s7.meta", Span("meta-8")));
        auto before = pack.Hide("s5.spv");
        assert(before && !pack.Serves("s5.spv") && !pack.Hide("s5.spv"));
        before();
        Write(dir / "s5.spv", "rewritten"); // saved: a loose file now
        pack.Hide("s6.meta")();             // removed
    }
    {
        PreparedPack pack{dir};
        pack.Open();
        assert(pack.Id() == first_id && !pack.Serves("s5.spv") && !pack.Serves("s6.meta"));
        assert(pack.Serves("s6.spv") && Names(pack, ".meta").size() == 199);
    }
    { // a preparation that does not end leaves the pack as it was, removals included
        PreparedPack pack{dir};
        pack.Open();
        assert(pack.Begin());
        FillFrom(pack, 300, 310);
        assert(!pack.Hide("s8.spv")); // nothing to log
    }
    {
        PreparedPack pack{dir};
        Write(dir / "prepared.pack.tmp", "a crash left this");
        pack.Open();
        assert(!fs::exists(dir / "prepared.pack.tmp"));
        assert(pack.Id() == first_id && pack.Serves("s8.spv") && !pack.Serves("s300.spv"));
        // another list: the new pack holds what the old one still serves
        assert(pack.Begin());
        FillFrom(pack, 199, 210);
        pack.Add("s9.meta", Span("another nine"));
        pack.Hide("s10.meta");
        std::atomic<bool> stop{false};
        std::thread reader([&] {
            while (!stop) {
                Names(pack, ".spv");
                assert(Get(pack, "s1.spv") == Content(1));
            }
        });
        const auto result = pack.Finish();
        assert(Get(pack, "s1.spv") == Content(1));
        stop = true;
        reader.join();
        // 210 pairs less s5.spv and s6.meta (hidden before) and s10.meta (removed now)
        assert(result.written && result.files == 420 - 3 && result.kept == 398 - 1 - 1 - 1 - 1 );
        assert(pack.Id() != first_id && Get(pack, "s9.meta") == "another nine");
        assert(!pack.Serves("s10.meta") && !pack.Serves("s5.spv") && pack.Serves("s209.meta"));
        assert(!fs::exists(dir / "prepared.log"));
        first_id = pack.Id();
    }
    { // one damaged copy: only that one is lost
        const auto size = fs::file_size(dir / "prepared.pack");
        std::fstream file(dir / "prepared.pack", std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(200);
        file.put('!').put('?').put('!');
        file.close();
        assert(fs::file_size(dir / "prepared.pack") == size);
        PreparedPack pack{dir};
        pack.Open();
        assert(pack.Id() == first_id);
        int lost = 0;
        for (const char* ending : {".spv", ".meta"}) {
            for (const auto& name : Names(pack, ending)) {
                if (Get(pack, name) == "(none)") {
                    ++lost;
                    assert(!pack.Serves(name));
                }
            }
        }
        assert(lost == 1);
    }
    { // a file written by a build that does not know the pack: the pack is dropped
        Write(dir / "s20.meta", "numbered otherwise");
        PreparedPack pack{dir};
        pack.Open();
        assert(pack.Id() == 0 && !pack.Serves("s1.spv") && !fs::exists(dir / "prepared.pack"));
        assert(fs::exists(dir / "s20.meta"));
    }
    { // a damaged index, a cut file and another kind of file: dropped
        for (int kind = 0; kind < 3; ++kind) {
            {
                PreparedPack pack{dir};
                pack.Open();
                assert(pack.Begin());
                FillFrom(pack, 400, 420);
                assert(pack.Finish().written);
            }
            const auto path = dir / "prepared.pack";
            const auto size = fs::file_size(path);
            if (kind == 0) {
                std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
                file.seekp(std::streamoff(size) - 5);
                file.put('!').put('?');
            } else if (kind == 1) {
                fs::resize_file(path, size - 100);
            } else {
                Write(path, "short");
            }
            PreparedPack pack{dir};
            pack.Open();
            assert(pack.Id() == 0 && !fs::exists(path));
        }
    }
    fs::remove_all(dir);
    std::puts("prepared pack: ok");
}
