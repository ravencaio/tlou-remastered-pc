// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: a sampling profiler for one thread (GOW3_PROFILE=<seconds per report>), to find where the
// GPU command thread spends its time and what grows when the frame rate falls over minutes. A
// thread suspends the target about once per millisecond, reads its instruction pointer and
// resumes it (nothing is allocated while it is suspended). Each report lists the sampled
// addresses as module+offset with their counts in GOW3_DUMP_DIR/profile_<n>.txt; offsets into
// the runtime's executable are symbolized offline (llvm-symbolizer, image base 0x140000000).
// profile_<n>_stacks.txt holds the call stacks (up to 16 frames, innermost first, counted per
// distinct stack), so a wait shows who waits: host frames are unwound with their unwind tables,
// guest code (no module, "?+address") by its saved frame pointers.
// GOW3_PROFILE_STALLS=1: no periodic reports; each sampler keeps its last half second of stacks,
// and a frame over 40 ms (NoteStall, from the flip statistics) writes the stacks sampled during
// that frame to GOW3_DUMP_DIR/stall_<n>_<thread>_stacks.txt.
#include "gow3_profiler.h"

#include <atomic>
#include <deque>
#include <mutex>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif

namespace Gow3Profiler {

namespace {
std::atomic<unsigned> stall_seq{0};
std::atomic<long long> stall_end_ns{0}, stall_window_ns{0};
std::chrono::steady_clock::time_point stall_epoch = std::chrono::steady_clock::now();

bool StallMode() {
    static const bool on = [] {
        const char* env = std::getenv("GOW3_PROFILE_STALLS");
        return env && env[0] == '1';
    }();
    return on;
}
} // namespace

void NoteStall(double frame_ms) {
    if (!StallMode()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    stall_end_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - stall_epoch).count();
    stall_window_ns = static_cast<long long>(frame_ms * 1e6);
    ++stall_seq;
}

#ifdef _WIN32
namespace {

constexpr int MaxDepth = 16;

struct Stack {
    unsigned long long pc[MaxDepth];
    int depth;
};

bool Read(unsigned long long address, void* out, SIZE_T size) {
    SIZE_T done = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), out, size, &done) &&
           done == size;
}

/// gow3 16 Oct: the loaded modules' unwind tables (.pdata), read while the sampled thread runs.
/// RtlLookupFunctionEntry takes the function table lock: when the suspended thread held it (an
/// exception being dispatched, e.g. a guest page fault), the profiler waited for it forever with
/// the thread suspended and the game froze after the first report.
struct Module {
    unsigned long long base, end;
    const RUNTIME_FUNCTION* table;
    DWORD count;
};

std::vector<Module> LoadModules() {
    std::vector<Module> out;
    HMODULE handles[1024];
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), handles, sizeof(handles), &needed)) {
        return out;
    }
    for (DWORD i = 0; i < std::min<DWORD>(needed / sizeof(HMODULE), 1024); ++i) {
        MODULEINFO info{};
        if (!GetModuleInformation(GetCurrentProcess(), handles[i], &info, sizeof(info))) {
            continue;
        }
        const auto base = reinterpret_cast<unsigned long long>(info.lpBaseOfDll);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        out.push_back({base, base + info.SizeOfImage,
                       dir.Size ? reinterpret_cast<const RUNTIME_FUNCTION*>(base + dir.VirtualAddress)
                                : nullptr,
                       DWORD(dir.Size / sizeof(RUNTIME_FUNCTION))});
    }
    std::sort(out.begin(), out.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
    return out;
}

/// The unwind entry for `rip` without locks; image_base is set when rip is in a module.
const RUNTIME_FUNCTION* LookupFunction(const std::vector<Module>& modules, unsigned long long rip,
                                       DWORD64& image_base) {
    image_base = 0;
    auto it = std::upper_bound(modules.begin(), modules.end(), rip,
                               [](unsigned long long value, const Module& m) { return value < m.base; });
    if (it == modules.begin()) {
        return nullptr;
    }
    --it;
    if (rip >= it->end) {
        return nullptr;
    }
    image_base = it->base;
    const DWORD offset = DWORD(rip - it->base);
    DWORD lo = 0, hi = it->count;
    while (lo < hi) {
        const DWORD mid = (lo + hi) / 2;
        const RUNTIME_FUNCTION& f = it->table[mid];
        if (offset < f.BeginAddress) {
            hi = mid;
        } else if (offset >= f.EndAddress) {
            lo = mid + 1;
        } else {
            const RUNTIME_FUNCTION* entry = &f;
            // An indirect entry (low bit set) names the entry that holds the unwind data, as
            // RtlLookupFunctionEntry resolves it (system DLLs have them).
            if (entry->UnwindData & 1) {
                const unsigned long long target = it->base + (entry->UnwindData & ~DWORD(1));
                if (target < it->base || target + sizeof(RUNTIME_FUNCTION) > it->end) {
                    return nullptr;
                }
                entry = reinterpret_cast<const RUNTIME_FUNCTION*>(target);
            }
            // The unwind info must lie in the image and be a known version (1 or 2).
            const unsigned long long info = it->base + entry->UnwindData;
            unsigned char header = 0;
            if (info < it->base || info + 4 > it->end || !Read(info, &header, 1) ||
                (header & 7) == 0 || (header & 7) > 2) {
                return nullptr;
            }
            return entry;
        }
    }
    return nullptr;
}

/// Walks the suspended thread's stack (no allocation and no locks: the thread may hold the heap
/// or the function table lock).
/// One x64 unwind step from the function's unwind codes, every stack read checked (gow3 16 Oct:
/// RtlVirtualUnwind reads the stack directly; a frame register holding garbage in a sampled
/// frame took the game down with a read of address 0xa0). Epilogues are not detected: a sample
/// taken in one may unwind wrongly and ends early. Returns false when the walk has to stop.
bool UnwindStep(const RUNTIME_FUNCTION* function, DWORD64 image_base, CONTEXT& context) {
    // Register numbers of the unwind codes: rax rcx rdx rbx rsp rbp rsi rdi r8-r15.
    unsigned long long* regs[16] = {&context.Rax, &context.Rcx, &context.Rdx, &context.Rbx,
                                    &context.Rsp, &context.Rbp, &context.Rsi, &context.Rdi,
                                    &context.R8,  &context.R9,  &context.R10, &context.R11,
                                    &context.R12, &context.R13, &context.R14, &context.R15};
    const unsigned long long offset = context.Rip - image_base - function->BeginAddress;
    bool primary = true;
    for (int chain = 0; chain < 8; ++chain, primary = false) {
        const unsigned long long info = image_base + function->UnwindData;
        unsigned char header[4];
        if (!Read(info, header, sizeof(header))) {
            return false;
        }
        const unsigned version = header[0] & 7, flags = header[0] >> 3, count = header[2];
        const unsigned frame_reg = header[3] & 15, frame_offset = header[3] >> 4;
        if (version == 0 || version > 2) {
            return false;
        }
        unsigned short codes[256];
        const unsigned slots = (count + 1) & ~1u; // padded to an even count before a chain entry
        if (slots && !Read(info + 4, codes, slots * sizeof(unsigned short))) {
            return false;
        }
        for (unsigned i = 0; i < count;) {
            const unsigned code_offset = codes[i] & 0xff, op = (codes[i] >> 8) & 15, op_info = codes[i] >> 12;
            unsigned used = 1;
            unsigned extra = 0;
            switch (op) {
            case 1: used = op_info == 0 ? 2 : 3; break;
            case 4: case 8: used = 2; break;
            case 5: case 9: used = 3; break;
            case 6: used = version == 2 ? 1 : 2; break; // v2: epilogue descriptor
            default: break;
            }
            if (i + used > count) {
                return false;
            }
            // Prologue operations not yet executed at this offset (primary entry only).
            const bool executed = !primary || op == 6 || offset >= code_offset;
            if (executed) {
                unsigned long long& rsp = context.Rsp;
                switch (op) {
                case 0: // UWOP_PUSH_NONVOL
                    if (!Read(rsp, regs[op_info], 8)) {
                        return false;
                    }
                    rsp += 8;
                    break;
                case 1: // UWOP_ALLOC_LARGE
                    extra = op_info == 0 ? codes[i + 1] * 8u : (codes[i + 1] | (unsigned(codes[i + 2]) << 16));
                    rsp += extra;
                    break;
                case 2: // UWOP_ALLOC_SMALL
                    rsp += op_info * 8 + 8;
                    break;
                case 3: // UWOP_SET_FPREG
                    rsp = *regs[frame_reg] - frame_offset * 16ull;
                    break;
                case 4: // UWOP_SAVE_NONVOL
                    if (!Read(rsp + codes[i + 1] * 8ull, regs[op_info], 8)) {
                        return false;
                    }
                    break;
                case 5: // UWOP_SAVE_NONVOL_FAR
                    if (!Read(rsp + (codes[i + 1] | (unsigned(codes[i + 2]) << 16)), regs[op_info], 8)) {
                        return false;
                    }
                    break;
                case 10: { // UWOP_PUSH_MACHFRAME: the interrupted frame (rip, cs, eflags, rsp, ss)
                    const unsigned long long frame = rsp + (op_info ? 8 : 0);
                    unsigned long long rip = 0, old_rsp = 0;
                    if (!Read(frame, &rip, 8) || !Read(frame + 24, &old_rsp, 8)) {
                        return false;
                    }
                    context.Rip = rip;
                    rsp = old_rsp;
                    return true;
                }
                default: // xmm saves, epilogue descriptors: no general register changes
                    break;
                }
            }
            i += used;
        }
        if (!(flags & UNW_FLAG_CHAININFO)) {
            break;
        }
        // The chained entry follows the (padded) codes.
        static thread_local RUNTIME_FUNCTION chained;
        if (!Read(info + 4 + slots * sizeof(unsigned short), &chained, sizeof(chained))) {
            return false;
        }
        function = &chained;
    }
    unsigned long long ret = 0;
    if (!Read(context.Rsp, &ret, sizeof(ret))) {
        return false;
    }
    context.Rip = ret;
    context.Rsp += 8;
    return true;
}

/// Up to `max` return addresses of the thread whose registers are `context`, innermost first.
int WalkInto(const std::vector<Module>& modules, CONTEXT context, unsigned long long* pc, int max) {
    const unsigned long long low = context.Rsp, high = context.Rsp + (8ull << 20);
    int depth = 0;
    while (depth < max && context.Rip) {
        pc[depth++] = context.Rip;
        DWORD64 image_base = 0;
        if (const RUNTIME_FUNCTION* function = LookupFunction(modules, context.Rip, image_base)) {
            if (!UnwindStep(function, image_base, context)) {
                break;
            }
        } else if (image_base) { // a leaf function: the return address is on top of the stack
            unsigned long long ret = 0;
            if (!Read(context.Rsp, &ret, sizeof(ret))) {
                break;
            }
            context.Rip = ret;
            context.Rsp += 8;
        } else { // guest code: saved frame pointers, if it keeps them
            unsigned long long frame[2];
            if (context.Rbp < low || context.Rbp >= high || !Read(context.Rbp, frame, sizeof(frame))) {
                break;
            }
            context.Rip = frame[1];
            context.Rsp = context.Rbp + 16;
            context.Rbp = frame[0];
        }
        if (context.Rsp < low || context.Rsp >= high) {
            break;
        }
    }
    return depth;
}

void Walk(const std::vector<Module>& modules, const CONTEXT& context, Stack& stack) {
    stack.depth = WalkInto(modules, context, stack.pc, MaxDepth);
}

/// The nearest exported function at or before `address` in the module at `base` (system DLLs:
/// ntdll's and kernelbase's waits get a name in the log without symbol files); empty if none.
std::string NearestExport(unsigned long long base, unsigned long long end, unsigned long long address) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return {};
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.Size || base + dir.VirtualAddress + sizeof(IMAGE_EXPORT_DIRECTORY) > end) {
        return {};
    }
    const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
    const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const unsigned long long rva = address - base;
    DWORD best = 0;
    const char* best_name = nullptr;
    for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
        if (ordinals[i] >= exports->NumberOfFunctions) {
            continue;
        }
        const DWORD function = functions[ordinals[i]];
        // Forwarded exports point into the export directory: names, not code.
        if (function >= dir.VirtualAddress && function < dir.VirtualAddress + dir.Size) {
            continue;
        }
        if (function <= rva && function >= best) {
            best = function;
            best_name = reinterpret_cast<const char*>(base + names[i]);
        }
    }
    if (!best_name || rva - best > 0x10000) {
        return {};
    }
    char text[256];
    std::snprintf(text, sizeof(text), "%s+%#llx", best_name, rva - best);
    return text;
}

/// module+offset, with the nearest export in parentheses when there is one.
std::string Describe(const std::vector<Module>& modules, unsigned long long address) {
    char text[MAX_PATH + 300];
    HMODULE module = nullptr;
    char path[MAX_PATH];
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module) ||
        !module || !GetModuleFileNameA(module, path, sizeof(path))) {
        std::snprintf(text, sizeof(text), "?+%#llx", address);
        return text;
    }
    const auto base = reinterpret_cast<unsigned long long>(module);
    const char* file = std::strrchr(path, '\\');
    file = file ? file + 1 : path;
    unsigned long long end = base;
    for (const Module& m : modules) {
        if (m.base == base) {
            end = m.end;
        }
    }
    const std::string symbol = end > base ? NearestExport(base, end, address) : std::string{};
    if (symbol.empty()) {
        std::snprintf(text, sizeof(text), "%s+%#llx", file, address - base);
    } else {
        std::snprintf(text, sizeof(text), "%s+%#llx (%s)", file, address - base, symbol.c_str());
    }
    return text;
}

/// The thread's name (SetThreadDescription, Windows 10 1607 and later), or empty.
std::string ThreadName(HANDLE thread) {
    using GetDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static const auto get_description = reinterpret_cast<GetDescriptionFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
    if (!get_description) {
        return {};
    }
    PWSTR wide = nullptr;
    std::string name;
    if (SUCCEEDED(get_description(thread, &wide)) && wide) {
        char narrow[256];
        if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, narrow, sizeof(narrow), nullptr, nullptr)) {
            name = narrow;
        }
        LocalFree(wide);
    }
    return name;
}

constexpr int HangDepth = 48;

/// Every thread's stack into the log. One thread is suspended at a time and resumed before
/// anything is formatted (a suspended thread may hold the heap lock).
void ReportThreads(double seconds, int report) {
    const std::vector<Module> modules = LoadModules();
    struct Sample {
        DWORD id;
        std::string name;
        int depth;
        unsigned long long pc[HangDepth];
    };
    std::vector<DWORD> ids;
    if (HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL ok = Thread32First(snap, &entry); ok; ok = Thread32Next(snap, &entry)) {
            if (entry.th32OwnerProcessID == GetCurrentProcessId() &&
                entry.th32ThreadID != GetCurrentThreadId()) {
                ids.push_back(entry.th32ThreadID);
            }
        }
        CloseHandle(snap);
    }
    std::vector<Sample> samples(ids.size());
    size_t count = 0;
    for (const DWORD id : ids) {
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                       THREAD_QUERY_LIMITED_INFORMATION,
                                   FALSE, id);
        if (!thread) {
            continue;
        }
        Sample& sample = samples[count];
        sample.id = id;
        sample.depth = 0;
        if (SuspendThread(thread) != DWORD(-1)) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(thread, &context)) {
                sample.depth = WalkInto(modules, context, sample.pc, HangDepth);
            }
            ResumeThread(thread);
        }
        sample.name = ThreadName(thread);
        CloseHandle(thread);
        ++count;
    }
    std::printf("Hang watch: no game frame for %.0f s (report %d); %zu threads, stacks innermost "
                "first:\n",
                seconds, report, count);
    // gow3 25 Dec 2026: a freeze with every thread of the port asleep, waiting for the GPU: whether
    // the GPU had been given the work, and what memory was left.
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    GlobalMemoryStatusEx(&memory);
    std::printf("Hang state: %s; system memory: %llu of %llu MiB free, %llu of %llu MiB of commit "
                "left\n",
                gpu_state ? gpu_state().c_str() : "no GPU state",
                static_cast<unsigned long long>(memory.ullAvailPhys >> 20),
                static_cast<unsigned long long>(memory.ullTotalPhys >> 20),
                static_cast<unsigned long long>(memory.ullAvailPageFile >> 20),
                static_cast<unsigned long long>(memory.ullTotalPageFile >> 20));
    for (size_t i = 0; i < count; ++i) {
        const Sample& sample = samples[i];
        std::printf("Hang thread %lu '%s':", sample.id,
                    sample.name.empty() ? "?" : sample.name.c_str());
        for (int d = 0; d < sample.depth; ++d) {
            std::printf(" %s%s", d ? "<- " : "", Describe(modules, sample.pc[d]).c_str());
        }
        std::printf("\n");
    }
    std::printf("Hang watch: end of report %d\n", report);
    std::fflush(stdout);
}

// gow3 23 Dec 2026: frames of 75-300 ms in a third of the test runs, with no wait of the runtime's
// recorded. GOW3_HITCH_WATCH=<ms>[:<first second>] looks at every thread while such a frame lasts:
// after <ms> without a game frame, which of the three GPU threads run, wait or are ready without a
// processor, and what else runs; then each thread's stack, twice, with the cycles it ran in
// between; at the end, how busy each logical processor was. (It found the three threads pinned to
// one logical processor each, starved there by a kernel thread: Gow3Threads::GpuThreadCores.)
struct NtThread {
    long long kernel, user, create;
    ULONG wait_time;
    void* start;
    HANDLE process, thread;
    LONG priority, base_priority;
    ULONG switches, state, wait_reason;
};
struct NtProcess {
    ULONG next, threads;
    long long working_set_private;
    ULONG hard_faults, threads_high;
    unsigned long long cycles;
    long long create, user, kernel;
    USHORT name_length, name_max;
    PWSTR name;
    LONG base_priority;
    HANDLE id, parent;
    ULONG handles, session;
    ULONG_PTR key;
    SIZE_T peak_virtual, virtual_size;
    ULONG page_faults;
    SIZE_T peak_working_set, working_set, quota[4], pagefile, peak_pagefile, private_pages;
    long long reads, writes, others, read_bytes, write_bytes, other_bytes;
};
static_assert(sizeof(NtThread) == 80 && sizeof(NtProcess) == 256);

struct HitchShot {
    struct Thread {
        DWORD id;
        std::string name;
        unsigned long long cycles = 0;
        ULONG state = ~0u, wait_reason = 0, switches = 0;
        LONG priority = 0;
        int depth = 0;
        unsigned long long pc[24];
    };
    struct Process {
        std::string name;
        unsigned long long cycles;
        ULONG hard_faults;
        long long reads, writes;
        int running;
    };
    double quiet_ms = 0;
    std::vector<Thread> threads;
    std::unordered_map<unsigned long long, Process> processes;
};

void TakeHitchShot(const std::vector<Module>& modules, std::vector<unsigned char>& buffer,
                   HitchShot& shot) {
    using QueryFn = LONG(WINAPI*)(ULONG, void*, ULONG, ULONG*);
    static const auto query = reinterpret_cast<QueryFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
    ULONG size = 0;
    if (query && query(5, buffer.data(), ULONG(buffer.size()), &size) >= 0) {
        for (size_t at = 0;;) {
            const auto* process = reinterpret_cast<const NtProcess*>(&buffer[at]);
            const auto* threads = reinterpret_cast<const NtThread*>(process + 1);
            auto& out = shot.processes[reinterpret_cast<unsigned long long>(process->id)];
            out = {{}, process->cycles, process->hard_faults, process->reads, process->writes, 0};
            for (int i = 0; process->name && i < process->name_length / 2; ++i) {
                out.name += static_cast<char>(process->name[i]);
            }
            const bool own = reinterpret_cast<unsigned long long>(process->id) == GetCurrentProcessId();
            for (ULONG i = 0; i < process->threads; ++i) {
                const NtThread& thread = threads[i];
                out.running += thread.state == 2;
                const DWORD id = static_cast<DWORD>(reinterpret_cast<unsigned long long>(thread.thread));
                if (own && id != GetCurrentThreadId()) {
                    auto& own_thread = shot.threads.emplace_back();
                    own_thread.id = id;
                    own_thread.state = thread.state;
                    own_thread.wait_reason = thread.wait_reason;
                    own_thread.switches = thread.switches;
                    own_thread.priority = thread.priority;
                }
            }
            if (!process->next) {
                break;
            }
            at += process->next;
        }
    }
    for (auto& thread : shot.threads) {
        HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                       THREAD_QUERY_LIMITED_INFORMATION,
                                   FALSE, thread.id);
        if (!handle) {
            continue;
        }
        QueryThreadCycleTime(handle, &thread.cycles);
        if (SuspendThread(handle) != DWORD(-1)) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(handle, &context)) {
                thread.depth = WalkInto(modules, context, thread.pc, 24);
            }
            ResumeThread(handle);
        }
        thread.name = ThreadName(handle);
        CloseHandle(handle);
    }
}

void PrintHitch(const std::vector<Module>& modules, int number, const HitchShot& a, const HitchShot& b) {
    static const char* const states[] = {"init", "READY", "RUNNING", "STANDBY", "ended", "waiting", "TRANSITION", "DEFERRED-READY"};
    std::printf("Hitch %d: shots at %.0f and %.0f ms without a game frame\n", number, a.quiet_ms, b.quiet_ms);
    for (const auto& [id, now] : b.processes) {
        const auto it = a.processes.find(id);
        if (it == a.processes.end()) {
            continue;
        }
        const auto& then = it->second;
        const double mcycles = (now.cycles - then.cycles) / 1e6;
        if (mcycles > 2.0 || now.hard_faults != then.hard_faults || (id && now.running)) {
            std::printf("Hitch %d process %llu '%s': %.1f Mcycles, %d and %d threads running, %lu hard "
                        "faults, %lld reads, %lld writes\n",
                        number, id, now.name.c_str(), mcycles, then.running, now.running,
                        now.hard_faults - then.hard_faults, now.reads - then.reads,
                        now.writes - then.writes);
        }
    }
    const HitchShot* const shots[] = {&a, &b};
    for (int s = 0; s < 2; ++s) {
        for (const auto& thread : shots[s]->threads) {
            double mcycles = 0;
            ULONG switches = 0;
            for (const auto& other : a.threads) {
                if (s == 1 && other.id == thread.id) {
                    mcycles = (thread.cycles - other.cycles) / 1e6;
                    switches = thread.switches - other.switches;
                }
            }
            std::printf("Hitch %d%c %lu '%s' %s/%lu prio %ld", number, 'a' + s, thread.id,
                        thread.name.empty() ? "?" : thread.name.c_str(),
                        thread.state < 8 ? states[thread.state] : "?", thread.wait_reason,
                        thread.priority);
            if (s == 1) {
                std::printf(" ran %.2f Mcycles, %lu switches", mcycles, switches);
            }
            std::printf(":");
            for (int i = 0; i < thread.depth; ++i) {
                std::printf(" %s%s", i ? "<- " : "", Describe(modules, thread.pc[i]).c_str());
            }
            std::printf("\n");
        }
    }
    std::fflush(stdout);
}

/// Time of each logical processor (100 ns units, 15.6 ms steps): idle, kernel (idle included),
/// user, deferred procedure calls, interrupts.
struct CpuTime {
    long long idle, kernel, user, dpc, interrupt;
    ULONG interrupts;
};
static_assert(sizeof(CpuTime) == 48);

using QueryFn = LONG(WINAPI*)(ULONG, void*, ULONG, ULONG*);
QueryFn SystemQuery() {
    static const auto query = reinterpret_cast<QueryFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
    return query;
}

int ReadCpuTimes(CpuTime (&out)[64]) {
    ULONG size = 0;
    return SystemQuery() && SystemQuery()(8, out, sizeof(out), &size) >= 0 ? int(size / sizeof(CpuTime)) : 0;
}

/// One line about the moment: the three GPU threads' states, and the threads of the System
/// process that run or want to.
std::string LightShot(std::vector<unsigned char>& buffer, const std::vector<std::pair<DWORD, std::string>>& watched) {
    ULONG size = 0;
    if (!SystemQuery() || SystemQuery()(5, buffer.data(), ULONG(buffer.size()), &size) < 0) {
        return {};
    }
    static const char* const states[] = {"init", "READY", "run", "standby", "ended", "wait", "transition", "READY-deferred"};
    std::string gpu, system;
    int ready = 0, running = 0;
    for (size_t at = 0;;) {
        const auto* process = reinterpret_cast<const NtProcess*>(&buffer[at]);
        const auto* threads = reinterpret_cast<const NtThread*>(process + 1);
        const auto pid = reinterpret_cast<unsigned long long>(process->id);
        for (ULONG i = 0; pid && i < process->threads; ++i) {
            const NtThread& thread = threads[i];
            const DWORD id = static_cast<DWORD>(reinterpret_cast<unsigned long long>(thread.thread));
            const bool is_ready = thread.state == 1 || thread.state == 7;
            ready += is_ready;
            running += thread.state == 2;
            char text[96];
            if (pid == GetCurrentProcessId()) {
                for (const auto& [watch, name] : watched) {
                    if (watch == id) {
                        std::snprintf(text, sizeof(text), " %s=%s/%lu", name.c_str(),
                                      thread.state < 8 ? states[thread.state] : "?", thread.wait_reason);
                        gpu += text;
                    }
                }
            } else if ((is_ready || thread.state == 2) && thread.priority > 0) {
                std::snprintf(text, sizeof(text), " %llu.%lu/p%ld%s", pid, id, thread.priority, is_ready ? "(ready)" : "");
                system += text;
            }
        }
        if (!process->next) {
            break;
        }
        at += process->next;
    }
    return gpu + " | " + std::to_string(running) + " run, " + std::to_string(ready) + " ready | others:" + system;
}

std::atomic<long long> last_beat_ns{0};

long long SteadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now() - stall_epoch)
        .count();
}

/// The GPU command, draw recording and Vulkan recording threads, by their names.
std::vector<std::pair<DWORD, std::string>> GpuThreadIds() {
    std::vector<std::pair<DWORD, std::string>> out;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return out;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = Thread32First(snap, &entry); ok; ok = Thread32Next(snap, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId()) {
            continue;
        }
        if (HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID)) {
            const std::string name = ThreadName(thread);
            for (const auto& [full, brief] : {std::pair{"shadPS4:GpuCommandProcessor", "cmd"},
                                              std::pair{"gow3:DrawRec", "draw"},
                                              std::pair{"gow3:VkRecorder", "vk"}}) {
                if (name == full) {
                    out.emplace_back(entry.th32ThreadID, brief);
                }
            }
            CloseHandle(thread);
        }
    }
    CloseHandle(snap);
    return out;
}

void StartHitchWatch() {
    int limit = 0, first = 0;
    const char* env = std::getenv("GOW3_HITCH_WATCH");
    if (!env || std::sscanf(env, "%d:%d", &limit, &first) < 1 || limit < 20) {
        return;
    }
    std::printf("Hitch watch: every thread is looked at after %d ms without a game frame, from second %d on\n",
                limit, first);
    std::thread([limit, first] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        std::vector<unsigned char> buffer(8 << 20);
        std::vector<Module> modules;
        std::vector<std::pair<DWORD, std::string>> watched;
        CpuTime before[64]{}, after[64]{};
        long long before_beat = -1;
        for (int reports = 0; reports < 40;) {
            Sleep(4);
            const long long beat = last_beat_ns.load();
            if (beat != before_beat) {
                before_beat = beat;
                ReadCpuTimes(before);
            }
            const auto quiet = [&] { return (SteadyNs() - beat) / 1e6; };
            if (SteadyNs() < first * 1'000'000'000ll) {
                continue;
            }
            if (modules.empty()) {
                modules = LoadModules();
                watched = GpuThreadIds();
                continue;
            }
            if (quiet() < limit) {
                continue;
            }
            // Quick looks first (~2 ms each): a full shot of ~150 threads outlasts most of these
            // frames.
            std::vector<std::pair<double, std::string>> lines;
            const auto lasts = [&] { return last_beat_ns.load() == beat; };
            while (lasts() && quiet() < limit + 60) {
                const double at = quiet();
                lines.emplace_back(at, LightShot(buffer, watched));
                Sleep(3);
            }
            HitchShot a, b;
            if (lasts()) {
                a.quiet_ms = quiet();
                TakeHitchShot(modules, buffer, a);
                b.quiet_ms = quiet();
                if (lasts()) {
                    TakeHitchShot(modules, buffer, b);
                }
            }
            while (lasts()) {
                Sleep(1);
            }
            const int cpus = ReadCpuTimes(after);
            const double length = (last_beat_ns.load() - beat) / 1e6;
            ++reports;
            if (!b.threads.empty()) {
                PrintHitch(modules, reports, a, b);
            }
            for (const auto& [at, line] : lines) {
                std::printf("Hitch %d at %.0f ms:%s\n", reports, at, line.c_str());
            }
            std::printf("Hitch %d processors (ms of idle, kernel, user, DPC, interrupts):", reports);
            for (int i = 0; i < cpus; ++i) {
                const CpuTime &x = before[i], &y = after[i];
                std::printf(" %d: %.0f %.0f %.0f %.0f %.0f;", i, (y.idle - x.idle) / 1e4,
                            (y.kernel - x.kernel - y.idle + x.idle) / 1e4, (y.user - x.user) / 1e4,
                            (y.dpc - x.dpc) / 1e4, (y.interrupt - x.interrupt) / 1e4);
            }
            std::printf("\n");
            std::printf("Hitch %d: the frame took %.1f ms, at second %.1f\n", reports, length, beat / 1e9);
            std::fflush(stdout);
        }
    }).detach();
}

std::atomic<long long> last_beat_ms{0};

long long NowMs() {
    return static_cast<long long>(GetTickCount64());
}

} // namespace
#endif

void HangBeat() {
#ifdef _WIN32
    last_beat_ms.store(NowMs(), std::memory_order_relaxed);
    last_beat_ns.store(SteadyNs());
    static std::once_flag started;
    std::call_once(started, [] {
        StartHitchWatch();
        // gow3 17 Nov 2026 (#158, #190): the game froze on "Loading Shader Cache" and nothing in
        // the log said where. GOW3_HANG_WATCH=<seconds> (default 10, 0: off).
        const char* env = std::getenv("GOW3_HANG_WATCH");
        const int seconds = env && *env ? std::atoi(env) : 10;
        if (seconds <= 0) {
            return;
        }
        std::printf("Hang watch: every thread's stack goes to this log after %d s without a game "
                    "frame (GOW3_HANG_WATCH=<seconds>, 0: off)\n",
                    seconds);
        std::fflush(stdout);
        std::thread([limit_ms = seconds * 1000ll] {
            using SetDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
            if (const auto set_description = reinterpret_cast<SetDescriptionFn>(
                    reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                           "SetThreadDescription")))) {
                set_description(GetCurrentThread(), L"gow3 hang watch");
            }
            // A hang is reported after the limit and once more at four times it (a loop that
            // never ends shows other stacks the second time; a deadlock the same ones).
            int reports = 0;
            long long hang_beat = -1;
            for (;;) {
                Sleep(1000);
                const long long beat = last_beat_ms.load(std::memory_order_relaxed);
                const long long quiet = NowMs() - beat;
                if (beat != hang_beat && reports) {
                    std::printf("Hang watch: game frames again after the reported hang\n");
                    std::fflush(stdout);
                    reports = 0;
                }
                if (reports == 0 && quiet >= limit_ms) {
                    hang_beat = beat;
                    ReportThreads(quiet / 1000.0, ++reports);
                } else if (reports == 1 && beat == hang_beat && quiet >= limit_ms * 4) {
                    ReportThreads(quiet / 1000.0, ++reports);
                }
            }
        }).detach();
    });
#endif
}

void Start(unsigned long thread_id, const char* name) {
#ifdef _WIN32
    // GOW3_THREAD_IDS=1: the sampled threads' IDs, to name them in Windows' per-thread counters.
    if (const char* ids = std::getenv("GOW3_THREAD_IDS"); ids && ids[0] == '1') {
        std::printf("Thread: %s is host thread %lu\n", name, thread_id);
        std::fflush(stdout);
    }
    const char* env = std::getenv("GOW3_PROFILE");
    if (!env || !*env || std::atoi(env) <= 0) {
        return;
    }
    const int period = std::max(5, std::atoi(env));
    const char* dir_env = std::getenv("GOW3_DUMP_DIR");
    const std::string dir = dir_env && *dir_env ? dir_env : ".";
    std::thread([thread_id, period, dir, label = std::string(name)] {
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                       THREAD_QUERY_INFORMATION,
                                   FALSE, thread_id);
        if (!thread) {
            std::printf("Profiler: cannot open thread %lu\n", thread_id);
            return;
        }
        std::printf("Profiler: sampling %s (thread %lu), a report every %d s\n", label.c_str(),
                    thread_id, period);
        std::fflush(stdout);
        std::vector<unsigned long long> samples;
        samples.reserve(size_t(period) * 2000);
        std::vector<Stack> stacks;
        stacks.reserve(samples.capacity());
        std::vector<Module> modules = LoadModules();
        auto last = std::chrono::steady_clock::now();
        // Stall mode: the recent samples (time since stall_epoch, stack).
        std::deque<std::pair<long long, Stack>> recent;
        unsigned seen_stall = stall_seq.load();
        for (int report = 0;;) {
            Sleep(1);
            if (SuspendThread(thread) == DWORD(-1)) {
                break;
            }
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            const BOOL ok = GetThreadContext(thread, &context);
            if (ok && StallMode()) {
                Stack stack{};
                Walk(modules, context, stack);
                recent.emplace_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - stall_epoch)
                                        .count(),
                                    stack);
                while (recent.size() > 600) {
                    recent.pop_front();
                }
            } else if (ok && samples.size() < samples.capacity()) {
                samples.push_back(context.Rip);
                stacks.emplace_back();
                Walk(modules, context, stacks.back());
            }
            ResumeThread(thread);
            if (StallMode()) {
                const unsigned seq = stall_seq.load();
                if (seq == seen_stall) {
                    continue;
                }
                seen_stall = seq;
                const long long end = stall_end_ns.load(), begin = end - stall_window_ns.load();
                std::unordered_map<std::string, unsigned> counts;
                unsigned total = 0;
                for (const auto& [when, stack] : recent) {
                    if (when < begin || when > end) {
                        continue;
                    }
                    std::string key;
                    for (int i = 0; i < stack.depth; ++i) {
                        char text[64];
                        HMODULE module = nullptr;
                        unsigned long long offset = stack.pc[i];
                        const char* module_name = "?";
                        char path[MAX_PATH];
                        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               reinterpret_cast<LPCSTR>(stack.pc[i]), &module) &&
                            module && GetModuleFileNameA(module, path, sizeof(path))) {
                            offset = stack.pc[i] - reinterpret_cast<unsigned long long>(module);
                            const char* base = std::strrchr(path, '\\');
                            module_name = base ? base + 1 : path;
                        }
                        std::snprintf(text, sizeof(text), "%s%s+%#llx", i ? ";" : "", module_name, offset);
                        key += text;
                    }
                    ++counts[key];
                    ++total;
                }
                std::string tag = label;
                for (char& c : tag) {
                    c = c == ' ' ? '-' : c;
                }
                const std::string path = dir + "/stall_" + std::to_string(seq) + "_" + tag + "_stacks.txt";
                if (FILE* f = std::fopen(path.c_str(), "w")) {
                    std::vector<std::pair<unsigned, std::string>> sorted;
                    for (auto& [key, n] : counts) {
                        sorted.emplace_back(n, key);
                    }
                    std::sort(sorted.rbegin(), sorted.rend());
                    std::fprintf(f, "# %s, %u samples in the %.1f ms frame, stacks innermost first\n",
                                 label.c_str(), total, stall_window_ns.load() / 1e6);
                    for (const auto& [n, key] : sorted) {
                        std::fprintf(f, "%u %s\n", n, key.c_str());
                    }
                    std::fclose(f);
                }
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::seconds(period)) {
                continue;
            }
            last = now;
            std::unordered_map<unsigned long long, unsigned> counts;
            for (const auto rip : samples) {
                ++counts[rip];
            }
            std::vector<std::pair<unsigned, unsigned long long>> sorted;
            for (const auto& [rip, n] : counts) {
                sorted.emplace_back(n, rip);
            }
            std::sort(sorted.rbegin(), sorted.rend());
            std::string tag = label;
            for (char& c : tag) {
                c = c == ' ' ? '-' : c;
            }
            std::unordered_map<unsigned long long, std::string> names;
            const auto name_of = [&names](unsigned long long rip) -> const std::string& {
                auto [it, added] = names.try_emplace(rip);
                if (added) {
                    HMODULE module = nullptr;
                    char module_name[MAX_PATH] = "?";
                    unsigned long long offset = rip;
                    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           reinterpret_cast<LPCSTR>(rip), &module) &&
                        module) {
                        GetModuleFileNameA(module, module_name, sizeof(module_name));
                        offset = rip - reinterpret_cast<unsigned long long>(module);
                    }
                    const char* base = std::strrchr(module_name, '\\');
                    char text[MAX_PATH + 32];
                    std::snprintf(text, sizeof(text), "%s+%#llx", base ? base + 1 : module_name, offset);
                    it->second = text;
                }
                return it->second;
            };
            const std::string stem = dir + "/profile_" + tag + "_" + std::to_string(report++);
            const std::string path = stem + ".txt";
            if (FILE* f = std::fopen(path.c_str(), "w")) {
                std::fprintf(f, "# %s, %zu samples in %d s\n", label.c_str(), samples.size(), period);
                for (const auto& [n, rip] : sorted) {
                    std::fprintf(f, "%u %s\n", n, name_of(rip).c_str());
                }
                std::fclose(f);
                std::printf("Profiler: %zu samples written to %s\n", samples.size(), path.c_str());
                std::fflush(stdout);
            }
            std::unordered_map<std::string, unsigned> stack_counts;
            for (const Stack& stack : stacks) {
                std::string key;
                for (int i = 0; i < stack.depth; ++i) {
                    key += (i ? ";" : "") + name_of(stack.pc[i]);
                }
                ++stack_counts[key];
            }
            std::vector<std::pair<unsigned, std::string>> sorted_stacks;
            for (auto& [key, n] : stack_counts) {
                sorted_stacks.emplace_back(n, key);
            }
            std::sort(sorted_stacks.rbegin(), sorted_stacks.rend());
            if (FILE* f = std::fopen((stem + "_stacks.txt").c_str(), "w")) {
                std::fprintf(f, "# %s, %zu samples in %d s, stacks innermost first\n", label.c_str(),
                             stacks.size(), period);
                for (const auto& [n, key] : sorted_stacks) {
                    std::fprintf(f, "%u %s\n", n, key.c_str());
                }
                std::fclose(f);
            }
            samples.clear();
            stacks.clear();
            modules = LoadModules(); // modules loaded since (the thread runs now)
        }
        CloseHandle(thread);
    }).detach();
#else
    (void)thread_id;
    (void)name;
#endif
}

void StartCurrent(const char* name) {
#ifdef _WIN32
    Start(GetCurrentThreadId(), name);
#else
    (void)name;
#endif
}

} // namespace Gow3Profiler

/// For the C runtime: GOW3_PROFILE_GUEST=<name prefix> samples guest threads with that name.
extern "C" void gow3_profile_current(const char* name) {
    Gow3Profiler::StartCurrent(name);
}
