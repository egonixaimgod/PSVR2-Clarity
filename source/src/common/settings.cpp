// Neural Rendering VR - GPL-3.0-or-later
#include "log.hpp"
#include "settings.hpp"
#include "status.hpp"
#include <tlhelp32.h>
#include <cwctype>
#include "hotkeys.hpp"
#include "edition.hpp"
#include <shlobj.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <algorithm>
#include <cmath>
#include <map>
#include <vector>

namespace nvr {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring DataDir() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, (DWORD)std::size(buf));
    std::wstring dir;
    if (n > 0 && n < std::size(buf)) dir = buf;
    else {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p)) && p) {
            dir = p;
            CoTaskMemFree(p);
        } else {
            wchar_t tmp[MAX_PATH + 1] = {}; // the user's own folder; C:\ProgramData can be written by every user
            const DWORD t = GetTempPathW(MAX_PATH + 1, tmp);
            dir.assign(tmp, t && t <= MAX_PATH ? t : 0);
            while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
        }
    }
    const std::wstring old_dir = dir + L"\\NeuralRenderingVR"; // the program this fork was made from
    dir += L"\\" APP_ID_W;
    if (CreateDirectoryW(dir.c_str(), nullptr)) {
        // first run under the new name: keep the user's settings
        CopyFileW((old_dir + L"\\config.ini").c_str(), (dir + L"\\config.ini").c_str(), TRUE);
    }
    return dir;
}

std::wstring ConfigPath() { return DataDir() + L"\\config.ini"; }

std::wstring LogDir() {
    std::wstring d = DataDir() + L"\\logs";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

namespace {

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

using Ini = std::map<std::string, std::string>; // "section.key" -> value

bool ReadIni(const std::wstring& path, Ini& ini) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    if (size.QuadPart > (1 << 20)) { CloseHandle(f); return false; }
    std::string data((size_t)size.QuadPart, '\0');
    DWORD got = 0;
    BOOL ok = ReadFile(f, data.data(), (DWORD)data.size(), &got, nullptr);
    CloseHandle(f);
    if (!ok) return false;
    data.resize(got);
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF) data.erase(0, 3); // BOM
    std::string section;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t eol = data.find('\n', pos);
        if (eol == std::string::npos) eol = data.size();
        std::string line = Trim(data.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = Trim(line.substr(1, line.size() - 2));
            std::transform(section.begin(), section.end(), section.begin(), ::tolower);
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Trim(line.substr(0, eq));
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
        ini[section + "." + key] = Trim(line.substr(eq + 1));
    }
    return true;
}

struct Reader {
    const Ini& ini;
    bool Has(const char* k) const { return ini.count(k) != 0; }
    void B(const char* k, bool& v) const {
        auto it = ini.find(k);
        if (it == ini.end()) return;
        const std::string& s = it->second;
        v = (s == "1" || s == "true" || s == "on" || s == "yes");
    }
    void F(const char* k, float& v, float lo, float hi) const {
        auto it = ini.find(k);
        if (it == ini.end()) return;
        char* end = nullptr;
        float f = strtof(it->second.c_str(), &end);
        // (nan / inf in a damaged file: std::clamp lets nan through - the value stays as it was)
        if (end != it->second.c_str() && std::isfinite(f)) v = std::clamp(f, lo, hi);
    }
    void I(const char* k, int& v, int lo, int hi) const {
        auto it = ini.find(k);
        if (it == ini.end()) return;
        char* end = nullptr;
        long n = strtol(it->second.c_str(), &end, 0);
        if (end != it->second.c_str()) v = std::clamp((int)n, lo, hi);
    }
    void U64(const char* k, uint64_t& v) const {
        auto it = ini.find(k);
        if (it == ini.end()) return;
        char* end = nullptr;
        unsigned long long n = strtoull(it->second.c_str(), &end, 0);
        if (end != it->second.c_str()) v = n;
    }
    void W(const char* k, std::wstring& v) const {
        auto it = ini.find(k);
        if (it == ini.end()) return;
        v = Utf8ToWide(it->second);
    }
};

} // namespace

bool LoadSettings(Settings& s, const std::wstring& path) {
    Ini ini;
    if (!ReadIni(path, ini)) return false;
    Reader r{ini};
    r.B("general.enabled", s.enabled);
    r.I("general.fork_rev", s.fork_rev, 0, 1000);
    r.B("general.update_notice", s.update_notice);
    r.W("general.shortcut_for", s.shortcut_for);
    r.B("general.openxr", s.openxr);
    r.B("general.openvr", s.openvr);
    r.B("general.oculus", s.oculus);
    r.W("general.nr_dll", s.nr_dll);
    r.I("general.eye_width", s.eye_width, 0, 16384);
    // hotkeys: [hotkeys] section; before 2.0 a single on/off key in [general]
    if (r.Has("general.hotkey_vk") && !r.Has("hotkeys.toggle_dlss")) {
        int vk = 0;
        bool ctrl = true;
        r.I("general.hotkey_vk", vk, 1, 254);
        r.B("general.hotkey_ctrl", ctrl);
        if (vk) s.hotkeys[kHkToggleNr] = Hotkey{vk, ctrl ? kModCtrl : 0};
    }
    r.B("hotkeys.enabled", s.hotkeys_on);
    r.B("hotkeys.sound", s.hotkey_sound);
    r.B("hotkeys.toggle_sound", s.toggle_sound);
    for (int i = 0; i < kHotkeyCount; ++i) {
        std::string k = std::string("hotkeys.") + HotkeyIniKey(i);
        auto it = ini.find(k);
        Hotkey h;
        if (it != ini.end() && ParseHotkey(it->second, h)) s.hotkeys[i] = h;
    }
    r.B("general.log", s.log);

    r.I("nr.preset", s.preset, 0, 2);
    r.I("nr.style", s.style, 0, 2);
    r.F("nr.intensity", s.intensity, 0.f, 1.f);
    r.F("nr.local_tone", s.local_tone, 0.f, 2.f);
    r.F("nr.local_structure", s.local_structure, 0.f, 2.f);
    r.F("nr.skin_structure", s.skin_structure, -1.f, 2.f);
    r.B("nr.auto_mask", s.auto_mask);
    r.B("nr.ui_correction", s.ui_correction);
    r.F("nr.working_scale", s.working_scale, 0.33f, 1.f);
    r.F("nr.blend", s.blend, 0.f, 1.f);
    r.I("nr.passes", s.passes, 1, 3); // hard cap: 3
    int motion = (int)s.motion;
    r.I("nr.motion", motion, 0, 2);
    s.motion = (MotionMode)motion;

    r.B("foveated.enabled", s.foveated);
    int center = (int)s.center;
    r.I("foveated.center", center, 0, 1);
    s.center = (CenterMode)center;
    r.F("foveated.width", s.fovea_width, 0.15f, 1.f);
    r.F("foveated.height", s.fovea_height, 0.15f, 1.f);
    r.F("foveated.roundness", s.roundness, 0.f, 1.f);
    r.F("foveated.feather", s.feather, 0.f, 0.9f);
    r.F("foveated.offset_x", s.offset_x, -0.25f, 0.25f);
    r.F("foveated.offset_y", s.offset_y, -0.25f, 0.25f);
    r.B("foveated.show_border", s.show_border);
    r.B("foveated.quad_views", s.quad_views);
    r.B("foveated.game_vrs", s.vrs);
    r.F("foveated.outer_scale", s.outer_scale, 0.25f, 1.f);
    r.F("foveated.gaze_hold_ms", s.gaze_hold_ms, 0.f, 2000.f);

    r.B("post.enabled", s.post);
    r.B("post.all_games", s.post_global);
    r.F("post.sharpen", s.post_sharpen, 0.f, 1.f);
    r.F("post.contrast", s.post_contrast, -0.5f, 0.5f);
    r.F("post.saturation", s.post_saturation, 0.f, 2.f);
    r.F("post.fxaa", s.post_fxaa, 0.f, 1.f);
    r.F("post.tone", s.post_tone, -1.f, 1.f);
    r.F("post.detail", s.post_detail, 0.f, 1.f);
    r.F("post.dehaze", s.post_dehaze, 0.f, 1.f);
    r.B("post.smaa", s.post_smaa);
    r.I("post.smaa_quality", s.post_smaa_quality, 0, 3);
    s.post_smaa_amount = -1.f; // (missing in older files: from the on / off switch)
    r.F("post.smaa_amount", s.post_smaa_amount, 0.f, 1.f);
    if (s.post_smaa_amount < 0.f) s.post_smaa_amount = s.post_smaa ? 1.f : 0.f;
    s.post_smaa = s.post_smaa_amount > 0.001f;
    r.F("post.advanced_sharpen", s.post_adv_sharpen, 0.f, 1.f);
    r.F("post.bloom", s.post_bloom, 0.f, 1.f);
    r.F("post.bloom_radius", s.post_bloom_radius, 0.f, 1.f);
    r.F("post.bloom_threshold", s.post_bloom_threshold, 0.f, 1.f);
    r.B("nr.upscale", s.nr_upscale);
    r.B("nr.keep_detail", s.nr_keep_detail);
    r.B("nr.stereo_atlas", s.nr_stereo_atlas);
    r.I("nr.cadence", s.nr_cadence, 1, 4);
    r.B("nr.dlss_sr", s.dlss_sr);
    r.I("nr.dlss_sr_preset", s.dlss_sr_preset, 0, 15);
    r.W("nr.dlss_sr_dll", s.dlss_sr_dll);
    r.I("nr.dlss_sr_mode", s.dlss_sr_mode, 0, 4);
    r.B("nr.dlss_rr", s.dlss_rr);
    r.I("nr.dlss_rr_preset", s.dlss_rr_preset, 0, 15);
    r.W("nr.dlss_rr_dll", s.dlss_rr_dll);
    r.B("nr.dlss_only", s.dlss_only);
    r.I("nr.vsr", s.vsr, 0, 4);
    r.I("nr.vsr_source", s.vsr_source, 0, 6);
    r.W("nr.vsr_dll", s.vsr_dll);
    r.B("nr.pass_balance", s.nr_pass_balance);
    r.I("nr.upscale_filter", s.nr_upscale_filter, 0, 3);
    r.F("nr.upscale_detail", s.upscale_detail, 0.f, 1.f);
    r.B("foveated.periphery", s.periph_nr);
    r.W("hotkeys.screenshot_dir", s.screenshot_dir);
    r.I("hotkeys.screenshot_eyes", s.screenshot_eyes, 0, 2);
    r.B("stereo.boost", s.depth_boost);
    r.B("stereo.all_games", s.depth_global);
    r.F("stereo.strength", s.depth_strength, 0.f, 3.f);
    r.B("world.enabled", s.world_on);
    r.B("world.all_games", s.world_global);
    r.F("world.scale", s.world_scale, 0.25f, 2.5f);
    r.F("stereo.shift", s.depth_shift, 0.f, 1.f);
    r.I("framegen.aer", s.fg_aer, 0, 1);
    r.F("camera.x", s.cam_x, -1000.f, 1000.f);
    r.F("camera.y", s.cam_y, -1000.f, 1000.f);
    r.F("camera.z", s.cam_z, -1000.f, 1000.f);
    r.F("camera.step", s.cam_step, 0.01f, 5.f);
    r.B("framegen.aer_swap", s.fg_aer_swap);
    r.B("post.without_dlss", s.post_without_nr);
    r.B("framegen.enabled", s.fg_on);
    r.I("framegen.method", s.fg_method, 0, 2);   // (1: NVIDIA Optical Flow since 4.6.0 - RIFE until 4.5.2)
    r.B("framegen.presenter_uevr", s.fg_uevr_presenter); // (4.7.3: a new key - 4.7.2 wrote uevr_presenter=0 into every settings file)
    r.I("framegen.presenter_copies", s.fg_presenter_copies, 0, 2);
    r.I("framegen.nvidia_preset", s.fg_nv_preset, 0, 2);
    r.I("framegen.nvidia_scale", s.fg_nv_scale, 50, 100);
    s.fg_nv_scale = s.fg_nv_scale >= 88 ? 100 : s.fg_nv_scale >= 63 ? 75 : 50;
    r.B("framegen.bidirectional", s.fg_bidir);
    r.W("framegen.dlssg_dll", s.dlssg_dll);
    r.I("fill.mode", s.fill_mode, 0, 3);
    r.F("fill.margin", s.fill_margin, 5.f, 45.f);
    r.I("framegen.mode", s.fg_mode, 0, 3);
    r.I("framegen.quality", s.fg_quality, 0, 3);
    r.I("framegen.latency", s.fg_latency, 0, 1);
    r.B("framegen.max_refresh", s.fg_max_refresh);
    r.B("framegen.presenter", s.fg_presenter);
    r.B("advanced.xr_defer_release", s.xr_defer_release);
    r.B("framegen.hud_protect", s.fg_hud_protect);
    r.B("framegen.fill", s.fg_fill);
    r.B("framegen.only_when_needed", s.fg_upto);
    r.B("advanced.fg_display_pose", s.fg_display_pose);
    s.new_game = ProfileOf(s);
    s.profile_game.clear();
    s.profiles.clear();
    // [game:<exe>] sections: the map key is "game:<exe>.<key>" (exe names contain dots, keys do not)
    for (const auto& [k, v] : ini) {
        if (k.rfind("game:", 0) != 0) continue;
        const size_t dot = k.find_last_of('.');
        if (dot == std::string::npos || dot <= 5) continue;
        const std::wstring game = ProfileKey(Utf8ToWide(k.substr(5, dot - 5)));
        if (game.empty()) continue;
        if (!s.profiles.count(game)) s.profiles[game] = s.new_game; // keys a section lacks: new-game values
    }
    for (auto& [game, p] : s.profiles) {
        const std::string sec = "game:" + WideToUtf8(game) + ".";
        auto key = [&](const char* k) { return sec + k; };
        r.B(key("post").c_str(), p.post);
        r.F(key("sharpen").c_str(), p.post_sharpen, 0.f, 1.f);
        r.F(key("contrast").c_str(), p.post_contrast, -0.5f, 0.5f);
        r.F(key("saturation").c_str(), p.post_saturation, 0.f, 2.f);
        r.F(key("fxaa").c_str(), p.post_fxaa, 0.f, 1.f);
        r.F(key("tone").c_str(), p.post_tone, -1.f, 1.f);
        r.F(key("detail").c_str(), p.post_detail, 0.f, 1.f);
        r.F(key("dehaze").c_str(), p.post_dehaze, 0.f, 1.f);
        r.B(key("smaa").c_str(), p.post_smaa);
        r.I(key("smaa_quality").c_str(), p.post_smaa_quality, 0, 3);
        p.post_smaa_amount = -1.f;
        r.F(key("smaa_amount").c_str(), p.post_smaa_amount, 0.f, 1.f);
        if (p.post_smaa_amount < 0.f) p.post_smaa_amount = p.post_smaa ? 1.f : 0.f;
        p.post_smaa = p.post_smaa_amount > 0.001f;
        r.F(key("advanced_sharpen").c_str(), p.post_adv_sharpen, 0.f, 1.f);
        r.F(key("bloom").c_str(), p.post_bloom, 0.f, 1.f);
        r.F(key("bloom_radius").c_str(), p.post_bloom_radius, 0.f, 1.f);
        r.F(key("bloom_threshold").c_str(), p.post_bloom_threshold, 0.f, 1.f);
        r.B(key("post_without_dlss").c_str(), p.post_without_nr);
        r.B(key("boost").c_str(), p.depth_boost);
        r.F(key("strength").c_str(), p.depth_strength, 0.f, 3.f);
        r.B(key("world").c_str(), p.world_on);
        r.F(key("world_scale").c_str(), p.world_scale, 0.25f, 2.5f);
        r.F(key("depth_shift").c_str(), p.depth_shift, 0.f, 1.f);
        r.I(key("fg_aer").c_str(), p.fg_aer, 0, 1);
        r.B(key("fg_aer_swap").c_str(), p.fg_aer_swap);
        r.F(key("cam_x").c_str(), p.cam_x, -1000.f, 1000.f);
        r.F(key("cam_y").c_str(), p.cam_y, -1000.f, 1000.f);
        r.F(key("cam_z").c_str(), p.cam_z, -1000.f, 1000.f);
        r.B(key("foveated_off").c_str(), p.fov_off);
        r.I(key("eye_width").c_str(), p.eye_width, 0, 8192);
    }

    r.U64("advanced.ngx_app_id", s.ngx_app_id);
    uint64_t flags = s.ngx_create_flags;
    r.U64("advanced.ngx_create_flags", flags);
    s.ngx_create_flags = (uint32_t)flags;
    r.F("advanced.depth_value", s.depth_value, 0.f, 1.f);
    r.I("advanced.d3d12_state_openxr", s.d3d12_state_openxr, 0, 0x7fffffff);
    r.I("advanced.d3d12_state_openvr", s.d3d12_state_openvr, 0, 0x7fffffff);
    r.I("advanced.d3d12_state_oculus", s.d3d12_state_oculus, 0, 0x7fffffff);
    r.I("advanced.vk_layout_openxr", s.vk_layout_openxr, 0, 0x7fffffff);
    r.I("advanced.vk_layout_openvr", s.vk_layout_openvr, 0, 0x7fffffff);
    r.B("advanced.xr_quad_screens", s.xr_quad_screens);
    r.B("advanced.arch_spoof", s.arch_spoof);
    r.B("advanced.dred", s.dred);
    r.I("advanced.engine_host", s.engine_host, 0, 2);
    r.B("advanced.yield_to_other_nr", s.yield_to_other_nr);
    r.B("advanced.auto_openxr_loader", s.auto_openxr_loader);
    r.B("advanced.keep_layer_switch_off", s.keep_layer_switch_off);
    r.F("advanced.fovea_guard", s.fovea_guard, 0.f, 0.25f);
    r.B("advanced.ignore_app_camera", s.ignore_app_camera);
    r.B("advanced.ignore_scene_turn", s.ignore_scene_turn);
    r.I("advanced.vk_layout_oculus", s.vk_layout_oculus, 0, 0x7fffffff);
    // Every option besides DLSS 5 works on its own: post-processing runs whenever it is on,
    // DLSS 5 on or off (the old "Run without DLSS 5" switch is always on now)
    s.post_without_nr = true;
    s.new_game.post_without_nr = true;
    for (auto& [g, p] : s.profiles) p.post_without_nr = true;
    // the "no frame generation" edition: never on, whatever the file says (a file from the full edition)
    if (!kFrameGen) s.fg_on = false;
    return true;
}

namespace {
void CopyPost(GameProfile& d, const GameProfile& f) {
    d.post = f.post; d.post_sharpen = f.post_sharpen; d.post_contrast = f.post_contrast; d.post_saturation = f.post_saturation;
    d.post_fxaa = f.post_fxaa; d.post_tone = f.post_tone; d.post_detail = f.post_detail; d.post_dehaze = f.post_dehaze; d.post_without_nr = f.post_without_nr;
    d.post_smaa = f.post_smaa; d.post_smaa_quality = f.post_smaa_quality; d.post_smaa_amount = f.post_smaa_amount; d.post_adv_sharpen = f.post_adv_sharpen;
    d.post_bloom = f.post_bloom; d.post_bloom_radius = f.post_bloom_radius; d.post_bloom_threshold = f.post_bloom_threshold;
}
void CopyDepth(GameProfile& d, const GameProfile& f) {
    d.depth_boost = f.depth_boost; d.depth_strength = f.depth_strength; d.depth_shift = f.depth_shift;
}
void CopyWorld(GameProfile& d, const GameProfile& f) {
    d.world_on = f.world_on; d.world_scale = f.world_scale;
}
} // namespace

static std::string IniText(const Settings& s);

bool SaveSettings(const Settings& in, const std::wstring& path) {
    // The live post / 3D fields belong to in.profile_game. Other games' profiles
    // (and, while a game's profile is edited, the new-game values) come from
    // the file as it is now: a game or the agent may have changed them meanwhile.
    Settings s = in;
    StoreProfile(s); // live fields -> s.profiles[profile_game] (or s.new_game)
    {
        Settings disk;
        if (LoadSettings(disk, path)) {
            const GameProfile mine = s.profile_game.empty() ? s.new_game : s.profiles[s.profile_game];
            const GameProfile shared = s.new_game;
            s.profiles = disk.profiles; // other games: as they are in the file now
            if (!s.profile_game.empty()) {
                s.new_game = disk.new_game; // ...and the shared values, except the parts this game shares
                if (s.post_global) CopyPost(s.new_game, shared);
                if (s.depth_global) CopyDepth(s.new_game, shared);
                if (s.world_global) CopyWorld(s.new_game, shared);
                s.profiles[s.profile_game] = mine;
            }
        }
    }
    SetProfileFields(s, s.new_game); // [post] / [stereo] below hold the new-game values
    const std::string o = IniText(s);

    // Write to a temp file and swap it in, so a game never reads half a file.
    std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    BOOL ok = WriteFile(f, o.data(), (DWORD)o.size(), &wrote, nullptr);
    CloseHandle(f);
    if (!ok) return false;
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

// The settings as the file holds them
static std::string IniText(const Settings& s) {
    std::string o;
    char line[1024];
    auto add = [&](const char* fmt, auto... a) {
        snprintf(line, sizeof line, fmt, a...);
        o += line;
        o += "\r\n";
    };
    o += "; " APP_NAME " settings - written by " APP_ID ".exe, read live by the VR layers.\r\n";
    add("[general]");
    add("enabled=%d", s.enabled);
    add("fork_rev=%d", s.fork_rev);
    add("update_notice=%d", s.update_notice);
    add("shortcut_for=%s", WideToUtf8(s.shortcut_for).c_str());
    add("openxr=%d", s.openxr);
    add("openvr=%d", s.openvr);
    add("oculus=%d", s.oculus);
    add("nr_dll=%s", WideToUtf8(s.nr_dll).c_str());
    add("; the eye image width games are asked to render (0: the headset\'s own); read when a game starts");
    add("eye_width=%d", s.eye_width);
    add("log=%d", s.log);
    add("");
    add("[nr]");
    add("preset=%d", s.preset);
    add("style=%d", s.style);
    add("intensity=%.3f", s.intensity);
    add("local_tone=%.3f", s.local_tone);
    add("local_structure=%.3f", s.local_structure);
    add("skin_structure=%.3f", s.skin_structure);
    add("auto_mask=%d", s.auto_mask);
    add("ui_correction=%d", s.ui_correction);
    add("working_scale=%.3f", s.working_scale);
    add("upscale=%d", s.nr_upscale);
    add("; below 100 %% NR resolution: DLSS 5's change on the full-resolution image (keeps the game's detail)");
    add("keep_detail=%d", s.nr_keep_detail);
    add("stereo_atlas=%d", s.nr_stereo_atlas);
    add("; DLSS 5 on every frame (1), every 2nd (2) or 3rd (3); in between its last change is reused, moved with the head");
    add("cadence=%d", s.nr_cadence);
    add("; DLSS Super Resolution after DLSS 5 (nvngx_dlss.dll): mode 0 DLAA, 1 Quality (67 %%), 2 Balanced (58 %%), 3 Performance (50 %%), 4 Ultra Performance (33 %%), scaled up; preset 11 K, 12 L, 13 M");
    add("dlss_sr=%d", s.dlss_sr);
    add("dlss_sr_preset=%d", s.dlss_sr_preset);
    add("dlss_sr_dll=%s", WideToUtf8(s.dlss_sr_dll).c_str());
    add("dlss_sr_mode=%d", s.dlss_sr_mode);
    add("; DLSS Ray Reconstruction in Super Resolution's place (nvngx_dlssd.dll); preset 4 D, 5 E, 6 F");
    add("dlss_rr=%d", s.dlss_rr);
    add("dlss_rr_preset=%d", s.dlss_rr_preset);
    add("dlss_rr_dll=%s", WideToUtf8(s.dlss_rr_dll).c_str());
    add("; 1 = without DLSS 5: DLSS / Ray Reconstruction on the game's own picture (dlss_sr=1 needed)");
    add("dlss_only=%d", s.dlss_only);
    add("; RTX Video Super Resolution on the game's picture (nvngx_vsr.dll): 0 off, 1..4 quality; vsr_source: the video's size, 0 1:1, 1 4K, 2 5.7K, 3 6K, 4 8K, 5 2K, 6 10K");
    add("vsr=%d", s.vsr);
    add("vsr_source=%d", s.vsr_source);
    add("vsr_dll=%s", WideToUtf8(s.vsr_dll).c_str());
    add("; 2 / 3 passes at about the GPU time of one (each on 1/2, 1/3 of the pixels)");
    add("pass_balance=%d", s.nr_pass_balance);
    add("upscale_filter=%d", s.nr_upscale_filter);
    add("upscale_detail=%.3f", s.upscale_detail);
    add("blend=%.3f", s.blend);
    add("passes=%d", s.passes < 1 ? 1 : s.passes > 3 ? 3 : s.passes);
    add("motion=%d", (int)s.motion);
    add("");
    add("[foveated]");
    add("enabled=%d", s.foveated);
    add("center=%d", (int)s.center);
    add("width=%.3f", s.fovea_width);
    add("height=%.3f", s.fovea_height);
    add("roundness=%.3f", s.roundness);
    add("feather=%.3f", s.feather);
    add("offset_x=%.3f", s.offset_x);
    add("offset_y=%.3f", s.offset_y);
    add("show_border=%d", s.show_border);
    add("quad_views=%d", s.quad_views);
    add("; game render foveation: variable rate shading of the game's own eye rendering (D3D12 tier 2; D3D11 on NVIDIA); outer_scale: its resolution outside the sharp area (1, 0.7, 0.5, 0.35, 0.25)");
    add("game_vrs=%d", s.vrs);
    add("outer_scale=%.2f", s.outer_scale);
    add("periphery=%d", s.periph_nr);
    add("gaze_hold_ms=%.0f", s.gaze_hold_ms);
    add("");
    add("[post]");
    add("all_games=%d", s.post_global);
    add("enabled=%d", s.post);
    add("sharpen=%.3f", s.post_sharpen);
    add("contrast=%.3f", s.post_contrast);
    add("saturation=%.3f", s.post_saturation);
    add("fxaa=%.3f", s.post_fxaa);
    add("tone=%.3f", s.post_tone);
    add("detail=%.3f", s.post_detail);
    add("dehaze=%.3f", s.post_dehaze);
    add("; SMAA anti-aliasing (quality 0 low .. 3 ultra), Advanced Sharpen, Light Bloom (intensity, radius, threshold)");
    add("smaa=%d", s.post_smaa);
    add("smaa_quality=%d", s.post_smaa_quality);
    add("smaa_amount=%.3f", s.post_smaa_amount);
    add("advanced_sharpen=%.3f", s.post_adv_sharpen);
    add("bloom=%.3f", s.post_bloom);
    add("bloom_radius=%.3f", s.post_bloom_radius);
    add("bloom_threshold=%.3f", s.post_bloom_threshold);
    add("without_dlss=%d", s.post_without_nr);
    add("");
    add("[hotkeys]");
    add("; global: they work while a game has focus. Format: ctrl+alt+shift+KEY, or none");
    add("enabled=%d", s.hotkeys_on);
    add("sound=%d", s.hotkey_sound);
    add("toggle_sound=%d", s.toggle_sound);
    add("screenshot_dir=%s", WideToUtf8(s.screenshot_dir).c_str());
    add("screenshot_eyes=%d", s.screenshot_eyes);
    for (int i = 0; i < kHotkeyCount; ++i) add("%s=%s", HotkeyIniKey(i), HotkeyIniText(s.hotkeys[i]).c_str());
    add("");
    add("[stereo]");
    add("all_games=%d", s.depth_global);
        add("boost=%d", s.depth_boost);
    add("strength=%.3f", s.depth_strength);
    add("; 3D Strength (boost=1): the projection shifted (a depth boost); shift 0..1 = 0..0.05 tangent per eye");
    add("shift=%.3f", s.depth_shift);
    add("");
    add("[world]");
    add("; World Scale (as OpenXR Toolkit): 2.0 = the world looks twice as big (eye distance / scale)");
    add("all_games=%d", s.world_global);
    add("enabled=%d", s.world_on);
    add("scale=%.3f", s.world_scale);
    add("");
    add("[fill]");
    add("; edge fill: the black area around the game's image (seen when the runtime turns an older frame with your head)");
    add("; mode 0 off, 1 edge stretch, 2 mirror, 3 rim repeat; margin = degrees added on each side (OpenXR games)");
    add("mode=%d", s.fill_mode);
    add("margin=%.1f", s.fill_margin);
    add("");
    add("[camera]");
    add("; the game's centre moved (metres; new games' values - per game in [game:...]); step = one press in the VR panel");
    add("x=%.3f", s.cam_x);
    add("y=%.3f", s.cam_y);
    add("z=%.3f", s.cam_z);
    add("step=%.3f", s.cam_step);
    add("");
    add("");
    add("[framegen]");
    add("; frame generation (OpenXR, SteamVR / OpenVR, Oculus; with or without DLSS 5): method 0 FidelityFX-style optical flow,");
    add("; 2 DLSS Gen (NVIDIA DLSS Frame Generation; RTX 40 / 50; dlssg_dll = your nvngx_dlssg.dll, found next to " APP_ID ".exe);");
    add("; mode 0 2x, 1 3x, 2 4x, 3 adaptive; quality 0..3 = motion search at 25/33/50/67 %% of the eye; latency 0 smooth, 1 low");
    add("enabled=%d", s.fg_on);
    add("method=%d", s.fg_method);
    add("dlssg_dll=%s", WideToUtf8(s.dlssg_dll).c_str());
    add("mode=%d", s.fg_mode);
    add("quality=%d", s.fg_quality);
    add("latency=%d", s.fg_latency);
    add("max_refresh=%d", s.fg_max_refresh);
    add("; presenter=1: the game runs freely, our own thread gives the headset every frame (OpenXR D3D11 / D3D12)");
    add("presenter=%d", s.fg_presenter);
    add("hud_protect=%d", s.fg_hud_protect);
    add("; 1: 2x / 3x / 4x are raised (up to 6x) while the game can't keep up, so the headset always gets its refresh rate");
    add("fill=%d", s.fg_fill);
    add("only_when_needed=%d", s.fg_upto);
    add("presenter_uevr=%d", s.fg_uevr_presenter);
    add("presenter_copies=%d", s.fg_presenter_copies);
    add("nvidia_preset=%d", s.fg_nv_preset);
    add("nvidia_scale=%d", s.fg_nv_scale);
    add("bidirectional=%d", s.fg_bidir);
    add("; AER mode (new games' value; per game in [game:...]): 1 = every frame with both eyes at one moment (alternate-eye mods)");
    add("aer=%d", s.fg_aer);
    add("aer_swap=%d", s.fg_aer_swap);
    add("");
    add("[advanced]");
    add("ngx_app_id=0x%llX", (unsigned long long)s.ngx_app_id);
    add("ngx_create_flags=0x%X", s.ngx_create_flags);
    add("depth_value=%.3f", s.depth_value);
    add("d3d12_state_openxr=0x%X", s.d3d12_state_openxr);
    add("d3d12_state_openvr=0x%X", s.d3d12_state_openvr);
    add("d3d12_state_oculus=0x%X", s.d3d12_state_oculus);
    add("vk_layout_openxr=%d", s.vk_layout_openxr);
    add("vk_layout_openvr=%d", s.vk_layout_openvr);
    add("vk_layout_oculus=%d", s.vk_layout_oculus);
    add("xr_quad_screens=%d", s.xr_quad_screens);
    add("arch_spoof=%d", s.arch_spoof);
    add("dred=%d", s.dred);
    add("engine_host=%d", s.engine_host);
    add("yield_to_other_nr=%d", s.yield_to_other_nr);
    add("auto_openxr_loader=%d", s.auto_openxr_loader);
    add("keep_layer_switch_off=%d", s.keep_layer_switch_off);
    add("fovea_guard=%.3f", s.fovea_guard);
    add("ignore_app_camera=%d", s.ignore_app_camera);
    add("xr_defer_release=%d", s.xr_defer_release);
    add("fg_display_pose=%d", s.fg_display_pose);
    add("ignore_scene_turn=%d", s.ignore_scene_turn);
    for (const auto& [game, p] : s.profiles) {
        add("");
        add("[game:%s]", WideToUtf8(game).c_str());
        add("post=%d", p.post);
        add("sharpen=%.3f", p.post_sharpen);
        add("contrast=%.3f", p.post_contrast);
        add("saturation=%.3f", p.post_saturation);
        add("fxaa=%.3f", p.post_fxaa);
        add("tone=%.3f", p.post_tone);
        add("detail=%.3f", p.post_detail);
        add("dehaze=%.3f", p.post_dehaze);
        add("smaa=%d", p.post_smaa);
        add("smaa_quality=%d", p.post_smaa_quality);
        add("smaa_amount=%.3f", p.post_smaa_amount);
        add("advanced_sharpen=%.3f", p.post_adv_sharpen);
        add("bloom=%.3f", p.post_bloom);
        add("bloom_radius=%.3f", p.post_bloom_radius);
        add("bloom_threshold=%.3f", p.post_bloom_threshold);
        add("post_without_dlss=%d", p.post_without_nr);
        add("boost=%d", p.depth_boost);
        add("strength=%.3f", p.depth_strength);
        add("world=%d", p.world_on);
        add("world_scale=%.3f", p.world_scale);
        add("depth_shift=%.3f", p.depth_shift);
        add("fg_aer=%d", p.fg_aer);
        add("fg_aer_swap=%d", p.fg_aer_swap);
        add("foveated_off=%d", p.fov_off);
        add("cam_x=%.3f", p.cam_x);
        add("cam_y=%.3f", p.cam_y);
        add("cam_z=%.3f", p.cam_z);
    }

    return o;
}

// For the log: all the settings (before == nullptr), or only what changed
void LogSettings(const Settings& now, const Settings* before) {
    auto split = [](const std::string& t) { // (section, "key=value") without the comments and the games' own sections
        std::vector<std::pair<std::string, std::string>> v;
        std::string sec;
        for (size_t i = 0, e; i < t.size(); i = e + 2) {
            e = t.find("\r\n", i);
            if (e == std::string::npos) break;
            const std::string l = t.substr(i, e - i);
            if (l.empty() || l[0] == ';') continue;
            if (l[0] == '[') { sec = l.substr(1, l.size() - 2); continue; }
            if (sec.rfind("game:", 0) != 0) v.emplace_back(sec, l);
        }
        return v;
    };
    const auto a = split(IniText(now));
    if (!before) {
        std::string line, sec;
        for (const auto& [s, l] : a) {
            if (s != sec) { if (!line.empty()) Log("settings: [%s]%s", sec.c_str(), line.c_str()); line.clear(); sec = s; }
            line += " " + l;
        }
        if (!line.empty()) Log("settings: [%s]%s", sec.c_str(), line.c_str());
        return;
    }
    const auto b = split(IniText(*before));
    std::string out;
    for (size_t i = 0; i < a.size() && a.size() == b.size(); ++i)
        if (a[i] != b[i]) out += (out.empty() ? "" : ", ") + a[i].first + "." + a[i].second + " (was " + b[i].second.substr(b[i].second.find('=') + 1) + ")";
    if (!out.empty()) Log("settings changed: %s", out.c_str());
}

bool SettingsWatcher::Poll(Settings& out) {
    ULONGLONG now = GetTickCount64();
    if (loaded_ && now < next_check_) return false;
    next_check_ = now + 500;
    static std::wstring path = ConfigPath();
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        if (!loaded_) { loaded_ = true; return true; } // defaults
        return false;
    }
    if (loaded_ && CompareFileTime(&fad.ftLastWriteTime, &last_) == 0) return false;
    Settings fresh;
    if (!LoadSettings(fresh, path)) return false;
    last_ = fad.ftLastWriteTime;
    loaded_ = true;
    UseProfile(fresh, out.profile_game.empty() ? ThisProcessGame() : out.profile_game);
    out = fresh;
    return true;
}

GameProfile ProfileOf(const Settings& s) {
    GameProfile p;
    p.post = s.post;
    p.post_sharpen = s.post_sharpen;
    p.post_contrast = s.post_contrast;
    p.post_saturation = s.post_saturation;
    p.post_fxaa = s.post_fxaa;
    p.post_tone = s.post_tone;
    p.post_detail = s.post_detail;
    p.post_dehaze = s.post_dehaze;
    p.post_smaa = s.post_smaa; p.post_smaa_quality = s.post_smaa_quality; p.post_smaa_amount = s.post_smaa_amount; p.post_adv_sharpen = s.post_adv_sharpen;
    p.post_bloom = s.post_bloom; p.post_bloom_radius = s.post_bloom_radius; p.post_bloom_threshold = s.post_bloom_threshold;
    p.post_without_nr = s.post_without_nr;
    p.depth_boost = s.depth_boost;
    p.depth_strength = s.depth_strength;
    p.world_on = s.world_on;
    p.world_scale = s.world_scale;
    p.depth_shift = s.depth_shift;
    p.fg_aer = s.fg_aer;
    p.fg_aer_swap = s.fg_aer_swap;
    p.cam_x = s.cam_x; p.cam_y = s.cam_y; p.cam_z = s.cam_z;
    p.fov_off = s.fov_game_off;
    return p;
}

void SetProfileFields(Settings& s, const GameProfile& p) {
    s.post = p.post;
    s.post_sharpen = p.post_sharpen;
    s.post_contrast = p.post_contrast;
    s.post_saturation = p.post_saturation;
    s.post_fxaa = p.post_fxaa;
    s.post_tone = p.post_tone;
    s.post_detail = p.post_detail;
    s.post_dehaze = p.post_dehaze;
    s.post_smaa = p.post_smaa; s.post_smaa_quality = p.post_smaa_quality; s.post_smaa_amount = p.post_smaa_amount; s.post_adv_sharpen = p.post_adv_sharpen;
    s.post_bloom = p.post_bloom; s.post_bloom_radius = p.post_bloom_radius; s.post_bloom_threshold = p.post_bloom_threshold;
    s.post_without_nr = true; // (3.6: post-processing always runs on its own switch, with or without DLSS 5)
    s.depth_boost = p.depth_boost;
    s.depth_strength = p.depth_strength;
    s.world_on = p.world_on;
    s.world_scale = p.world_scale;
    s.depth_shift = p.depth_shift;
    s.fg_aer = p.fg_aer;
    s.fg_aer_swap = p.fg_aer_swap;
    s.cam_x = p.cam_x; s.cam_y = p.cam_y; s.cam_z = p.cam_z;
    s.fov_game_off = p.fov_off;
}

std::wstring ProfileKey(const std::wstring& exe_or_path) {
    std::wstring n = exe_or_path;
    const size_t sl = n.find_last_of(L"\\/");
    if (sl != std::wstring::npos) n = n.substr(sl + 1);
    for (auto& c : n) c = (wchar_t)towlower(c);
    // only plain file names: they become INI section names
    std::wstring out;
    for (wchar_t c : n)
        if (c != L'[' && c != L']' && c != L'=' && c != L'\r' && c != L'\n') out += c;
    return out;
}


void UseProfile(Settings& s, const std::wstring& game) {
    s.profile_game = ProfileKey(game);
    auto it = s.profile_game.empty() ? s.profiles.end() : s.profiles.find(s.profile_game);
    GameProfile p = it != s.profiles.end() ? it->second : s.new_game;
    // "Same for all games": that part comes from the shared values
    if (s.post_global) CopyPost(p, s.new_game);
    if (s.depth_global) CopyDepth(p, s.new_game);
    if (s.world_global) CopyWorld(p, s.new_game);
    SetProfileFields(s, p);
}

void StoreProfile(Settings& s) {
    const GameProfile live = ProfileOf(s);
    if (s.profile_game.empty()) { s.new_game = live; s.new_game.fov_off = false; return; } // (a game's own choice only)
    auto it = s.profiles.find(s.profile_game);
    GameProfile own = it != s.profiles.end() ? it->second : s.new_game;
    // the per-game parts go to the game, the shared parts to everyone
    if (s.post_global) CopyPost(s.new_game, live); else CopyPost(own, live);
    if (s.depth_global) CopyDepth(s.new_game, live); else CopyDepth(own, live);
    if (s.world_global) CopyWorld(s.new_game, live); else CopyWorld(own, live);
    // always this game's own (never shared): AER mode and the Camera
    own.fg_aer = live.fg_aer; own.fg_aer_swap = live.fg_aer_swap;
    own.cam_x = live.cam_x; own.cam_y = live.cam_y; own.cam_z = live.cam_z;
    own.fov_off = live.fov_off;
    s.profiles[s.profile_game] = own;
}

std::wstring ThisProcessGame() {
    wchar_t g[MAX_PATH] = {};
    // the engine host: the game it works for. (The screenshot name NVR_GAME has
    // no ".exe": the profile used to be looked up as "judgment" while the app and the game
    // keep it as "judgment.exe" - post-processing per game then only showed with the VR
    // panel open, or with "Same for all games".)
    if (GetEnvironmentVariableW(L"NVR_GAME_EXE", g, MAX_PATH)) return ProfileKey(g);
    if (GetEnvironmentVariableW(L"NVR_GAME", g, MAX_PATH)) {
        std::wstring k = ProfileKey(g);
        if (!k.empty() && k.find(L'.') == std::wstring::npos) k += L".exe";
        return k;
    }
    static std::wstring cached;
    static bool done = false;
    if (done) return cached;
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring k = ProfileKey(p);
    if (k.rfind(APP_ID_LOWER_W, 0) == 0) k.clear(); // the app, the agent, the host without a client
    // VR helper processes that a game starts (XRBridge32's 64-bit host runs
    // the OpenXR session of a 32-bit game): the profile is the game's
    if (k == L"xrbridge_host.exe" || k == L"xrbridge_host64.exe") {
        DWORD parent = 0;
        const DWORD me = GetCurrentProcessId();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof pe};
            for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
                if (pe.th32ProcessID == me) { parent = pe.th32ParentProcessID; break; }
            if (parent) {
                pe.dwSize = sizeof pe;
                for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
                    if (pe.th32ProcessID == parent) {
                        const std::wstring pk = ProfileKey(pe.szExeFile);
                        if (!pk.empty() && pk.rfind(APP_ID_LOWER_W, 0) != 0 && pk != L"explorer.exe" && pk != L"steam.exe")
                            k = pk;
                        break;
                    }
            }
            CloseHandle(snap);
        }
    }
    cached = k;
    done = true;
    return k;
}

std::wstring ActiveVrGame() {
    HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\" APP_ID_W L".Status");
    if (!m) return L"";
    std::wstring best;
    if (auto* b = (const StatusBlock*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(StatusBlock))) {
        if (b->magic == kStatusMagic) {
            const DWORD now = GetTickCount();
            DWORD best_beat = 0;
            int best_rank = -1;
            for (const StatusSlot& sl : b->slots) {
                if (!sl.pid || now - sl.heartbeat > 5000) continue;
                char exe[65] = {};
                memcpy(exe, sl.exe, 64);
                if (!exe[0]) continue;
                const int rank = sl.state == (uint32_t)NrState::Running ? 1 : 0;
                if (rank > best_rank || (rank == best_rank && (int)(sl.heartbeat - best_beat) > 0)) {
                    best_rank = rank;
                    best_beat = sl.heartbeat;
                    best = ProfileKey(Utf8ToWide(exe));
                }
            }
        }
        UnmapViewOfFile(b);
    }
    CloseHandle(m);
    return best;
}

} // namespace nvr
