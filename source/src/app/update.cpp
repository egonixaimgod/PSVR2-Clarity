// PSVR2 Clarity - GPL-3.0-or-later
#include "update.hpp"
#include "dll_check.hpp"
#include "install_state.hpp"
#include "../common/log.hpp"
#include "../common/settings.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>

namespace nvr::update {

namespace fs = std::filesystem;

namespace {
constexpr wchar_t kLatest[] = L"https://api.github.com/repos/" APP_WIDE(APP_REPO) L"/releases/latest";
constexpr wchar_t kOld[] = L".regi";

std::wstring DownloadDir() { return DataDir() + L"\\frissites"; }
std::wstring StageDir() { return install::ExeDir() + L"\\frissites.uj"; } // (on the program's own drive: the files are only renamed)
void RemoveTree(const std::wstring& dir) { std::error_code e; fs::remove_all(fs::path(dir), e); }

uint32_t U32(const std::string& s, size_t i) { uint32_t v = 0; if (i + 4 <= s.size()) memcpy(&v, s.data() + i, 4); return v; }
uint32_t U16(const std::string& s, size_t i) { uint16_t v = 0; if (i + 2 <= s.size()) memcpy(&v, s.data() + i, 2); return v; }
uint32_t Crc32(const std::string& s) {
    uint32_t c = ~0u;
    for (const unsigned char b : s) {
        c ^= b;
        for (int i = 0; i < 8; ++i) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}
bool ReadAll(const std::wstring& file, std::string& out) {
    FILE* f = _wfopen(file.c_str(), L"rb");
    if (!f) return false;
    std::vector<char> b(1 << 18);
    while (size_t n = fread(b.data(), 1, b.size(), f)) out.append(b.data(), n);
    const bool ok = !ferror(f);
    fclose(f);
    return ok;
}
bool WriteAll(const std::wstring& file, const std::string& data) {
    std::error_code e;
    fs::create_directories(fs::path(file).parent_path(), e);
    FILE* f = _wfopen(file.c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    return fclose(f) == 0 && ok;
}
bool EndsWith(const std::wstring& s, const wchar_t* e) {
    const size_t n = wcslen(e);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, e) == 0;
}
// a name the old file can get: an earlier one may still be in use by a game that has not been closed since
std::wstring OldName(const std::wstring& file) {
    for (int i = 1; i < 100; ++i) {
        const std::wstring n = file + kOld + (i > 1 ? std::to_wstring(i) : L"");
        if (!install::FileExists(n) || DeleteFileW(n.c_str())) return n;
    }
    return file + kOld;
}
} // namespace

bool ParseRelease(const std::string& j, int& build, std::string& sha) {
    const std::string tag = dll::JsonText(j, "tag_name");
    if (tag.size() < 7 || tag.size() > 12 || tag.compare(0, 6, "build-") != 0 || tag.find_first_not_of("0123456789", 6) != std::string::npos) return false;
    const size_t a = j.find("\"" APP_ID ".zip\"");
    if (a == std::string::npos) return false;
    const std::string d = dll::JsonText(j, "digest", a);
    if (d.size() != 71 || d.compare(0, 7, "sha256:") != 0 || d.find_first_not_of("0123456789abcdef", 7) != std::string::npos) return false;
    build = atoi(tag.c_str() + 6);
    sha = d.substr(7);
    return true;
}

bool Unzip(const std::string& z, const std::wstring& to, std::vector<std::wstring>& files) {
    files.clear();
    const size_t end = z.rfind("PK\5\6");
    if (end == std::string::npos || end + 22 > z.size()) return false;
    size_t at = U32(z, end + 16), total = 0;
    const std::string root = APP_ID "/";
    for (uint32_t i = 0, n = U16(z, end + 10); i < n; ++i) {
        if (U32(z, at) != 0x02014b50) return false;
        const uint32_t method = U16(z, at + 10), crc = U32(z, at + 16), packed = U32(z, at + 20), size = U32(z, at + 24), name_n = U16(z, at + 28), local = U32(z, at + 42);
        if (at + 46 + name_n > z.size()) return false;
        std::string name = z.substr(at + 46, name_n);
        at += 46 + name_n + U16(z, at + 30) + U16(z, at + 32);
        // only the program's own folder, and nothing that could lead out of it
        if (name.compare(0, root.size(), root) != 0 || name.find("..") != std::string::npos || name.find_first_of(":\\*?\"<>|") != std::string::npos || name.find("//") != std::string::npos) return false;
        name.erase(0, root.size());
        if (name.empty() || name.back() == '/') continue;
        const size_t data = (size_t)local + 30 + U16(z, (size_t)local + 26) + U16(z, (size_t)local + 28);
        total += size;
        if (U32(z, local) != 0x04034b50 || data + packed > z.size() || total > 512u << 20) return false;
        std::string out;
        if (method == 0 && packed == size) out = z.substr(data, size);
        else if (method != 8 || !dll::Inflate((const uint8_t*)z.data() + data, packed, out, size)) return false;
        if (Crc32(out) != crc) return false;
        std::wstring w = Utf8ToWide(name);
        std::replace(w.begin(), w.end(), L'/', L'\\');
        if (!WriteAll(to + L"\\" + w, out)) return false;
        files.push_back(w);
    }
    return !files.empty();
}

bool Complete(const std::wstring& dir, const std::vector<std::wstring>& files, int build) {
    for (const wchar_t* need : {APP_ID_W L".exe", L"layer\\" APP_ID_W L"_XR.dll", L"layer\\" APP_ID_W L"_XR.json", L"hook\\" APP_ID_W L"_Hook.dll", L"engine\\" APP_ID_W L"_Engine.exe"})
        if (std::find(files.begin(), files.end(), need) == files.end()) return false;
    for (const std::wstring& f : files) {
        if (!EndsWith(f, L".exe") && !EndsWith(f, L".dll")) continue;
        char mz[2] = {};
        if (FILE* h = _wfopen((dir + L"\\" + f).c_str(), L"rb")) { fread(mz, 1, 2, h); fclose(h); }
        if (mz[0] != 'M' || mz[1] != 'Z') return false;
    }
    return install::FileVersion(dir + L"\\" APP_ID_W L".exe") == std::to_wstring(build) + L".0.0.0";
}

bool SwapFiles(const std::wstring& from, const std::wstring& to, std::vector<std::wstring> files) {
    // the program itself last: whatever happens before it, the old one can still be started
    std::stable_partition(files.begin(), files.end(), [](const std::wstring& f) { return _wcsicmp(f.c_str(), APP_ID_W L".exe") != 0; });
    struct Done { std::wstring now, old, back; };
    std::vector<Done> done;
    bool ok = true;
    for (const std::wstring& f : files) {
        Done d{to + L"\\" + f, L"", from + L"\\" + f};
        std::error_code e;
        fs::create_directories(fs::path(d.now).parent_path(), e);
        if (install::FileExists(d.now)) {
            const std::wstring old = OldName(d.now);
            if (!MoveFileExW(d.now.c_str(), old.c_str(), 0)) { Log("update: %ls cannot be renamed (%lu)", f.c_str(), GetLastError()); ok = false; break; }
            d.old = old;
        }
        done.push_back(d);
        if (!MoveFileExW(d.back.c_str(), d.now.c_str(), 0)) { Log("update: the new %ls cannot be put in place (%lu)", f.c_str(), GetLastError()); ok = false; break; }
    }
    if (ok) return true;
    for (auto d = done.rbegin(); d != done.rend(); ++d) { // everything back as it was
        if (install::FileExists(d->now)) MoveFileExW(d->now.c_str(), d->back.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (!d->old.empty() && !MoveFileExW(d->old.c_str(), d->now.c_str(), MOVEFILE_REPLACE_EXISTING)) Log("update: %ls could not be put back (%lu)", d->now.c_str(), GetLastError());
    }
    return false;
}

void CleanUp() {
    const std::wstring dir = install::ExeDir();
    for (const wchar_t* sub : {L"", L"\\layer", L"\\hook", L"\\engine", L"\\shaders"}) {
        WIN32_FIND_DATAW d;
        HANDLE h = FindFirstFileW((dir + sub + L"\\*" + kOld + L"*").c_str(), &d);
        if (h == INVALID_HANDLE_VALUE) continue;
        do if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((dir + sub + L"\\" + d.cFileName).c_str()); while (FindNextFileW(h, &d)); // (one still in use: next time)
        FindClose(h);
    }
    RemoveTree(StageDir());
    RemoveTree(DownloadDir());
}

// ---- the window's side
View Updater::Get() {
    std::lock_guard<std::mutex> l(m_);
    return v_;
}

void Updater::Set(const std::function<void(View&)>& f) {
    { std::lock_guard<std::mutex> l(m_); f(v_); }
    PostMessageW(hwnd_, kChanged, 0, 0);
}

void Updater::Fail(const std::wstring& why) {
    Log("update: %s", WideToUtf8(why).c_str());
    Set([&](View& v) { v.state = State::Failed; v.error = why; });
}

void Updater::Check(bool by_hand) {
    {
        std::lock_guard<std::mutex> l(m_);
        v_.by_hand |= by_hand;
        if (v_.state == State::Checking || v_.state == State::Fetching || v_.state == State::Ready) return;
        v_.state = State::Checking;
        v_.by_hand = by_hand;
        v_.error.clear();
    }
    std::thread([this] {
        std::string j, sha;
        int build = 0;
        if (!dll::Download(kLatest, L"", {}, &j)) return Fail(L"Nem értem el a GitHubot. Van internet?");
        if (!ParseRelease(j, build, sha)) return Fail(L"A GitHub mást válaszolt, mint amit vártam.");
        Log("update: the newest on GitHub is build %03d, this is %s", build, AppVersion());
        Set([&](View& v) { sha_ = sha; v.build = build; v.state = build > AppVersionNo() ? State::Found : State::None; });
    }).detach();
}

void Updater::Fetch() {
    int build;
    std::string sha;
    {
        std::lock_guard<std::mutex> l(m_);
        if (!v_.build || sha_.empty() || v_.state == State::Checking || v_.state == State::Fetching || v_.state == State::Ready) return;
        v_.state = State::Fetching;
        v_.progress = 0;
        v_.error.clear();
        build = v_.build;
        sha = sha_;
    }
    std::thread([this, build, sha] {
        wchar_t tag[32];
        swprintf(tag, 32, L"build-%03d", build);
        const std::wstring zip = DownloadDir() + L"\\" APP_ID_W L".zip", stage = StageDir();
        RemoveTree(stage);
        CreateDirectoryW(DownloadDir().c_str(), nullptr);
        if (!CreateDirectoryW(stage.c_str(), nullptr)) return Fail(L"Nem tudok a program mappájába írni, ezért nem tudom kicserélni.");
        if (!dll::Download(std::wstring(L"https://github.com/" APP_WIDE(APP_REPO) L"/releases/download/") + tag + L"/" APP_ID_W L".zip", zip,
                           [&](int p) { if (p != Get().progress) Set([&](View& v) { v.progress = p; }); })) return Fail(L"Nem sikerült letölteni. Van internet?");
        std::string data;
        std::vector<std::wstring> files;
        if (dll::Sha256(zip) != sha || !ReadAll(zip, data)) return Fail(L"A letöltött fájl sérült, ezért nem raktam fel. Próbáld újra.");
        if (!Unzip(data, stage, files) || !Complete(stage, files, build)) { RemoveTree(stage); return Fail(L"A letöltött csomag hibás, ezért nem raktam fel."); }
        Set([&](View& v) { files_ = files; v.state = State::Ready; });
    }).detach();
}

bool Updater::Swap() {
    const std::wstring dir = install::ExeDir(), stage = StageDir();
    if (!SwapFiles(stage, dir, files_)) {
        RemoveTree(stage);
        Fail(L"Nem tudtam kicserélni a fájlokat, a régi program maradt. Zárd be a VR játékokat, és próbáld újra.");
        return false;
    }
    // compiled shaders only the old build used
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((dir + L"\\shaders\\*.cso").c_str(), &d);
    if (h != INVALID_HANDLE_VALUE) {
        do if (std::find(files_.begin(), files_.end(), std::wstring(L"shaders\\") + d.cFileName) == files_.end()) DeleteFileW((dir + L"\\shaders\\" + d.cFileName).c_str()); while (FindNextFileW(h, &d));
        FindClose(h);
    }
    RemoveTree(stage);
    RemoveTree(DownloadDir());
    Log("update: build %03d is in place, starting it", v_.build);
    return true;
}

} // namespace nvr::update
