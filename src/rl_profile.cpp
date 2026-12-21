// SEGA Rally Online Arcade -- a sampling profile of the game's frame thread,
// built into the game (a separate tool would be one more unsigned program).
//
//   RL_PROFILE=<start>,<length>   seconds after the first Swap, and for how long
//
// A thread looks at the frame thread about a thousand times a second: where it
// is, and who called that (up to 24 callers). The samples go to
// logs/profile_<pid>.txt as addresses; scripts/profile_report.py turns them
// into names with the linker's map file (rally.map beside the exe) and adds
// them up by function, by source file and by caller.
//
// Windows only: the other systems have perf.

#include "rl_profile.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <rex/logging.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace rl_profile {
namespace {

constexpr int kDepth = 24;
std::atomic<bool> g_started{false};

// Where the thread is and who called that, from the unwind tables. Nothing
// here allocates: the frame thread may be stopped inside the allocator. The
// walk can meet a frame it cannot make sense of (code with no unwind table,
// a stack pointer that is not one); it stops there instead of faulting.
void Walk(CONTEXT c, uint64_t* out) {
    int n = 0;
    out[n++] = c.Rip;
    __try {
        while (n < kDepth) {
            DWORD64 image = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
            if (fn == nullptr) {
                // A leaf: the return address is on top of the stack.
                c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
                c.Rsp += 8;
            } else {
                void* handler_data = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, fn, &c, &handler_data, &establisher, nullptr);
            }
            if (c.Rip == 0) break;
            out[n++] = c.Rip;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void Run(HANDLE thread, double start_s, double length_s) {
    Sleep(DWORD(start_s * 1000.0));
    const size_t capacity = size_t(length_s * 1500.0) + 1000;
    std::vector<uint64_t> samples(capacity * kDepth, 0);
    size_t count = 0;
    LARGE_INTEGER freq, begin, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&begin);
    // A timer that wakes on time whatever the system's timer period is.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* high resolution */,
                                          TIMER_MODIFY_STATE | SYNCHRONIZE);
    REXLOG_WARN("rl_profile: sampling the frame thread for {} s", length_s);
    while (count < capacity) {
        QueryPerformanceCounter(&now);
        if (double(now.QuadPart - begin.QuadPart) / double(freq.QuadPart) >= length_s) break;
        LARGE_INTEGER due;
        due.QuadPart = -9000;   // 0.9 ms
        if (timer == nullptr || !SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) ||
            WaitForSingleObject(timer, 100) != WAIT_OBJECT_0) {
            Sleep(1);
        }
        if (SuspendThread(thread) == DWORD(-1)) break;
        CONTEXT c;
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(thread, &c)) {
            Walk(c, &samples[count * kDepth]);
            ++count;
        }
        ResumeThread(thread);
    }
    if (timer != nullptr) CloseHandle(timer);
    CloseHandle(thread);

    // Names of the modules the addresses are in, then the samples.
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string path(exe);
    const size_t slash = path.find_last_of("\\/");
    path = path.substr(0, slash == std::string::npos ? 0 : slash + 1) + "logs\\profile_" +
           std::to_string(GetCurrentProcessId()) + ".txt";
    FILE* f = std::fopen(path.c_str(), "w");
    if (f == nullptr) {
        REXLOG_WARN("rl_profile: could not write {}", path);
        return;
    }
    std::vector<std::pair<uint64_t, uint64_t>> modules;   // base, end
    auto module_of = [&](uint64_t address) -> uint64_t {
        for (const auto& m : modules) {
            if (address >= m.first && address < m.second) return m.first;
        }
        HMODULE h = nullptr;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCSTR>(address), &h) || h == nullptr) {
            return 0;
        }
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(h) + dos->e_lfanew);
        const uint64_t base = reinterpret_cast<uint64_t>(h);
        modules.emplace_back(base, base + nt->OptionalHeader.SizeOfImage);
        char name[MAX_PATH] = {};
        GetModuleFileNameA(h, name, MAX_PATH);
        const char* leaf = name;
        for (const char* p = name; *p != 0; ++p) {
            if (*p == '\\' || *p == '/') leaf = p + 1;
        }
        std::fprintf(f, "module %llx %s\n", static_cast<unsigned long long>(base), leaf);
        return base;
    };
    for (size_t i = 0; i < count * kDepth; ++i) {
        if (samples[i] != 0) module_of(samples[i]);
    }
    std::fprintf(f, "samples %zu seconds %.1f\n", count, length_s);
    for (size_t i = 0; i < count; ++i) {
        for (int d = 0; d < kDepth && samples[i * kDepth + d] != 0; ++d) {
            const uint64_t a = samples[i * kDepth + d];
            const uint64_t base = module_of(a);
            std::fprintf(f, "%s%llx+%llx", d == 0 ? "" : " ", static_cast<unsigned long long>(base),
                         static_cast<unsigned long long>(a - base));
        }
        std::fputc('\n', f);
    }
    std::fclose(f);
    REXLOG_WARN("rl_profile: {} samples written to {}", count, path);
}

}  // namespace

void OnFrameThread() {
    static const char* text = std::getenv("RL_PROFILE");
    if (text == nullptr || g_started.exchange(true)) return;
    double start_s = 60.0, length_s = 20.0;
    if (std::sscanf(text, "%lf,%lf", &start_s, &length_s) < 1) return;
    if (start_s < 0.0 || length_s <= 0.0 || length_s > 600.0) return;
    HANDLE thread = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0)) {
        return;
    }
    std::thread(Run, thread, start_s, length_s).detach();
}

}  // namespace rl_profile

#else

namespace rl_profile {
void OnFrameThread() {}
}  // namespace rl_profile

#endif
