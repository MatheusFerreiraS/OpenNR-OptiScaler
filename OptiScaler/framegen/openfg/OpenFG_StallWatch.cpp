#include "pch.h"
#include "OpenFG_StallWatch.h"

#include <TlHelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace OpenFG::StallWatch
{
namespace
{

using Clock = std::chrono::steady_clock;

std::atomic<int64_t> s_start { 0 }; // steady clock ticks of the present running now, 0: none
std::atomic<DWORD> s_tid { 0 };
std::atomic<uint64_t> s_seq { 0 };
std::once_flag s_started;

constexpr int MaxFrames = 32;
constexpr size_t MaxThreads = 256;

struct Stack
{
    DWORD tid = 0;
    int count = 0;
    DWORD64 pc[MaxFrames] {};
};

// No allocation and no lock of ours between SuspendThread and ResumeThread (the thread may hold the heap's)
int Walk(CONTEXT* ctx, DWORD64* pcs, int max)
{
    int n = 0;

    __try
    {
        while (n < max && ctx->Rip != 0)
        {
            pcs[n++] = ctx->Rip;
            DWORD64 base = 0;
            auto* fe = RtlLookupFunctionEntry(ctx->Rip, &base, nullptr);

            if (fe == nullptr)
            {
                ctx->Rip = *reinterpret_cast<DWORD64*>(ctx->Rsp);
                ctx->Rsp += 8;
            }
            else
            {
                PVOID handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx->Rip, fe, ctx, &handlerData, &establisher, nullptr);
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }

    return n;
}

constexpr size_t StackCopyMax = 256 * 1024;

size_t CopyStack(const BYTE* from, BYTE* to, size_t size)
{
    __try
    {
        memcpy(to, from, size);
        return size;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

// While the thread is suspended only its context and a copy of its stack are taken; the unwind runs on the copy after
// ResumeThread. RtlLookupFunctionEntry takes the loader's function table lock: with the thread suspended while it held
// it (a DLL being mapped) the lookup never returned and the game stayed frozen (stall_deadlock test: 6 of 20000
// captures of a thread loading DLLs, before)
void Capture(DWORD tid, Stack& out)
{
    static BYTE* copy = static_cast<BYTE*>(VirtualAlloc(nullptr, StackCopyMax, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    static std::mutex copyMutex; // the watch thread and the pacer's snapshots
    std::scoped_lock lock(copyMutex);
    out.tid = tid;
    out.count = 0;

    if (copy == nullptr)
        return;

    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);

    if (th == nullptr)
        return;

    alignas(16) CONTEXT ctx {};
    ctx.ContextFlags = CONTEXT_FULL;
    size_t size = 0;

    if (SuspendThread(th) != (DWORD) -1)
    {
        MEMORY_BASIC_INFORMATION mbi {};

        if (GetThreadContext(th, &ctx) &&
            VirtualQuery(reinterpret_cast<void*>(ctx.Rsp), &mbi, sizeof(mbi)) == sizeof(mbi))
        {
            const DWORD64 top = reinterpret_cast<DWORD64>(mbi.BaseAddress) + mbi.RegionSize;
            size = CopyStack(reinterpret_cast<const BYTE*>(ctx.Rsp), copy,
                             (size_t) std::min<DWORD64>(top - ctx.Rsp, StackCopyMax));
        }

        ResumeThread(th);
    }

    CloseHandle(th);

    if (size < 8)
        return;

    // pointers into the original stack (frame pointers, saved stack pointers) point into the copy
    const DWORD64 lo = ctx.Rsp, hi = ctx.Rsp + size, delta = reinterpret_cast<DWORD64>(copy) - lo;
    auto move = [&](DWORD64& v)
    {
        if (v >= lo && v < hi)
            v += delta;
    };

    for (DWORD64* r : { &ctx.Rax, &ctx.Rbx, &ctx.Rcx, &ctx.Rdx, &ctx.Rsi, &ctx.Rdi, &ctx.Rbp, &ctx.Rsp, &ctx.R8,
                        &ctx.R9, &ctx.R10, &ctx.R11, &ctx.R12, &ctx.R13, &ctx.R14, &ctx.R15 })
        move(*r);

    for (size_t o = 0; o + 8 <= size; o += 8)
        move(*reinterpret_cast<DWORD64*>(copy + o));

    out.count = Walk(&ctx, out.pc, MaxFrames);
}

std::string ExportNear(HMODULE module, DWORD64 offset)
{
    auto* base = reinterpret_cast<const uint8_t*>(module);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);

    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return {};

    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];

    if (dir.VirtualAddress == 0 || dir.Size == 0)
        return {};

    auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto* functions = reinterpret_cast<const DWORD*>(base + exp->AddressOfFunctions);
    auto* names = reinterpret_cast<const DWORD*>(base + exp->AddressOfNames);
    auto* ordinals = reinterpret_cast<const WORD*>(base + exp->AddressOfNameOrdinals);

    const char* best = nullptr;
    DWORD bestRva = 0;

    for (DWORD i = 0; i < exp->NumberOfNames; ++i)
    {
        const DWORD rva = functions[ordinals[i]];

        if (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size)
            continue; // forwarded

        if (rva <= offset && rva >= bestRva)
        {
            bestRva = rva;
            best = reinterpret_cast<const char*>(base + names[i]);
        }
    }

    if (best == nullptr)
        return {};

    return std::format("{}+{:X}", best, offset - bestRva);
}

struct Described
{
    std::string text;
    bool interesting = false;
};

Described Describe(DWORD64 pc)
{
    HMODULE module = nullptr;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(pc), &module))
        return { std::format("{:X}", pc), false };

    wchar_t path[MAX_PATH] {};
    GetModuleFileNameW(module, path, MAX_PATH);
    std::wstring p(path);
    // folder + file: the game's dxgi.dll (OptiScaler) and System32's apart
    auto last = p.find_last_of(L"\\/");
    auto prev = last == std::wstring::npos || last == 0 ? std::wstring::npos : p.find_last_of(L"\\/", last - 1);
    std::string name = wstring_to_string(prev == std::wstring::npos ? p : p.substr(prev + 1));
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char) std::tolower(c); });

    const DWORD64 offset = pc - reinterpret_cast<DWORD64>(module);
    const auto exp = ExportNear(module, offset);
    const bool interesting = lower.find("sl.") != std::string::npos || lower.find("dxgi") != std::string::npos ||
                             lower.find("d3d12") != std::string::npos || lower.find("amdx") != std::string::npos ||
                             lower.find("nvngx") != std::string::npos || lower.find("gameoverlay") != std::string::npos ||
                             lower.find("reshade") != std::string::npos || lower.find("openfg") != std::string::npos ||
                             lower.find("optiscaler") != std::string::npos || lower.find("amdanti") != std::string::npos;

    return { exp.empty() ? std::format("{}+{:X}", name, offset) : std::format("{}+{:X} ({})", name, offset, exp),
             interesting };
}

std::string ThreadName(DWORD tid)
{
    std::string result;
    HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);

    if (th != nullptr)
    {
        PWSTR desc = nullptr;

        if (SUCCEEDED(GetThreadDescription(th, &desc)) && desc != nullptr)
        {
            result = wstring_to_string(desc);
            LocalFree(desc);
        }

        CloseHandle(th);
    }

    return result;
}

void Log(const Stack& s, const char* what, bool onlyInteresting)
{
    std::string line;
    bool interesting = false;

    for (int i = 0; i < s.count; ++i)
    {
        auto d = Describe(s.pc[i]);
        interesting |= d.interesting;
        line += (i ? " | " : "") + d.text;
    }

    if (onlyInteresting && !interesting)
        return;

    LOG_WARN("OpenFG stall: thread {} '{}' {}: {}", s.tid, ThreadName(s.tid), what, line);
}

void Report(DWORD stuck, double ms, bool everyone)
{
    if (stuck != 0)
        LOG_WARN("OpenFG stall: a Present on thread {} has been running {:.0f} ms, call stacks follow{}", stuck, ms,
             everyone ? " (that thread, then the other threads in swapchain / Streamline / driver modules)" : "");

    if (stuck != 0)
    {
        Stack mine;
        Capture(stuck, mine);
        Log(mine, "(the present)", false);
    }

    if (!everyone)
        return;

    std::vector<DWORD> tids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);

    if (snap != INVALID_HANDLE_VALUE)
    {
        THREADENTRY32 te { sizeof(te) };
        const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();

        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
            if (te.th32OwnerProcessID == pid && te.th32ThreadID != self && te.th32ThreadID != stuck)
                tids.push_back(te.th32ThreadID);

        CloseHandle(snap);
    }

    if (tids.size() > MaxThreads)
        tids.resize(MaxThreads);

    // all stacks first (each thread stopped only for its own walk), then the names
    std::vector<Stack> stacks(tids.size());

    for (size_t i = 0; i < tids.size(); ++i)
        Capture(tids[i], stacks[i]);

    for (auto& s : stacks)
        Log(s, "", true);
}

void Watch()
{
    SetThreadDescription(GetCurrentThread(), L"OpenFG stall watch");
    uint64_t reportedSeq = 0;
    bool second = false;
    int reports = 0;
    auto lastReport = Clock::now() - std::chrono::hours(1);

    for (;;)
    {
        Sleep(5);
        const int64_t start = s_start.load();

        if (start == 0)
            continue;

        const uint64_t seq = s_seq.load();
        const double ms = std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch() -
                                                                     Clock::duration(start))
                              .count();

        if (ms > 35.0 && seq != reportedSeq) // 35: the ~40 ms first presents after a resize get their stacks too
        {
            reportedSeq = seq;
            second = false;

            if (reports < 6 || Clock::now() - lastReport > std::chrono::seconds(60))
            {
                ++reports;
                lastReport = Clock::now();
                Report(s_tid.load(), ms, true);
                second = true;
            }
        }
        else if (second && ms > 150.0 && seq == reportedSeq && s_start.load() == start)
        {
            second = false;
            Report(s_tid.load(), ms, false);
        }
    }
}

} // namespace

void Begin()
{
    std::call_once(s_started, [] { std::thread(Watch).detach(); });
    s_tid = GetCurrentThreadId();
    ++s_seq;
    s_start = Clock::now().time_since_epoch().count();
}

void End() { s_start = 0; }

void Snapshot(const char* why)
{
    static std::mutex m;
    static int count = 0;
    static auto last = Clock::now() - std::chrono::hours(1);
    std::scoped_lock lock(m);

    if (count >= 6 && Clock::now() - last < std::chrono::seconds(60))
        return;

    ++count;
    last = Clock::now();
    LOG_WARN("OpenFG stall: {} (thread {}), call stacks of the threads in swapchain / Streamline / driver modules follow",
             why, GetCurrentThreadId());
    Report(0, 0.0, true);
}

} // namespace OpenFG::StallWatch
