// PSVR2 Clarity - GPL-3.0-or-later
// "DLL-ek" page: every file the program needs - is it there, is it NVIDIA's own (signature), is it the newest - and
// one button that fetches what is missing. DLSS, Ray Reconstruction and Frame Generation come from NVIDIA's own
// GitHub (github.com/NVIDIA/DLSS), RTX Super Resolution from NVIDIA's own package server (pypi.nvidia.com, the
// nvidia-vfx package: only that one file is fetched out of it); the PSVR2 Toolkit from its makers' release. NVIDIA does not publish the DLSS 5
// file on its own: it is looked for in the games on this computer, or picked by hand.
#pragma once
#include <windows.h>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace nvr::dll {

enum Id : int { kNr = 0, kSr, kRr, kFg, kVsr, kToolkit, kOwn, kCount };
enum class State : int { Unknown, Ok, Old, Missing, Bad, NotNeeded };

struct Row {
    const wchar_t* name = L"";
    const wchar_t* file = L"";
    State state = State::Unknown;
    std::wstring path, version, note;
    int progress = -1; // 0..100 while it is being fetched
};

// The paths the settings hold now (empty: not set)
struct Paths { std::wstring nr, sr, rr, fg, vsr; };

class Checker {
public:
    explicit Checker(HWND notify) : hwnd_(notify) {}
    Row Get(int id);
    bool Busy() const { return busy_ != 0; }
    std::wstring Latest();          // the newest DLSS version NVIDIA has out ("310.9.16"), empty: not asked yet
    std::wstring Error();           // why the last action did not work
    // All of these work on a thread of their own and post kChanged to the window.
    void Check(const Paths& p, bool online); // online: also asks NVIDIA's GitHub for the newest version
    void Fetch(const Paths& p, int id);      // one file (kNr: looks for it on this computer), -1: everything missing or old
    void Take(const Paths& p, const std::wstring& file); // the DLSS 5 file picked by hand
    void RemoveToolkit(const Paths& p);      // Sony's own driver back
    Paths Found();                           // what the settings should hold after the last action
private:
    HWND hwnd_;
    std::mutex m_;
    Row rows_[kCount];
    Paths found_;
    std::wstring latest_, error_;
    std::wstring vfx_; // the newest nvidia-vfx package NVIDIA has out ("0.2.1.0")
    std::wstring nr_here_; // the newest DLSS 5 version in the games here (only the working thread uses it)
    volatile LONG busy_ = 0;
    void Run(std::function<void()> fn);
    void Post();
    void LocalCheck(Paths p);
    bool AskLatest();
    void FetchNvidia(int id);
    void FetchVsr();
    void FindNr();
    std::wstring NewestNrHere(std::wstring& version);
    bool Adopt(int id, const std::wstring& from, bool move);
    void Progress(int id, int pct);
    void Fail(const std::wstring& why);
};
constexpr UINT kChanged = WM_APP + 31;

// ---- the parts (also used by the tests)
bool SignedBy(const std::wstring& file, const wchar_t* company); // a valid Authenticode signature of that company
std::string Sha256(const std::wstring& file);
std::string GitBlobSha1(const std::wstring& file);
std::string JsonText(const std::string& json, const char* key, size_t from = 0); // "key": "value" after `from`
bool Download(const std::wstring& url, const std::wstring& to, const std::function<void(int)>& progress, std::string* text = nullptr,
              const wchar_t* range = nullptr); // range: only these bytes of it ("100-200", "-65536": the last ones), into text
bool Inflate(const uint8_t* in, size_t n, std::string& out, size_t size); // a zip entry's "deflate" data
bool InstallToolkitFile(const std::wstring& dir, const std::wstring& dll, std::wstring& error);
bool RemoveToolkitFile(const std::wstring& dir, std::wstring& error);
int CompareVersions(const std::wstring& a, const std::wstring& b);

} // namespace nvr::dll
