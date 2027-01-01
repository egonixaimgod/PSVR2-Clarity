// Neural Rendering VR - GPL-3.0-or-later
#include "hotkeys.hpp"
#include <cstdint>
#include <vector>
#include "log.hpp"
#include "secattr.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace nvr {

namespace {

struct Action { const wchar_t* name; const char* key; };
constexpr Action kActions[kHotkeyCount] = {
    {L"DLSS 5 on/off", "toggle_dlss"},
    {L"Cycle style", "cycle_style"},
    {L"Cycle passes", "cycle_passes"},
    {L"Foveation on/off", "toggle_foveation"},
    {L"Post-processing on/off", "toggle_post"},
    {L"Cycle model preset", "cycle_preset"},
    {L"Cycle NR resolution", "cycle_resolution"},
    {L"Screenshot (PNG)", "screenshot"},
    {L"Outer DLSS 5 on/off", "toggle_periphery"},
    {L"NR upscaler on/off", "toggle_upscaler"},
    {L"3D Strength on/off", "toggle_3d"},
    {L"Framegen on/off", "toggle_framegen"},
    {L"Cycle framegen", "cycle_framegen"},
};

struct Named { int vk; const wchar_t* name; };
constexpr Named kNames[] = {
    {VK_BACK, L"Backspace"}, {VK_TAB, L"Tab"}, {VK_RETURN, L"Enter"}, {VK_PAUSE, L"Pause"},
    {VK_SPACE, L"Space"}, {VK_PRIOR, L"PageUp"}, {VK_NEXT, L"PageDown"}, {VK_END, L"End"},
    {VK_HOME, L"Home"}, {VK_LEFT, L"Left"}, {VK_UP, L"Up"}, {VK_RIGHT, L"Right"}, {VK_DOWN, L"Down"},
    {VK_INSERT, L"Insert"}, {VK_DELETE, L"Delete"}, {VK_MULTIPLY, L"Num*"}, {VK_ADD, L"Num+"},
    {VK_SUBTRACT, L"Num-"}, {VK_DECIMAL, L"Num."}, {VK_DIVIDE, L"Num/"}, {VK_SCROLL, L"ScrollLock"},
    {VK_OEM_1, L";"}, {VK_OEM_PLUS, L"="}, {VK_OEM_COMMA, L","}, {VK_OEM_MINUS, L"-"},
    {VK_OEM_PERIOD, L"."}, {VK_OEM_2, L"/"}, {VK_OEM_3, L"`"}, {VK_OEM_4, L"["}, {VK_OEM_5, L"\\"},
    {VK_OEM_6, L"]"}, {VK_OEM_7, L"'"},
};

std::string Lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// One hotkey owner per user session. A heartbeat in shared memory (not a
// mutex: mutexes belong to a thread, and a game calls in from varying
// render threads). Higher priority (agent > panel > game) takes over; a
// silent owner (closed, crashed) is replaced after 1.5 s.
struct OwnerBlock {
    volatile LONG pid;
    volatile LONG prio;
    volatile LONG64 beat;
    volatile LONG64 fired_at;  // the last hotkey acted on, by any process:
    volatile LONG fired_action; // a second process seeing the same key press
    volatile LONG fired_pid;    // (owner hand-over) does not undo it
};

// The agent is running (64- or 32-bit). Its mutex is created elevated, so a
// game may only learn that it exists (access denied): that is enough.
bool AgentRunningImpl() {
    static ULONGLONG checked = 0;
    static bool running = false;
    const ULONGLONG now = GetTickCount64();
    if (checked && now - checked < 2000) return running;
    checked = now;
    running = false;
    for (const wchar_t* n : {L"Local\\" APP_ID_W L".Agent64", L"Local\\" APP_ID_W L".Agent32"}) {
        HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, n);
        if (m) { CloseHandle(m); running = true; }
        else if (GetLastError() == ERROR_ACCESS_DENIED) running = true;
    }
    return running;
}

OwnerBlock* Owners() {
    static OwnerBlock* block = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, OpenSecurity(), PAGE_READWRITE, 0, sizeof(OwnerBlock),
                                      L"Local\\" APP_ID_W L".HotkeyOwner2");
        if (!m) m = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"Local\\" APP_ID_W L".HotkeyOwner2");
        if (m) block = (OwnerBlock*)MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(OwnerBlock)); // process lifetime
        if (!block) Log("hotkeys: shared state unavailable (%lu)", GetLastError());
    }
    return block;
}

int Priority(const char* who) {
    if (!strcmp(who, "agent")) return 3;
    if (!strcmp(who, "panel")) return 2;
    return 1;
}

bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

int ModsDown() {
    return (KeyDown(VK_CONTROL) ? kModCtrl : 0) | (KeyDown(VK_MENU) ? kModAlt : 0) | (KeyDown(VK_SHIFT) ? kModShift : 0);
}

bool Capturing() {
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, kHotkeyCaptureMutex);
    if (!m) return false;
    CloseHandle(m);
    return true;
}

} // namespace

bool AgentRunning() { return AgentRunningImpl(); }

const wchar_t* HotkeyActionName(int a) { return a >= 0 && a < kHotkeyCount ? kActions[a].name : L"?"; }
const char* HotkeyIniKey(int a) { return a >= 0 && a < kHotkeyCount ? kActions[a].key : "?"; }

const wchar_t* VkName(int vk) {
    static thread_local wchar_t buf[16];
    if (vk >= VK_F1 && vk <= VK_F24) { swprintf(buf, 16, L"F%d", vk - VK_F1 + 1); return buf; }
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) { swprintf(buf, 16, L"%c", (wchar_t)vk); return buf; }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { swprintf(buf, 16, L"Num%d", vk - VK_NUMPAD0); return buf; }
    for (auto& n : kNames)
        if (n.vk == vk) return n.name;
    swprintf(buf, 16, L"Key%d", vk);
    return buf;
}

std::wstring HotkeyText(const Hotkey& k) {
    if (!k.vk) return L"Not set";
    std::wstring t;
    if (k.mods & kModCtrl) t += L"Ctrl+";
    if (k.mods & kModAlt) t += L"Alt+";
    if (k.mods & kModShift) t += L"Shift+";
    return t + VkName(k.vk);
}

std::string HotkeyIniText(const Hotkey& k) {
    if (!k.vk) return "none";
    std::string t;
    if (k.mods & kModCtrl) t += "ctrl+";
    if (k.mods & kModAlt) t += "alt+";
    if (k.mods & kModShift) t += "shift+";
    char name[32];
    snprintf(name, sizeof name, "%ls", VkName(k.vk));
    return t + name;
}

bool ParseHotkey(const std::string& text, Hotkey& out) {
    std::string s = Lower(text);
    s.erase(std::remove(s.begin(), s.end(), ' '), s.end());
    if (s.empty() || s == "none" || s == "0" || s == "off") { out = Hotkey{}; return true; }
    Hotkey h;
    for (;;) {
        size_t plus = s.find('+', 1); // "num+" / a lone "+" key: the key itself may contain '+'
        if (plus == std::string::npos || plus + 1 >= s.size()) break;
        std::string mod = s.substr(0, plus);
        if (mod == "ctrl" || mod == "control") h.mods |= kModCtrl;
        else if (mod == "alt") h.mods |= kModAlt;
        else if (mod == "shift") h.mods |= kModShift;
        else break;
        s = s.substr(plus + 1);
    }
    for (int vk = 1; vk < 255; ++vk) {
        if (vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT) continue;
        char name[32];
        snprintf(name, sizeof name, "%ls", VkName(vk));
        if (Lower(name) == s) { h.vk = vk; out = h; return true; }
    }
    if (s.rfind("key", 0) == 0) { // "key123": any virtual-key code
        int vk = atoi(s.c_str() + 3);
        if (vk > 0 && vk < 255) { h.vk = vk; out = h; return true; }
    }
    return false;
}

std::wstring HotkeyStateText(int action, const Settings& s) {
    static const wchar_t* kStyles[] = {L"Standard", L"Natural", L"Cinematic"};
    static const wchar_t* kPresets[] = {L"Default", L"Preset A", L"Preset B"};
    wchar_t b[128] = {};
    switch (action) {
    case kHkToggleNr:
        swprintf(b, 128, L"%ls %ls%ls", s.dlss_only ? L"Without DLSS 5" : L"DLSS 5", s.enabled ? L"on" : L"off",
                 !s.enabled && s.post && s.post_without_nr ? L" - post-processing still runs" : L"");
        break;
    case kHkCycleStyle: swprintf(b, 128, L"Style: %ls", kStyles[std::clamp(s.style, 0, 2)]); break;
    case kHkCyclePasses: swprintf(b, 128, L"Passes: %d", s.passes); break;
    case kHkToggleFoveation: swprintf(b, 128, L"Foveation %ls", s.foveated ? L"on" : L"off (whole image)"); break;
    case kHkTogglePost: swprintf(b, 128, L"Post-processing %ls", s.post ? L"on" : L"off"); break;
    case kHkCyclePreset: swprintf(b, 128, L"Model: %ls", kPresets[std::clamp(s.preset, 0, 2)]); break;
    case kHkCycleScale: swprintf(b, 128, L"NR resolution: %d%%", (int)std::lround(s.working_scale * 100)); break;
    case kHkScreenshot: swprintf(b, 128, L"Screenshot taken - saving PNG"); break;
    case kHkTogglePeriph: swprintf(b, 128, L"Outer DLSS 5 (low resolution) %ls", s.periph_nr ? L"on" : L"off"); break;
    case kHkToggleUpscale: swprintf(b, 128, L"NR upscaler %ls", s.nr_upscale ? L"on" : L"off"); break;
    case kHkToggle3d: swprintf(b, 128, L"3D Strength %ls (%d%%)", s.depth_boost ? L"on" : L"off", (int)std::lround(s.depth_shift * 100)); break;
    case kHkToggleFramegen: swprintf(b, 128, L"Frame generation %ls", s.fg_on ? L"on" : L"off"); break;
    case kHkCycleFramegen: {
        static const wchar_t* kModes[] = {L"2x", L"3x", L"4x", L"adaptive"};
        swprintf(b, 128, L"Frame generation: %ls", kModes[std::clamp(s.fg_mode, 0, 3)]);
        break;
    }
    default: break;
    }
    return b;
}

void ApplyHotkey(int action, Settings& s, std::wstring& msg) {
    if (!HotkeyInEdition(action)) return;
    switch (action) {
    case kHkToggleNr: s.enabled = !s.enabled; break;
    case kHkCycleStyle: s.style = (std::clamp(s.style, 0, 2) + 1) % 3; break;
    case kHkCyclePasses: s.passes = std::clamp(s.passes, 1, 3) % 3 + 1; break;
    case kHkToggleFoveation: s.foveated = !s.foveated; break;
    case kHkTogglePost: s.post = !s.post; break;
    case kHkCyclePreset: s.preset = (std::clamp(s.preset, 0, 2) + 1) % 3; break;
    case kHkCycleScale: s.working_scale = s.working_scale > 0.9f ? 0.75f : s.working_scale > 0.6f ? 0.5f : 1.0f; break;
    case kHkScreenshot: break; // no setting: see RequestScreenshot
    case kHkToggle3d: s.depth_boost = !s.depth_boost; break;
    case kHkToggleFramegen: s.fg_on = !s.fg_on; break;
    case kHkCycleFramegen: s.fg_mode = (std::clamp(s.fg_mode, 0, 3) + 1) % 4; s.fg_on = true; break;
    case kHkTogglePeriph: s.periph_nr = !s.periph_nr; break;
    case kHkToggleUpscale: s.nr_upscale = !s.nr_upscale; break;
    default: return;
    }
    msg = HotkeyStateText(action, s);
}

// Screenshot requests: a counter in shared memory; every engine (game process
// or engine host) saves its next frame of each eye when the counter moves.
static volatile LONG* ShotCounter() {
    static volatile LONG* c = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, OpenSecurity(), PAGE_READWRITE, 0, 64, L"Local\\" APP_ID_W L".Screenshot");
        if (!m) m = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"Local\\" APP_ID_W L".Screenshot");
        if (m) c = (volatile LONG*)MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 64); // process lifetime
    }
    return c;
}

void RequestScreenshot() {
    if (volatile LONG* c = ShotCounter()) {
        InterlockedExchange64((volatile LONG64*)(c + 2), (LONG64)GetTickCount64()); // offset 8: when
        InterlockedIncrement(c);
    }
}

bool ScreenshotRecent() {
    volatile LONG* c = ShotCounter();
    if (!c) return false;
    const LONG64 at = *(volatile LONG64*)(c + 2);
    return at && (LONG64)GetTickCount64() - at < 3000;
}

long ScreenshotRequests() {
    volatile LONG* c = ShotCounter();
    return c ? *c : 0;
}

std::wstring ScreenshotFolder(const Settings& s) {
    if (!s.screenshot_dir.empty()) return s.screenshot_dir;
    return DataDir() + L"\\Screenshots";
}

const char* HotkeyOwner() {
    OwnerBlock* o = Owners();
    if (!o || !o->pid || (LONG64)GetTickCount64() - o->beat > 1500) return "";
    return o->prio >= 3 ? "agent" : o->prio == 2 ? "panel" : "game";
}

HotkeyService::~HotkeyService() {
    if (OwnerBlock* o = Owners()) InterlockedCompareExchange(&o->pid, 0, (LONG)GetCurrentProcessId());
}

// A soft two-note chime, made once in memory as a WAV and played
// asynchronously: no sound file, and nothing waits for it. Switching
// something on rises (E6 then B6, bright); switching it off falls (B5 then
// E5, softer and a little shorter) - the same bell, heard the other way round.
void PlayChime(bool on) {
    static std::vector<unsigned char> wav[2];
    std::vector<unsigned char>& w = wav[on ? 1 : 0];
    if (w.empty()) {
        const int rate = 44100, n = rate * (on ? 45 : 40) / 100;
        std::vector<int16_t> pcm(n);
        const double f1 = on ? 1318.5 : 987.77, f2 = on ? 1975.5 : 659.26, two_pi = 6.283185307179586;
        const double gain = on ? 0.22 : 0.20;
        for (int i = 0; i < n; ++i) {
            const double t = (double)i / rate;
            const double a1 = std::exp(-t * 7.0) * std::min(1.0, t * 400);            // first note
            const double t2 = t - 0.09;
            const double a2 = t2 > 0 ? std::exp(-t2 * (on ? 6.0 : 7.5)) * std::min(1.0, t2 * 400) : 0; // second note
            double v = a1 * (std::sin(two_pi * f1 * t) + 0.25 * std::sin(two_pi * f1 * 2 * t)) +
                       a2 * (std::sin(two_pi * f2 * t) + 0.2 * std::sin(two_pi * f2 * 2 * t));
            pcm[i] = (int16_t)std::clamp(v * gain * 32767, -32767.0, 32767.0);
        }
        auto put32 = [&](uint32_t v) { for (int k = 0; k < 4; ++k) w.push_back((unsigned char)(v >> (8 * k))); };
        auto put16 = [&](uint16_t v) { w.push_back((unsigned char)v); w.push_back((unsigned char)(v >> 8)); };
        const uint32_t data = (uint32_t)(n * 2);
        w.insert(w.end(), {'R', 'I', 'F', 'F'}); put32(36 + data);
        w.insert(w.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '}); put32(16);
        put16(1); put16(1); put32(rate); put32(rate * 2); put16(2); put16(16);
        w.insert(w.end(), {'d', 'a', 't', 'a'}); put32(data);
        const unsigned char* b = (const unsigned char*)pcm.data();
        w.insert(w.end(), b, b + data);
    }
    using PlaySoundFn = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);
    static PlaySoundFn play = [] {
        HMODULE m = LoadLibraryW(L"winmm.dll");
        return m ? (PlaySoundFn)(void*)GetProcAddress(m, "PlaySoundW") : nullptr;
    }();
    if (play) play((LPCWSTR)w.data(), nullptr, 0x0004 /*SND_MEMORY*/ | 0x0001 /*SND_ASYNC*/ | 0x0010 /*SND_NODEFAULT*/);
    else MessageBeep(MB_OK);
}

// After a hotkey: did it switch something on (or is it not an on/off key)?
bool HotkeyTurnedOn(int action, const Settings& s) {
    switch (action) {
    case kHkToggleNr: return s.enabled;
    case kHkToggleFoveation: return s.foveated;
    case kHkTogglePost: return s.post;
    case kHkToggle3d: return s.depth_boost;
    case kHkToggleFramegen: return s.fg_on;
    case kHkTogglePeriph: return s.periph_nr;
    case kHkToggleUpscale: return s.nr_upscale;
    default: return true; // cycles, screenshot
    }
}

int HotkeyService::Poll(Settings& settings, std::wstring* out_msg) {
    OwnerBlock* o = Owners();
    const LONG me = (LONG)GetCurrentProcessId();
    const LONG64 now = (LONG64)GetTickCount64();
    const LONG prio = Priority(who_);
    // While the agent runs it handles the keys, nobody else: two handlers
    // would toggle twice (the VR panel opened and closed at once)
    const bool agent_elsewhere = prio < 3 && AgentRunningImpl();
    if (o) {
        const LONG pid = o->pid;
        if (agent_elsewhere) {
            if (pid == me) InterlockedCompareExchange(&o->pid, 0, me);
        } else if (pid == me) {
            InterlockedExchange64(&o->beat, now);
        } else if (pid == 0 || now - o->beat > (prio >= 3 ? 1500 : 5000) || o->prio < prio) {
            if (InterlockedCompareExchange(&o->pid, me, pid) == pid) {
                InterlockedExchange(&o->prio, prio);
                InterlockedExchange64(&o->beat, now);
            }
        }
        const bool owner = o->pid == me;
        if (owner != owner_) {
            owner_ = owner;
            primed_ = false;
            Log("hotkeys: %s by this process (%s)", owner ? "handled" : "no longer handled", who_);
        }
    } else if (owner_ != !agent_elsewhere) {
        owner_ = !agent_elsewhere; // no shared memory: handle them here, unless the agent does
        primed_ = false;
    }
    if (!owner_) return -1;


    int fired = -1;
    const int mods = ModsDown();
    for (int i = 0; i < kHotkeyCount; ++i) {
        const Hotkey& k = settings.hotkeys[i];
        const bool down = k.vk && KeyDown(k.vk) && mods == k.mods && HotkeyInEdition(i);
        if (down && !down_[i] && primed_ && fired < 0) fired = i;
        down_[i] = down;
    }
    primed_ = true; // keys already held when this process took over do not fire
    if (fired < 0 || !settings.hotkeys_on || Capturing()) return -1;
    if (o) { // the same press already acted on by another process (in the hand-over moment)
        const LONG64 at = o->fired_at;
        if (o->fired_action == fired && o->fired_pid != me && now - at < 400) return -1;
        InterlockedExchange(&o->fired_action, fired);
        InterlockedExchange(&o->fired_pid, me);
        InterlockedExchange64(&o->fired_at, now);
    }

    std::wstring msg;
    bool turned_on = true;
    if (fired == kHkScreenshot) {
        RequestScreenshot(); // the engine in the VR game saves the next processed frames
        msg = HotkeyStateText(fired, settings);
    } else {
        Settings fresh = settings;
        LoadSettings(fresh); // the newest file: never undo a change made elsewhere
        // Post-processing and 3D Strength are per game: the VR game running now
        // (else the game this process belongs to, else the new-game values)
        std::wstring game = ActiveVrGame();
        if (game.empty()) game = settings.profile_game.empty() ? ThisProcessGame() : settings.profile_game;
        UseProfile(fresh, game);
        ApplyHotkey(fired, fresh, msg);
        turned_on = HotkeyTurnedOn(fired, fresh);
        if (fired == kHkTogglePost || fired == kHkToggle3d) {
            const bool shared = fired == kHkTogglePost ? fresh.post_global : fresh.depth_global;
            if (shared) msg += L" (all games)";
            else if (!game.empty()) msg += L" (" + game + L")";
        }
        if (!SaveSettings(fresh)) Log("hotkeys: could not write config.ini");
        StoreProfile(fresh);
        UseProfile(fresh, settings.profile_game.empty() ? ThisProcessGame() : settings.profile_game); // the caller's own view
        settings = fresh;
    }
    Log("hotkey %s: %ls", HotkeyIniKey(fired), msg.c_str());
    if (settings.hotkey_sound) PlayChime(turned_on); // async: never holds up the key loop; off = falling chime
    if (HWND panel = FindWindowW(APP_ID_W L".Control", nullptr)) PostMessageW(panel, kHotkeyFiredMsg, fired, 0);
    if (out_msg) *out_msg = msg;
    return fired;
}

} // namespace nvr
