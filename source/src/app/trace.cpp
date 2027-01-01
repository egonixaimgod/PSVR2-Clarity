// PSVR2 Clarity - GPL-3.0-or-later
#include "trace.hpp"
#include "../common/log.hpp"
#include "../common/settings.hpp"
#include "../common/status.hpp"
#include <cstdio>
#include <cstring>
#include <string>

namespace nvr {
namespace {

// NVIDIA's management library (nvml.dll comes with the driver)
struct Nvml {
    using Dev = void*;
    struct Util { unsigned gpu, memory; };
    struct Mem { unsigned long long total, free, used; };
    HMODULE m = nullptr;
    Dev dev = nullptr;
    int (*util)(Dev, Util*) = nullptr;
    int (*mem)(Dev, Mem*) = nullptr;
    int (*temp)(Dev, int, unsigned*) = nullptr;
    int (*power)(Dev, unsigned*) = nullptr;
    int (*clock)(Dev, int, unsigned*) = nullptr;
    int (*why)(Dev, unsigned long long*) = nullptr;
    template <class F> void Get(F& f, const char* n) { f = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(m, n))); }
    void Open() {
        m = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) { Log("computer: no NVIDIA driver library (nvml.dll) - the graphics card's load is not logged"); return; }
        int (*init)() = nullptr;
        int (*at)(unsigned, Dev*) = nullptr;
        int (*count)(unsigned*) = nullptr;
        int (*name)(Dev, char*, unsigned) = nullptr;
        int (*driver)(char*, unsigned) = nullptr;
        Get(init, "nvmlInit_v2"); Get(at, "nvmlDeviceGetHandleByIndex_v2"); Get(count, "nvmlDeviceGetCount_v2"); Get(name, "nvmlDeviceGetName");
        Get(driver, "nvmlSystemGetDriverVersion"); Get(util, "nvmlDeviceGetUtilizationRates"); Get(mem, "nvmlDeviceGetMemoryInfo");
        Get(temp, "nvmlDeviceGetTemperature"); Get(power, "nvmlDeviceGetPowerUsage"); Get(clock, "nvmlDeviceGetClockInfo");
        Get(why, "nvmlDeviceGetCurrentClocksThrottleReasons");
        unsigned n = 0;
        if (!init || !at || init() != 0) { Log("computer: NVIDIA's driver library did not start"); return; }
        if (count) count(&n);
        if (at(0, &dev) != 0) dev = nullptr;
        char nm[96] = "?", dr[96] = "?";
        Mem mi{};
        if (dev && name) name(dev, nm, sizeof nm);
        if (driver) driver(dr, sizeof dr);
        if (dev && mem) mem(dev, &mi);
        Log("computer: %s, %llu MB, driver %s%s", nm, mi.total >> 20, dr, n > 1 ? " (more than one NVIDIA card: the first is logged)" : "");
    }
    void Text(char* out, size_t n) const {
        Util u{}; Mem mi{};
        unsigned t = 0, p = 0, c = 0;
        unsigned long long w = 0;
        if (!dev || !util || util(dev, &u) != 0) { snprintf(out, n, "graphics card: no data"); return; }
        if (mem) mem(dev, &mi);
        if (temp) temp(dev, 0, &t);
        if (power) power(dev, &p);
        if (clock) clock(dev, 0, &c);
        if (why) why(dev, &w);
        snprintf(out, n, "graphics card %u %%, %llu of %llu MB, %u C, %u W, %u MHz%s%s", u.gpu, mi.used >> 20, mi.total >> 20, t, p / 1000, c,
                 w & 0x04 ? ", held back by its power limit" : "", w & (0x08 | 0x20 | 0x40) ? ", HELD BACK BY HEAT OR HARDWARE" : "");
    }
};

ULONGLONG T(const FILETIME& f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; }

void Computer() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{sizeof v};
    if (auto f = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) f(&v);
    char cpu[96] = "?";
    DWORD size = sizeof cpu - 1;
    RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString", RRF_RT_REG_SZ, nullptr, cpu, &size);
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    MEMORYSTATUSEX ms{sizeof ms};
    GlobalMemoryStatusEx(&ms);
    Log("computer: Windows %lu.%lu.%lu, %s, %lu threads, %llu MB memory", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber, cpu,
        si.dwNumberOfProcessors, ms.ullTotalPhys >> 20);
}

} // namespace

DWORD WINAPI TraceThread(void* quit_event) {
    HANDLE quit = (HANDLE)quit_event;
    LogInit("app");
    Computer();
    Nvml nv;
    nv.Open();
    StatusReader status;
    DWORD pid = 0;
    std::string exe;
    HANDLE proc = nullptr;
    ULONGLONG idle0 = 0, all0 = 0, game0 = 0, at0 = 0, next = 0;
    while (WaitForSingleObject(quit, 1000) == WAIT_TIMEOUT) {
        const StatusBlock* b = status.Get();
        const StatusSlot* g = nullptr;
        if (b) for (const StatusSlot& k : b->slots)
            if (k.pid && GetTickCount() - k.heartbeat < 3000 && (!g || k.fps > g->fps)) g = &k;
        const DWORD now_pid = g ? (DWORD)g->pid : 0;
        if (now_pid != pid) {
            if (pid) {
                DWORD code = 0;
                const bool ended = proc && WaitForSingleObject(proc, 0) == WAIT_OBJECT_0 && GetExitCodeProcess(proc, &code);
                if (ended) Log("game: %s (pid %lu) ended, exit code 0x%08lX%s", exe.c_str(), pid, code, code >= 0xC0000000u ? " - IT CRASHED" : "");
                else Log("game: %s (pid %lu) sends no more pictures", exe.c_str(), pid);
            }
            if (proc) { CloseHandle(proc); proc = nullptr; }
            pid = now_pid;
            if (pid) {
                exe = g->exe;
                proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
                Log("game: %s (pid %lu) runs in VR through %s, %s, %s", g->exe, pid, g->api, g->gfx, g->runtime);
                at0 = 0;
                next = GetTickCount64() + 2000;
            }
        }
        if (!pid || GetTickCount64() < next) continue;
        next = GetTickCount64() + 5000;
        FILETIME fi{}, fk{}, fu{}, c, e, pk{}, pu{}, t;
        GetSystemTimes(&fi, &fk, &fu);
        GetSystemTimeAsFileTime(&t);
        if (proc) GetProcessTimes(proc, &c, &e, &pk, &pu);
        const ULONGLONG idle = T(fi), all = T(fk) + T(fu), game = T(pk) + T(pu), at = T(t);
        MEMORYSTATUSEX ms{sizeof ms};
        GlobalMemoryStatusEx(&ms);
        char gpu[240];
        nv.Text(gpu, sizeof gpu);
        if (at0 && all > all0 && at > at0)
            Log("load: %s %.0f fps | %s | processor %.0f %%, the game uses %.1f cores | memory %llu of %llu MB", exe.c_str(), g->fps, gpu,
                100.0 - 100.0 * (double)(idle - idle0) / (double)(all - all0), (double)(game - game0) / (double)(at - at0),
                (ms.ullTotalPhys - ms.ullAvailPhys) >> 20, ms.ullTotalPhys >> 20);
        idle0 = idle; all0 = all; game0 = game; at0 = at;
    }
    if (proc) CloseHandle(proc);
    return 0;
}

} // namespace nvr
