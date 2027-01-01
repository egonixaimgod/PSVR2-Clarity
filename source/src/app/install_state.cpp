// PSVR2 Clarity - GPL-3.0-or-later
#include "install_state.hpp"
#include "../common/log.hpp"
#include "../common/settings.hpp"
#include <cstdio>
#include <cstring>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace nvr::install {

std::wstring DirName(const std::wstring& p) {
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}

std::wstring ExeDir() {
    wchar_t b[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, b, MAX_PATH * 2);
    return DirName(b);
}

bool FileExists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring FileVersion(const std::wstring& path) {
    DWORD h = 0;
    DWORD n = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (!n) return {};
    std::vector<BYTE> buf(n);
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data())) return {};
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) || !fi) return {};
    wchar_t v[64];
    swprintf(v, 64, L"%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
             HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    return v;
}

namespace {
bool SetValue(const wchar_t* key, const std::wstring& json, bool on) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    const DWORD zero = 0; // (0 = active)
    LONG r;
    if (on) r = FileExists(json) ? RegSetValueExW(k, json.c_str(), 0, REG_DWORD, (const BYTE*)&zero, sizeof zero) : ERROR_FILE_NOT_FOUND;
    else r = RegDeleteValueW(k, json.c_str());
    RegCloseKey(k);
    return r == ERROR_SUCCESS || (!on && r == ERROR_FILE_NOT_FOUND);
}
} // namespace

bool SetAppLayer(bool on) {
    // Vulkan games only: lets the game's own device share its images (changes nothing outside VR games)
    SetValue(L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers", ExeDir() + L"\\layer\\" APP_ID_W L"_VkLayer.json", on);
    const bool ok = SetValue(L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", ExeDir() + L"\\layer\\" APP_ID_W L"_XR.json", on);
    return ok && (!on || FileExists(ExeDir() + L"\\layer\\" APP_ID_W L"_XR.dll"));
}

void DesktopShortcut(bool create) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    std::wstring desk;
    wchar_t test[MAX_PATH] = {};
    PWSTR p = nullptr;
    if (GetEnvironmentVariableW(L"NVR_TEST_DESKTOP", test, MAX_PATH)) desk = test; // (the tests must not touch the real one)
    else if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) desk = p;
    CoTaskMemFree(p);
    const std::wstring dir = ExeDir(), exe = dir + L"\\" APP_ID_W L".exe", own = APP_NAME_W L".lnk";
    auto ours = [](const std::wstring& path) { const size_t s = path.find_last_of(L"\\/"); return _wcsicmp(path.c_str() + (s == std::wstring::npos ? 0 : s + 1), APP_ID_W L".exe") == 0; };
    auto write = [&](const std::wstring& file, bool there) { // false: nothing to do with this one
        IShellLinkW* l = nullptr;
        IPersistFile* f = nullptr;
        bool mine = false;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&l)) && SUCCEEDED(l->QueryInterface(IID_IPersistFile, (void**)&f))) {
            wchar_t to[MAX_PATH * 2] = {}, icon[MAX_PATH * 2] = {};
            int n = 0;
            if (there && SUCCEEDED(f->Load(file.c_str(), STGM_READ))) { l->GetPath(to, MAX_PATH * 2, nullptr, SLGP_RAWPATH); l->GetIconLocation(icon, MAX_PATH * 2, &n); }
            mine = !there || ours(to) || _wcsicmp(file.c_str() + file.find_last_of(L'\\') + 1, own.c_str()) == 0;
            if (mine && _wcsicmp(to, exe.c_str()) != 0) {
                l->SetPath(exe.c_str());
                l->SetWorkingDirectory(dir.c_str());
                if (!*icon || ours(icon)) l->SetIconLocation(exe.c_str(), 0);
                const HRESULT r = f->Save(file.c_str(), TRUE);
                Log("shortcut: %s %s (0x%08lx)", WideToUtf8(file).c_str(), there ? "now starts this program" : "made", (unsigned long)r);
                SHChangeNotify(there ? SHCNE_UPDATEITEM : SHCNE_CREATE, SHCNF_PATHW, file.c_str(), nullptr);
            }
        }
        if (f) f->Release();
        if (l) l->Release();
        return mine;
    };
    if (!desk.empty()) {
        std::vector<std::wstring> links;
        WIN32_FIND_DATAW d;
        HANDLE h = FindFirstFileW((desk + L"\\*.lnk").c_str(), &d);
        if (h != INVALID_HANDLE_VALUE) {
            do links.push_back(desk + L"\\" + d.cFileName); while (FindNextFileW(h, &d));
            FindClose(h);
        }
        bool have = false;
        for (const std::wstring& l : links) have |= write(l, true);
        if (!have && create) write(desk + L"\\" + own, false);
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

std::vector<std::wstring> SteamLibraries() {
    std::vector<std::wstring> libs;
    wchar_t b[MAX_PATH] = {};
    DWORD sz = sizeof b;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, b, &sz) == ERROR_SUCCESS && b[0]) {
        std::wstring steam = b;
        for (auto& c : steam) if (c == L'/') c = L'\\';
        libs.push_back(steam);
        // the other Steam libraries: "path"  "E:\\SteamLibrary"
        if (FILE* f = _wfopen((steam + L"\\steamapps\\libraryfolders.vdf").c_str(), L"rb")) {
            char line[1024];
            while (fgets(line, sizeof line, f)) {
                const char* k = strstr(line, "\"path\"");
                const char* q1 = k ? strchr(k + 6, '"') : nullptr;
                const char* q2 = q1 ? strrchr(q1 + 1, '"') : nullptr;
                if (!q2) continue;
                std::wstring w = Utf8ToWide(std::string(q1 + 1, q2)), one;
                for (size_t i = 0; i < w.size(); ++i) { one += w[i]; if (w[i] == L'\\' && i + 1 < w.size() && w[i + 1] == L'\\') ++i; }
                libs.push_back(one);
            }
            fclose(f);
        }
    }
    return libs;
}

// (the toolkit's DLL loads Sony's by its new name: that name is in it. A Steam update of the PS VR2 app puts Sony's
// DLL back - then the _orig file is still there, but the toolkit is not)
EyeToolkit QueryEyeToolkitIn(const std::wstring& dir) {
    const std::wstring dll = dir + L"\\driver_playstation_vr2.dll";
    if (!FileExists(dll)) return EyeToolkit::NoHeadset;
    if (!FileExists(dir + L"\\driver_playstation_vr2_orig.dll")) return EyeToolkit::Missing;
    static std::wstring last;
    static FILETIME last_time{};
    static bool last_is = false;
    WIN32_FILE_ATTRIBUTE_DATA a{};
    GetFileAttributesExW(dll.c_str(), GetFileExInfoStandard, &a);
    if (last != dll || CompareFileTime(&a.ftLastWriteTime, &last_time) != 0) {
        std::string data;
        if (FILE* f = _wfopen(dll.c_str(), L"rb")) {
            char buf[65536];
            while (size_t n = fread(buf, 1, sizeof buf, f)) data.append(buf, n);
            fclose(f);
        }
        const wchar_t name[] = L"playstation_vr2_orig";
        last_is = data.find(std::string((const char*)name, sizeof name - sizeof(wchar_t))) != std::string::npos ||
                  data.find("playstation_vr2_orig") != std::string::npos;
        last = dll;
        last_time = a.ftLastWriteTime;
    }
    return last_is ? EyeToolkit::Installed : EyeToolkit::Missing;
}

EyeToolkit QueryEyeToolkit(std::wstring* dir) {
    for (const auto& l : SteamLibraries()) {
        const std::wstring d = l + L"\\steamapps\\common\\PlayStation VR2 App\\SteamVR_Plug-In\\bin\\win64";
        const EyeToolkit t = QueryEyeToolkitIn(d);
        if (t == EyeToolkit::NoHeadset) continue;
        if (dir) *dir = d;
        return t;
    }
    return EyeToolkit::NoHeadset;
}

} // namespace nvr::install
