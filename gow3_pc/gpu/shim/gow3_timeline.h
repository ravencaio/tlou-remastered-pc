#pragma once
// gow3 diagnostics (GOW3_TIMELINE=<file>): one line per frame event, "<ms> <thread> <tag> <a> <b>".
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentThreadId(void);
#endif

namespace Gow3Timeline {
inline FILE* File() {
    static FILE* const file = [] {
        const char* path = std::getenv("GOW3_TIMELINE");
        return path && path[0] ? std::fopen(path, "w") : nullptr;
    }();
    return file;
}
inline bool On() {
    return File() != nullptr;
}
inline void Note(const char* tag, long long a = 0, long long b = 0) {
    FILE* const file = File();
    if (!file) {
        return;
    }
    static const auto start = std::chrono::steady_clock::now();
    static std::mutex mutex;
#ifdef _WIN32
    const unsigned long thread = GetCurrentThreadId();
#else
    const unsigned long thread = 0;
#endif
    std::scoped_lock lock{mutex};
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::fprintf(file, "%.3f %lu %s %lld %lld\n", ms, thread, tag, a, b);
    static unsigned lines = 0;
    if (++lines % 4096 == 0) {
        std::fflush(file);
    }
}
} // namespace Gow3Timeline
