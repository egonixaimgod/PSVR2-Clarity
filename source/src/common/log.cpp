// Neural Rendering VR - GPL-3.0-or-later
#include "log.hpp"
#include "settings.hpp"
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <vector>
#include <share.h>
#include <cstring>
#include <mutex>
#include <atomic>
#include <psapi.h>

namespace nvr {

static std::mutex g_log_mutex;
static FILE* g_log = nullptr;
static bool g_enabled = true;

// Of one program's old logs (their names sort by date) the newest `n` stay
static void KeepNewest(const std::wstring& dir, const std::wstring& base, size_t n) {
    std::vector<std::wstring> all;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((base + L"_*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do all.push_back(fd.cFileName); while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(all.begin(), all.end());
    for (size_t i = 0; i + n <= all.size(); ++i) DeleteFileW((dir + L"\\" + all[i]).c_str());
}

void LogInit(const char* tag) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log) return;
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* name = wcsrchr(exe, L'\\');
    name = name ? name + 1 : exe;
    std::wstring base = LogDir() + L"\\" + Utf8ToWide(tag) + L"-" + name;
    std::wstring path = base + L".log";
    // the runs before are kept in logs\regi, named after when they ended
    std::wstring kept;
    WIN32_FILE_ATTRIBUTE_DATA was{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &was)) {
        const std::wstring dir = LogDir() + L"\\regi";
        CreateDirectoryW(dir.c_str(), nullptr);
        FILETIME lf;
        SYSTEMTIME e;
        FileTimeToLocalFileTime(&was.ftLastWriteTime, &lf);
        FileTimeToSystemTime(&lf, &e);
        wchar_t when[40];
        swprintf(when, 40, L"_%04d-%02d-%02d_%02d-%02d-%02d.log", e.wYear, e.wMonth, e.wDay, e.wHour, e.wMinute, e.wSecond);
        kept = dir + L"\\" + Utf8ToWide(tag) + L"-" + name;
        KeepNewest(dir, kept, 60);
        kept += when;
    }
    if (!kept.empty() && !MoveFileExW(path.c_str(), kept.c_str(), MOVEFILE_REPLACE_EXISTING) &&
        GetLastError() == ERROR_SHARING_VIOLATION) {
        // another process of the same name is still writing it (games that
        // restart themselves, launchers): use a log of our own
        wchar_t pid[32];
        swprintf(pid, 32, L"-%lu", GetCurrentProcessId());
        path = base + pid + L".log";
    }
    g_log = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
    if (g_log) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(g_log, APP_NAME " %s %s log, %04d-%02d-%02d %02d:%02d:%02d, pid %lu\n", AppVersion(), tag, t.wYear, t.wMonth, t.wDay,
                t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId());
        fflush(g_log);
    }
}

void LogEnable(bool on) { g_enabled = on; }
static std::atomic<bool> g_exiting{false};
void LogProcessExiting() { g_exiting = true; }

void Log(const char* fmt, ...) {
    if (!g_enabled || g_exiting.load(std::memory_order_relaxed)) return;
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    OutputDebugStringA("[" APP_ID "] ");
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (!g_log) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, buf);
    fflush(g_log);
}


// ---- crash trace ---------------------------------------------------------------
static void Where(const void* addr, char* out, size_t n) {
    HMODULE m = nullptr;
    if (addr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)addr, &m) && m) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(m, path, MAX_PATH);
        const wchar_t* name = wcsrchr(path, L'\\');
        snprintf(out, n, "%ls+0x%llX", name ? name + 1 : path, (unsigned long long)((const char*)addr - (const char*)m));
    } else {
        snprintf(out, n, "0x%p", addr);
    }
}

static bool Executable(const void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || mbi.Type != MEM_IMAGE) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

static bool OurModule(const char* where) { return strncmp(where, APP_ID, sizeof(APP_ID) - 1) == 0; }

static LONG CALLBACK CrashHandler(EXCEPTION_POINTERS* ep) {
    static std::atomic<int> ours{0}, others{0};
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_PRIV_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_IN_PAGE_ERROR &&
        code != 0xC0000374 /* heap corruption */)
        return EXCEPTION_CONTINUE_SEARCH;
    if (ours.load() >= 6 && others.load() >= 3) return EXCEPTION_CONTINUE_SEARCH;
    if (code == EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH; // no stack left to format on
    // (4.7.1) a fault at an address logged already (a mod probing memory, e.g. UEVR's scans: handled by itself) is
    // not logged again - it used up the lines before, and the stop that mattered was not logged (your FF7 log)
    {
        static void* seen[8] = {};
        static std::atomic<int> seen_n{0};
        void* a = ep->ExceptionRecord->ExceptionAddress;
        for (void* x : seen) if (x == a) return EXCEPTION_CONTINUE_SEARCH;
        seen[seen_n.fetch_add(1) & 7] = a;
    }
    char where[300], line[1400];
    Where(ep->ExceptionRecord->ExceptionAddress, where, sizeof where);
    bool involved = OurModule(where);
    bool strong = involved; // (our code at the fault or among its nearest callers: a stop of ours - see crash_guard.hpp)
    int len = snprintf(line, sizeof line, "exception 0x%08lX at %s", code, where);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        len += snprintf(line + len, sizeof line - len, " (%s 0x%llX)",
                        ep->ExceptionRecord->ExceptionInformation[0] == 0 ? "reading"
                        : ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "writing" : "executing",
                        (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    // likely callers: return addresses on the stack that point into code
#ifdef _WIN64
    const uintptr_t* sp = (const uintptr_t*)ep->ContextRecord->Rsp;
#else
    const uintptr_t* sp = (const uintptr_t*)ep->ContextRecord->Esp;
#endif
    len += snprintf(line + len, sizeof line - len, "; stack:");
    int found = 0;
    for (int i = 0; i < 512 && found < 10 && len < (int)sizeof line - 120; ++i) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(sp + i, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || !(mbi.Protect & (PAGE_READWRITE | PAGE_READONLY))) break;
        const void* v = (const void*)sp[i];
        if (!Executable(v)) continue;
        Where(v, where, sizeof where);
        involved |= OurModule(where);
        if (found < 6) strong |= OurModule(where);
        len += snprintf(line + len, sizeof line - len, " %s", where);
        ++found;
    }
    std::atomic<int>& budget = involved ? ours : others;
    if (budget.fetch_add(1) >= (involved ? 6 : 3)) return EXCEPTION_CONTINUE_SEARCH;
    if (!g_log_mutex.try_lock()) return EXCEPTION_CONTINUE_SEARCH; // the log itself is busy (maybe this thread)
    if (g_log) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(g_log, "%02d:%02d:%02d.%03d %s (first chance%s)\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, line,
                involved ? ", " APP_NAME " involved" : " - the game may handle it");
        fflush(g_log);
    }
    g_log_mutex.unlock();
    return EXCEPTION_CONTINUE_SEARCH;
}

// (4.7.1) an exception nobody handled: the game stops - always logged (a vectored handler sees it only as "first
// chance", maybe after its lines were used up)
static LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = nullptr;
static LONG WINAPI LastFilter(EXCEPTION_POINTERS* ep) {
    static std::atomic<int> n{0};
    if (n.fetch_add(1) < 2 && g_log_mutex.try_lock()) {
        if (g_log) {
            char where[300];
            Where(ep->ExceptionRecord->ExceptionAddress, where, sizeof where);
            SYSTEMTIME t;
            GetLocalTime(&t);
            fprintf(g_log, "%02d:%02d:%02d.%03d exception 0x%08lX at %s NOT handled - the game stops\n", t.wHour, t.wMinute, t.wSecond,
                    t.wMilliseconds, ep->ExceptionRecord->ExceptionCode, where);
            fflush(g_log);
        }
        g_log_mutex.unlock();
    }
    return g_prev_filter ? g_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

void InstallCrashLog() {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;
    AddVectoredExceptionHandler(0, &CrashHandler);
    g_prev_filter = SetUnhandledExceptionFilter(&LastFilter);
}

} // namespace nvr
