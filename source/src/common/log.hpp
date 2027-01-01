// Neural Rendering VR - GPL-3.0-or-later
#pragma once
#include <cstdarg>

namespace nvr {
const char* AppVersion(); // "build 001" (app_version.cpp)
const wchar_t* AppVersionW();
int AppVersionNo(); // 1
// Log file: %LOCALAPPDATA%\PSVR2Clarity\logs\<tag>-<exe>.log (truncated per run).
void LogInit(const char* tag);
void LogEnable(bool on);
// Logs serious CPU exceptions (access violations etc.) in this process: the
// faulting module + offset and likely callers. A crash then leaves a trace in
// the log. Some games raise and handle such exceptions on purpose, so at most
// a few are logged; only first-chance information is available.
void InstallCrashLog();
// (4.7.1) the process is ending (DllMain's process detach): its other threads are gone - one of them may have been
// stopped inside Log, holding its lock. Log does nothing from then on (no wait at exit: a game that would not close).
void LogProcessExiting();
void Log(const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
// Rate-limited: at most `every_n`-th call with the same key is printed.
#define NVR_LOG_ONCE(...) do { static bool once_ = false; if (!once_) { once_ = true; ::nvr::Log(__VA_ARGS__); } } while (0)
} // namespace nvr
