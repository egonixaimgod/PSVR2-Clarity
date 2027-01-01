// PSVR2 Clarity - GPL-3.0-or-later
#include "dll_check.hpp"
#include "install_state.hpp"
#include "../common/log.hpp"
#include "../common/settings.hpp"
#include <algorithm>
#include <bcrypt.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <softpub.h>
#include <thread>
#include <tlhelp32.h>
#include <vector>
#include <wincrypt.h>
#include <winhttp.h>
#include <wintrust.h>

namespace nvr::dll {

namespace {
constexpr wchar_t kNvidia[] = L"NVIDIA Corporation";
constexpr wchar_t kNewestNr[] = L"310.9.16"; // the newest DLSS 5 file known (2026-10)
constexpr wchar_t kNewestVsr[] = L"1.8.4", kNewestVfx[] = L"0.2.1.0"; // RTX Super Resolution's, and the package it is in (2026-12)
constexpr wchar_t kVfxPage[] = L"https://pypi.nvidia.com/nvidia-vfx/";
constexpr wchar_t kToolkitFile[] = L"https://github.com/BnuuySolutions/PSVR2Toolkit/releases/download/v0.2.1/driver_playstation_vr2.dll";
constexpr char kToolkitSha[] = "019cd0fe20201ffe936e3d003425c75d76b1bdf5bd8bc1b684e3ecf8a9892018";
constexpr const wchar_t* kFiles[kCount] = {L"nvngx_dlssnr.dll", L"nvngx_dlss.dll", L"nvngx_dlssd.dll", L"nvngx_dlssg.dll", L"nvngx_vsr.dll",
                                           L"driver_playstation_vr2.dll", APP_ID_W L"_XR.dll, _Hook.dll, _Engine.exe"};
constexpr const wchar_t* kNames[kCount] = {L"DLSS 5", L"DLSS és DLAA", L"Ray Reconstruction", L"Frame generation", L"RTX Super Resolution",
                                           L"PSVR2 szemkövetés", L"A program saját fájljai"};

std::wstring Short(const std::wstring& v) { // "310.9.16.0" -> "310.9.16"
    return v.size() > 2 && v.compare(v.size() - 2, 2, L".0") == 0 && std::count(v.begin(), v.end(), L'.') == 3 ? v.substr(0, v.size() - 2) : v;
}
std::string Hash(const std::wstring& file, const wchar_t* alg, const std::string& head) {
    BCRYPT_ALG_HANDLE a = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    std::string out;
    HANDLE f = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    if (BCryptOpenAlgorithmProvider(&a, alg, nullptr, 0) == 0 && BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        if (!head.empty()) BCryptHashData(h, (PUCHAR)head.data(), (ULONG)head.size(), 0);
        std::vector<UCHAR> buf(1 << 20);
        DWORD got = 0;
        bool ok = true;
        while ((ok = ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) != 0) && got) BCryptHashData(h, buf.data(), got, 0);
        UCHAR d[32];
        DWORD len = 0, cb = 0;
        BCryptGetProperty(a, BCRYPT_HASH_LENGTH, (PUCHAR)&len, sizeof len, &cb, 0);
        if (ok && len <= 32 && BCryptFinishHash(h, d, len, 0) == 0)
            for (DWORD i = 0; i < len; ++i) { char b[3]; snprintf(b, 3, "%02x", d[i]); out += b; }
    }
    if (h) BCryptDestroyHash(h);
    if (a) BCryptCloseAlgorithmProvider(a, 0);
    CloseHandle(f);
    return out;
}
// "key": "value" after `from`
std::string JsonText(const std::string& j, const char* key, size_t from = 0) {
    const std::string k = std::string("\"") + key + "\"";
    size_t i = j.find(k, from);
    if (i == std::string::npos) return {};
    i = j.find('"', j.find(':', i + k.size()));
    const size_t e = i == std::string::npos ? i : j.find('"', i + 1);
    return e == std::string::npos ? std::string() : j.substr(i + 1, e - i - 1);
}
bool ProcessRuns(const wchar_t* exe) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e{sizeof e};
    bool hit = false;
    for (BOOL ok = Process32FirstW(s, &e); ok && !hit; ok = Process32NextW(s, &e)) hit = _wcsicmp(e.szExeFile, exe) == 0;
    CloseHandle(s);
    return hit;
}
void Look(const std::wstring& dir, int depth, std::vector<std::wstring>& hits) { // nvngx_dlssnr.dll under dir
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth > 0 && fd.cFileName[0] != L'.') Look(dir + L"\\" + fd.cFileName, depth - 1, hits);
        } else if (_wcsicmp(fd.cFileName, kFiles[kNr]) == 0) hits.push_back(dir + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
// The package an RTX Super Resolution file was taken from (kept next to it)
std::wstring VfxOf(const std::wstring& dll) {
    const std::wstring f = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"nvidia-vfx.txt";
    wchar_t b[64] = {};
    if (FILE* h = _wfopen(f.c_str(), L"rb")) { char c[64] = {}; fread(c, 1, 63, h); fclose(h); swscanf(Utf8ToWide(c).c_str(), L"%63ls", b); }
    return *b ? b : kNewestVfx;
}
uint32_t U32(const std::string& s, size_t i) { uint32_t v = 0; if (i + 4 <= s.size()) memcpy(&v, s.data() + i, 4); return v; }
uint32_t U16(const std::string& s, size_t i) { uint16_t v = 0; if (i + 2 <= s.size()) memcpy(&v, s.data() + i, 2); return v; }
} // namespace

int CompareVersions(const std::wstring& a, const std::wstring& b) {
    unsigned x[4] = {}, y[4] = {};
    swscanf(a.c_str(), L"%u.%u.%u.%u", &x[0], &x[1], &x[2], &x[3]);
    swscanf(b.c_str(), L"%u.%u.%u.%u", &y[0], &y[1], &y[2], &y[3]);
    for (int i = 0; i < 4; ++i) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

std::string Sha256(const std::wstring& file) { return Hash(file, BCRYPT_SHA256_ALGORITHM, {}); }

std::string GitBlobSha1(const std::wstring& file) { // git's name of a file: sha1("blob <size>\0" + content)
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a)) return {};
    std::string head = "blob " + std::to_string(((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow);
    head += '\0';
    return Hash(file, BCRYPT_SHA1_ALGORITHM, head);
}

bool SignedBy(const std::wstring& file, const wchar_t* company) {
    WINTRUST_FILE_INFO fi{};
    fi.cbStruct = sizeof fi;
    fi.pcwszFilePath = file.c_str();
    WINTRUST_DATA d{};
    d.cbStruct = sizeof d;
    d.dwUIChoice = WTD_UI_NONE;
    d.fdwRevocationChecks = WTD_REVOKE_NONE;
    d.dwUnionChoice = WTD_CHOICE_FILE;
    d.pFile = &fi;
    d.dwStateAction = WTD_STATEACTION_VERIFY;
    d.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    bool ok = false;
    if (WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &policy, &d) == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA* pd = WTHelperProvDataFromStateData(d.hWVTStateData);
        CRYPT_PROVIDER_SGNR* sg = pd ? WTHelperGetProvSignerFromChain(pd, 0, FALSE, 0) : nullptr;
        CRYPT_PROVIDER_CERT* ct = sg ? WTHelperGetProvCertFromChain(sg, 0) : nullptr;
        wchar_t name[256] = {};
        if (ct && ct->pCert) {
            char oid[] = szOID_ORGANIZATION_NAME;
            CertGetNameStringW(ct->pCert, CERT_NAME_ATTR_TYPE, 0, oid, name, 256);
        }
        ok = wcscmp(name, company) == 0;
    }
    d.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &policy, &d);
    return ok;
}

// GET over HTTPS (redirects followed): into a file, or into `text`
bool Download(const std::wstring& url, const std::wstring& to, const std::function<void(int)>& progress, std::string* text, const wchar_t* range) {
    HINTERNET s = WinHttpOpen(L"psvr2-clarity/5", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return false;
    WinHttpSetTimeouts(s, 8000, 8000, 15000, 30000);
    URL_COMPONENTS u{};
    u.dwStructSize = sizeof u;
    wchar_t host[256] = {}, path[2048] = {};
    u.lpszHostName = host; u.dwHostNameLength = 256;
    u.lpszUrlPath = path; u.dwUrlPathLength = 2048;
    bool ok = WinHttpCrackUrl(url.c_str(), 0, 0, &u) && u.nScheme == INTERNET_SCHEME_HTTPS;
    HINTERNET c = ok ? WinHttpConnect(s, host, u.nPort, 0) : nullptr;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (r && range) WinHttpAddRequestHeaders(r, (std::wstring(L"Range: bytes=") + range).c_str(), (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
    ok = r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr);
    DWORD status = 0, sz = sizeof status, total = 0;
    if (ok) WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
    sz = sizeof total;
    if (ok) WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &total, &sz, WINHTTP_NO_HEADER_INDEX);
    ok = ok && status == (range ? 206u : 200u);
    HANDLE f = INVALID_HANDLE_VALUE;
    if (ok && !text) ok = (f = CreateFileW(to.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr)) != INVALID_HANDLE_VALUE;
    uint64_t done = 0;
    std::vector<char> buf(1 << 18);
    while (ok) {
        DWORD got = 0, w = 0;
        if (!WinHttpReadData(r, buf.data(), (DWORD)buf.size(), &got)) { ok = false; break; }
        if (!got) break;
        done += got;
        if (text) { text->append(buf.data(), got); if (text->size() > (range ? 512u : 4u) << 20) ok = false; }
        else ok = WriteFile(f, buf.data(), got, &w, nullptr) && w == got;
        if (progress && total) progress((int)(done * 100 / total));
    }
    if (total && done != total) ok = false;
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    if (!ok && !text) DeleteFileW(to.c_str());
    return ok;
}

// RFC 1951. Each code table is a full one (15 bits): simple, and fast enough for 60 MB
bool Inflate(const uint8_t* in, size_t n, std::string& out, size_t size) {
    uint64_t bits = 0;
    int have = 0;
    size_t at = 0;
    auto need = [&](int c) { while (have < c) { bits |= (uint64_t)(at < n ? in[at] : 0) << have; ++at; have += 8; } };
    auto take = [&](int c) { need(c); const uint32_t v = (uint32_t)(bits & ((1ull << c) - 1)); bits >>= c; have -= c; return v; };
    struct Table {
        std::vector<uint16_t> t; // symbol << 4 | length
        Table() : t(1 << 15) {}
        bool Make(const uint8_t* len, int count) {
            int num[16] = {}, next[16] = {};
            for (int i = 0; i < count; ++i) ++num[len[i]];
            num[0] = 0;
            for (int b = 1, code = 0; b < 16; ++b) { code = (code + num[b - 1]) << 1; next[b] = code; if (code + num[b] > 1 << b) return false; }
            std::fill(t.begin(), t.end(), (uint16_t)0);
            for (int i = 0; i < count; ++i) {
                const int l = len[i];
                if (!l) continue;
                int c = next[l]++, r = 0;
                for (int b = 0; b < l; ++b) r |= (c >> b & 1) << (l - 1 - b);
                for (int k = r; k < 1 << 15; k += 1 << l) t[k] = (uint16_t)(i << 4 | l);
            }
            return true;
        }
    };
    Table lit, dist, len;
    auto symbol = [&](const Table& t) { need(15); const uint16_t e = t.t[bits & 0x7FFF]; if (!(e & 15)) return -1; bits >>= e & 15; have -= e & 15; return e >> 4; };
    static const uint16_t kLen[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t kLenX[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t kDist[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t kDistX[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    out.clear();
    out.reserve(size);
    for (bool last = false; !last;) {
        last = take(1) != 0;
        const uint32_t kind = take(2);
        if (kind == 0) {
            take(have & 7);
            const uint32_t l = take(16), c = take(16);
            if ((l ^ 0xFFFF) != c || out.size() + l > size) return false;
            for (uint32_t i = 0; i < l; ++i) out.push_back((char)take(8));
        } else if (kind == 3) return false;
        else {
            uint8_t l[320] = {};
            if (kind == 1) {
                for (int i = 0; i < 288; ++i) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
                if (!lit.Make(l, 288)) return false;
                for (int i = 0; i < 30; ++i) l[i] = 5;
                if (!dist.Make(l, 30)) return false;
            } else {
                const int nl = (int)take(5) + 257, nd = (int)take(5) + 1, nc = (int)take(4) + 4;
                uint8_t cl[19] = {};
                for (int i = 0; i < nc; ++i) cl[kOrder[i]] = (uint8_t)take(3);
                if (!len.Make(cl, 19)) return false;
                for (int i = 0; i < nl + nd;) {
                    const int s = symbol(len);
                    if (s < 0) return false;
                    if (s < 16) { l[i++] = (uint8_t)s; continue; }
                    if (s == 16 && !i) return false;
                    const uint8_t v = s == 16 ? l[i - 1] : 0;
                    int c = s == 16 ? 3 + (int)take(2) : s == 17 ? 3 + (int)take(3) : 11 + (int)take(7);
                    if (i + c > nl + nd) return false;
                    while (c--) l[i++] = v;
                }
                if (!lit.Make(l, nl) || !dist.Make(l + nl, nd)) return false;
            }
            for (;;) {
                int s = symbol(lit);
                if (s < 0 || s > 285) return false;
                if (s == 256) break;
                if (s < 256) { if (out.size() >= size) return false; out.push_back((char)s); continue; }
                s -= 257;
                const size_t l2 = kLen[s] + take(kLenX[s]);
                const int d = symbol(dist);
                if (d < 0 || d > 29) return false;
                const size_t back = kDist[d] + take(kDistX[d]);
                if (back > out.size() || out.size() + l2 > size) return false;
                for (size_t i = 0, from = out.size() - back; i < l2; ++i) out.push_back(out[from + i]);
            }
        }
        if (at > n + 8) return false;
    }
    return out.size() == size;
}

bool InstallToolkitFile(const std::wstring& dir, const std::wstring& dll, std::wstring& error) {
    const std::wstring cur = dir + L"\\driver_playstation_vr2.dll", orig = dir + L"\\driver_playstation_vr2_orig.dll", part = dir + L"\\driver_playstation_vr2.uj";
    if (Sha256(dll) != kToolkitSha) { error = L"A letöltött fájl nem az, aminek lennie kell, ezért nem raktam fel."; return false; }
    if (!install::FileExists(cur)) { error = L"Nincs meg a Sony driverfájlja, nincs mit cserélni."; return false; }
    if (!CopyFileW(dll.c_str(), part.c_str(), FALSE)) { error = L"Nem tudok a PS VR2 App mappájába írni."; return false; }
    // Sony's own (also after a Steam update put a newer one back) is kept as _orig
    if (install::QueryEyeToolkitIn(dir) != install::EyeToolkit::Installed && !MoveFileExW(cur.c_str(), orig.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(part.c_str());
        error = L"A headset drivere használatban van. Zárd be a SteamVR-t, és próbáld újra.";
        return false;
    }
    if (!MoveFileExW(part.c_str(), cur.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        if (!install::FileExists(cur)) MoveFileW(orig.c_str(), cur.c_str()); // back as it was
        DeleteFileW(part.c_str());
        error = L"A headset drivere használatban van. Zárd be a SteamVR-t, és próbáld újra.";
        return false;
    }
    return true;
}

bool RemoveToolkitFile(const std::wstring& dir, std::wstring& error) {
    if (install::QueryEyeToolkitIn(dir) != install::EyeToolkit::Installed) { error = L"A PSVR2 Toolkit nincs fent."; return false; }
    if (!MoveFileExW((dir + L"\\driver_playstation_vr2_orig.dll").c_str(), (dir + L"\\driver_playstation_vr2.dll").c_str(), MOVEFILE_REPLACE_EXISTING)) {
        error = L"A headset drivere használatban van. Zárd be a SteamVR-t, és próbáld újra.";
        return false;
    }
    return true;
}

// ---- the checker ---------------------------------------------------------------
Row Checker::Get(int id) {
    std::lock_guard<std::mutex> l(m_);
    Row r = rows_[id];
    r.name = kNames[id];
    r.file = kFiles[id];
    return r;
}
std::wstring Checker::Latest() { std::lock_guard<std::mutex> l(m_); return latest_; }
std::wstring Checker::Error() { std::lock_guard<std::mutex> l(m_); return error_; }
Paths Checker::Found() { std::lock_guard<std::mutex> l(m_); return found_; }
void Checker::Post() { PostMessageW(hwnd_, kChanged, 0, 0); }
void Checker::Fail(const std::wstring& why) { { std::lock_guard<std::mutex> l(m_); if (error_.find(why) == std::wstring::npos) error_ += (error_.empty() ? L"" : L" ") + why; } Log("dll: %ls", why.c_str()); }
void Checker::Progress(int id, int pct) {
    { std::lock_guard<std::mutex> l(m_); if (rows_[id].progress == pct) return; rows_[id].progress = pct; }
    Post();
}

void Checker::Run(std::function<void()> fn) {
    if (InterlockedCompareExchange(&busy_, 1, 0)) return;
    { std::lock_guard<std::mutex> l(m_); error_.clear(); }
    std::thread([this, fn = std::move(fn)] {
        fn();
        InterlockedExchange(&busy_, 0);
        Post();
    }).detach();
}

void Checker::LocalCheck(Paths p) {
    const std::wstring latest = Latest();
    std::wstring vfx;
    { std::lock_guard<std::mutex> l(m_); vfx = vfx_; }
    const std::wstring rt = DataDir() + L"\\runtime";
    std::wstring* want[kToolkit] = {&p.nr, &p.sr, &p.rr, &p.fg, &p.vsr};
    for (int i = 0; i < kToolkit; ++i) {
        Row r;
        // the one the settings name, else the newest under the runtime folder, else next to this program
        std::wstring at = install::FileExists(*want[i]) ? *want[i] : L"";
        if (at.empty()) {
            std::wstring best;
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW((rt + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
                    const std::wstring f = rt + L"\\" + fd.cFileName + L"\\" + kFiles[i];
                    if (install::FileExists(f) && (best.empty() || CompareVersions(fd.cFileName, best) > 0)) { best = fd.cFileName; at = f; }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
        for (const std::wstring& f : {rt + L"\\" + kFiles[i], install::ExeDir() + L"\\" + kFiles[i]})
            if (at.empty() && install::FileExists(f)) at = f;
        std::wstring newest = i == kNr ? std::wstring(kNewestNr) : i == kVsr ? std::wstring(kNewestVsr) : latest;
        if (i == kNr && CompareVersions(nr_here_, newest) > 0) newest = nr_here_;
        if (at.empty()) {
            r.state = State::Missing;
            r.note = i == kNr ? L"Hiányzik. Egy játékból elő tudom venni." : L"Hiányzik.";
        } else {
            r.path = at;
            r.version = Short(install::FileVersion(at));
            *want[i] = at;
            if (!SignedBy(at, kNvidia)) { r.state = State::Bad; r.note = L"Nincs rajta érvényes NVIDIA aláírás, sérült vagy módosított fájl."; }
            else if (!newest.empty() && CompareVersions(r.version, newest) < 0) { r.state = State::Old; r.note = L"Van újabb: " + newest; }
            else if (i == kVsr && CompareVersions(VfxOf(at), vfx) < 0) { r.state = State::Old; r.note = L"Az NVIDIA kiadott egy újabbat."; }
            else { r.state = State::Ok; r.note = newest.empty() ? L"Megvan." : L"Megvan, ez a legújabb."; }
        }
        std::lock_guard<std::mutex> l(m_);
        r.progress = -1;
        rows_[i] = r;
    }
    Row t;
    std::wstring dir;
    switch (install::QueryEyeToolkit(&dir)) {
    case install::EyeToolkit::Installed: t.state = State::Ok; t.note = L"Fent van a PSVR2 Toolkit, megy a szemkövetés."; break;
    case install::EyeToolkit::Missing: t.state = State::Missing; t.note = L"Hiányzik a PSVR2 Toolkit, ezért most nincs szemkövetés."; break;
    default: t.state = State::NotNeeded; t.note = L"Nem találom a PlayStation VR2 App programot, anélkül nincs hova tenni."; break;
    }
    t.path = dir;
    Row o;
    const std::wstring e = install::ExeDir();
    std::wstring miss;
    for (const wchar_t* f : {L"layer\\" APP_ID_W L"_XR.dll", L"layer\\" APP_ID_W L"_XR.json", L"hook\\" APP_ID_W L"_Hook.dll", L"engine\\" APP_ID_W L"_Engine.exe",
                             L"layer\\" APP_ID_W L"_VkLayer.dll", L"layer\\" APP_ID_W L"_VkLayer.json"})
        if (!install::FileExists(e + L"\\" + f)) miss += (miss.empty() ? L"" : L", ") + std::wstring(f);
    o.path = e;
    o.state = miss.empty() ? State::Ok : State::Missing;
    o.note = miss.empty() ? L"Mind megvan." : L"Hiányzik: " + miss + L". Futtasd le a BUILD.bat fájlt.";
    std::lock_guard<std::mutex> l(m_);
    rows_[kToolkit] = t;
    rows_[kOwn] = o;
    found_ = p;
}

bool Checker::AskLatest() {
    std::string j;
    if (!Download(L"https://api.github.com/repos/NVIDIA/DLSS/releases/latest", L"", {}, &j)) {
        Fail(L"Nem értem el az NVIDIA GitHub oldalát. Van internet?");
        return false;
    }
    std::string page; // (the nvidia-vfx packages, all of them by name)
    if (Download(kVfxPage, L"", {}, &page)) {
        std::wstring best;
        const std::string pre = "nvidia_vfx-", post = "-cp312-abi3-win_amd64.whl";
        for (size_t i = 0; (i = page.find(pre, i)) != std::string::npos;) {
            i += pre.size();
            const size_t e = page.find_first_not_of("0123456789.", i);
            if (e == std::string::npos || page.compare(e, post.size(), post) != 0) continue;
            const std::wstring v = Utf8ToWide(page.substr(i, e - i));
            if (best.empty() || CompareVersions(v, best) > 0) best = v;
        }
        std::lock_guard<std::mutex> l(m_);
        vfx_ = best;
    }
    std::string tag = JsonText(j, "tag_name");
    if (tag.empty()) { Fail(L"Az NVIDIA GitHub oldala mást válaszolt, mint amit vártam."); return false; }
    std::lock_guard<std::mutex> l(m_);
    latest_ = Utf8ToWide(tag[0] == 'v' ? tag.substr(1) : tag);
    return true;
}

// Checked and put into %LOCALAPPDATA%\PSVR2Clarity\runtime\<version>\.
bool Checker::Adopt(int id, const std::wstring& from, bool move) {
    if (!SignedBy(from, kNvidia)) { Fail(std::wstring(kFiles[id]) + L": nincs rajta érvényes NVIDIA aláírás, ezért nem használom."); return false; }
    const std::wstring v = Short(install::FileVersion(from)), base = DataDir() + L"\\runtime", dir = base + L"\\" + (v.empty() ? L"egyeb" : v);
    CreateDirectoryW(base.c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring to = dir + L"\\" + kFiles[id];
    if (_wcsicmp(to.c_str(), from.c_str()) != 0) {
        const bool ok = move ? MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) : CopyFileW(from.c_str(), to.c_str(), FALSE);
        if (!ok) { Fail(std::wstring(kFiles[id]) + L": nem tudom a helyére tenni. Zárd be a VR játékot, és próbáld újra."); return false; }
    }
    std::lock_guard<std::mutex> l(m_);
    (id == kNr ? found_.nr : id == kSr ? found_.sr : id == kRr ? found_.rr : id == kVsr ? found_.vsr : found_.fg) = to;
    return true;
}

void Checker::FetchNvidia(int id) {
    if (Latest().empty() && !AskLatest()) return;
    const std::wstring tag = L"v" + Latest();
    std::string j;
    if (!Download(L"https://api.github.com/repos/NVIDIA/DLSS/contents/lib/Windows_x86_64/rel?ref=" + tag, L"", {}, &j)) { Fail(L"Nem értem el az NVIDIA GitHub oldalát."); return; }
    const size_t at = j.find("\"" + WideToUtf8(kFiles[id]) + "\"");
    const std::string sha = at == std::string::npos ? std::string() : JsonText(j, "sha", at);
    if (sha.size() != 40) { Fail(std::wstring(kFiles[id]) + L" nincs benne az NVIDIA " + tag + L" csomagjában."); return; }
    CreateDirectoryW((DataDir() + L"\\runtime").c_str(), nullptr);
    const std::wstring part = DataDir() + L"\\runtime\\" + kFiles[id] + L".letoltes";
    Progress(id, 0);
    if (!Download(L"https://raw.githubusercontent.com/NVIDIA/DLSS/" + tag + L"/lib/Windows_x86_64/rel/" + kFiles[id], part, [&](int p) { Progress(id, p); }))
        Fail(std::wstring(kFiles[id]) + L": megszakadt a letöltés.");
    else if (GitBlobSha1(part) != sha) Fail(std::wstring(kFiles[id]) + L": hibásan jött le, próbáld újra.");
    else if (Adopt(id, part, true)) Log("dll: %ls %ls fetched from NVIDIA/DLSS", kFiles[id], tag.c_str());
    DeleteFileW(part.c_str());
    Progress(id, -1);
}

// RTX Super Resolution: NVIDIA gives it out in its nvidia-vfx package (a zip of 437 MB). Only the list at its end and
// the one file are fetched (49 MB), unpacked, and checked: the zip's own checksum, then NVIDIA's signature.
void Checker::FetchVsr() {
    std::wstring v;
    { std::lock_guard<std::mutex> l(m_); v = vfx_.empty() ? std::wstring(kNewestVfx) : vfx_; }
    const std::wstring url = std::wstring(kVfxPage) + L"nvidia_vfx-" + v + L"-cp312-abi3-win_amd64.whl", name = kFiles[kVsr];
    Progress(kVsr, 0);
    std::string tail, data, dll;
    uint32_t start = 0, packed = 0, size = 0, crc = 0, method = 99;
    if (Download(url, L"", {}, &tail, L"-262144")) {
        const std::string want = WideToUtf8(name);
        for (size_t i = tail.find("PK\x01\x02"); i != std::string::npos; i = tail.find("PK\x01\x02", i + 4)) {
            const size_t nl = U16(tail, i + 28);
            if (i + 46 + nl > tail.size() || nl < want.size() || tail.compare(i + 46 + nl - want.size(), want.size(), want) != 0) continue;
            method = U16(tail, i + 10); crc = U32(tail, i + 16); packed = U32(tail, i + 20); size = U32(tail, i + 24); start = U32(tail, i + 42);
            break;
        }
    }
    const std::wstring part = DataDir() + L"\\runtime\\" + name + L".letoltes";
    if (tail.empty()) Fail(L"Nem értem el az NVIDIA csomagszerverét. Van internet?");
    else if (method != 8 || !packed || !size || size > 512u << 20) Fail(name + L" nincs benne az NVIDIA mostani csomagjában.");
    else if (!Download(url, L"", [&](int p) { Progress(kVsr, p); }, &data, (std::to_wstring(start) + L"-" + std::to_wstring((uint64_t)start + packed + 4096)).c_str()))
        Fail(name + L": megszakadt a letöltés.");
    else {
        const size_t at = 30 + U16(data, 26) + U16(data, 28);
        bool ok = data.compare(0, 4, "PK\x03\x04") == 0 && at + packed <= data.size() && Inflate((const uint8_t*)data.data() + at, packed, dll, size);
        if (ok) {
            uint32_t t[256], c = ~0u;
            for (uint32_t i = 0; i < 256; ++i) { uint32_t x = i; for (int b = 0; b < 8; ++b) x = x & 1 ? x >> 1 ^ 0xEDB88320u : x >> 1; t[i] = x; }
            for (const char b : dll) c = t[(c ^ (uint8_t)b) & 255] ^ c >> 8;
            ok = ~c == crc;
        }
        CreateDirectoryW((DataDir() + L"\\runtime").c_str(), nullptr);
        FILE* h = ok ? _wfopen(part.c_str(), L"wb") : nullptr;
        const bool wrote = h && fwrite(dll.data(), 1, dll.size(), h) == dll.size();
        if (h) fclose(h);
        if (!ok) Fail(name + L": hibásan jött le, próbáld újra.");
        else if (!wrote) Fail(name + L": nem fér el a lemezen.");
        else if (Adopt(kVsr, part, true)) {
            const std::wstring to = Found().vsr;
            if (FILE* n = _wfopen((to.substr(0, to.find_last_of(L'\\') + 1) + L"nvidia-vfx.txt").c_str(), L"wb")) { const std::string s = WideToUtf8(v); fwrite(s.data(), 1, s.size(), n); fclose(n); }
            Log("dll: %ls fetched from NVIDIA's nvidia-vfx %ls", name.c_str(), v.c_str());
        }
    }
    DeleteFileW(part.c_str());
    Progress(kVsr, -1);
}

// NVIDIA's DLSS 5 file in the games on this computer: the newest one with NVIDIA's signature
std::wstring Checker::NewestNrHere(std::wstring& ver) {
    std::vector<std::wstring> hits;
    for (const auto& l : install::SteamLibraries()) Look(l + L"\\steamapps\\common", 7, hits);
    wchar_t drives[256] = {};
    GetLogicalDriveStringsW(255, drives);
    for (const wchar_t* d = drives; *d; d += wcslen(d) + 1) {
        if (GetDriveTypeW(d) != DRIVE_FIXED) continue;
        const std::wstring r(d, 2);
        for (const wchar_t* g : {L"\\Games", L"\\Program Files\\Epic Games", L"\\Epic Games", L"\\XboxGames", L"\\Program Files\\EA Games", L"\\GOG Games"})
            Look(r + g, 7, hits);
        WIN32_FIND_DATAW fd; // what the Americas Launcher's builds bring along
        HANDLE h = FindFirstFileW((r + L"\\Users\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || fd.cFileName[0] == L'.') continue;
            for (const wchar_t* g : {L"vodka", L"darner", L"larp-more-better"}) Look(r + L"\\Users\\" + fd.cFileName + L"\\AppData\\Local\\" + g, 6, hits);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::wstring best;
    for (const auto& h : hits) {
        const std::wstring v = install::FileVersion(h);
        if ((best.empty() || CompareVersions(v, ver) > 0) && SignedBy(h, kNvidia)) { best = h; ver = v; }
    }
    return best;
}

void Checker::FindNr() {
    Progress(kNr, 0);
    std::wstring ver;
    const std::wstring best = NewestNrHere(ver), have = Found().nr;
    if (best.empty()) Fail(L"Egyik játékban sem találtam DLSS 5 fájlt. A Tallózás gombbal te is megmutathatod.");
    else if (install::FileExists(have) && CompareVersions(ver, install::FileVersion(have)) <= 0 && SignedBy(have, kNvidia)) Fail(L"Nem találtam újabb DLSS 5 fájlt annál, ami már megvan.");
    else if (Adopt(kNr, best, false)) Log("dll: DLSS 5 file taken from %ls", best.c_str());
    Progress(kNr, -1);
}

void Checker::Check(const Paths& p, bool online) {
    Run([this, p, online] {
        if (online) {
            AskLatest();
            std::wstring v;
            NewestNrHere(v);
            nr_here_ = Short(v);
        }
        LocalCheck(p);
    });
}

void Checker::Fetch(const Paths& p, int id) {
    Run([this, p, id] {
        if (AskLatest()) LocalCheck(p); // (what is there, against the newest)
        auto need = [&](int i) { const State s = Get(i).state; return s == State::Missing || s == State::Old || s == State::Bad; };
        for (int i : {kSr, kRr, kFg}) if (id == i || (id < 0 && need(i))) FetchNvidia(i);
        if (id == kVsr || (id < 0 && need(kVsr))) FetchVsr();
        if (id == kNr || (id < 0 && need(kNr))) FindNr();
        if (id == kToolkit) {
            std::wstring dir, why;
            const std::wstring part = DataDir() + L"\\psvr2toolkit.letoltes";
            if (install::QueryEyeToolkit(&dir) == install::EyeToolkit::NoHeadset) Fail(L"Nem találom a PlayStation VR2 App programot.");
            else if (ProcessRuns(L"vrserver.exe")) Fail(L"Fut a SteamVR. Zárd be, és próbáld újra.");
            else if (!Download(kToolkitFile, part, [&](int q) { Progress(kToolkit, q); })) Fail(L"Nem sikerült letölteni a PSVR2 Toolkitet.");
            else if (!InstallToolkitFile(dir, part, why)) Fail(why);
            DeleteFileW(part.c_str());
        }
        LocalCheck(Found());
    });
}

void Checker::Take(const Paths& p, const std::wstring& file) {
    Run([this, p, file] {
        { std::lock_guard<std::mutex> l(m_); found_ = p; }
        Adopt(kNr, file, false);
        LocalCheck(Found());
    });
}

void Checker::RemoveToolkit(const Paths& p) {
    Run([this, p] {
        std::wstring dir, why;
        install::QueryEyeToolkit(&dir);
        if (ProcessRuns(L"vrserver.exe")) Fail(L"Fut a SteamVR. Zárd be, és próbáld újra.");
        else if (!RemoveToolkitFile(dir, why)) Fail(why);
        LocalCheck(p);
    });
}

} // namespace nvr::dll
