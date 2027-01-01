// Neural Rendering VR - GPL-3.0-or-later
// Global hotkeys. They work while a game has focus (also inside the headset):
// keys are polled with GetAsyncKeyState, which sees the keyboard whatever
// window is in front, so no keyboard hook is installed in any game.
//
// Exactly one process handles them at a time (a named mutex decides): the
// agent when it runs (it starts at logon), else the control app, else the
// game process itself. A hotkey changes config.ini, which every VR layer
// reloads within half a second - the same path as the control app's switches.
#pragma once
#include "settings.hpp"
#include "edition.hpp"
#include <windows.h>
#include <string>

namespace nvr {

const wchar_t* HotkeyActionName(int action);   // "Toggle DLSS 5"...
const char* HotkeyIniKey(int action);          // "toggle_dlss"...
std::wstring HotkeyText(const Hotkey& k);      // "Ctrl+F9", "Not set"
std::string HotkeyIniText(const Hotkey& k);    // "ctrl+F9", "none"
bool ParseHotkey(const std::string& text, Hotkey& out);
const wchar_t* VkName(int vk);                 // "F9", "Num 5", "A"...

// The action is in this edition (the "no frame generation" edition has no frame generation keys).
inline bool HotkeyInEdition(int action) {
    return kFrameGen || (action != kHkToggleFramegen && action != kHkCycleFramegen);
}
// Hotkeys this edition shows.
inline int HotkeysInEdition() {
    int n = 0;
    for (int i = 0; i < kHotkeyCount; ++i) n += HotkeyInEdition(i);
    return n;
}

// Apply `action` to `s`. Fills `msg` with what changed ("DLSS 5 off").
void ApplyHotkey(int action, Settings& s, std::wstring& msg);
// The text ApplyHotkey gives, for settings after `action` (control panel toast).
std::wstring HotkeyStateText(int action, const Settings& s);

// Screenshot: ask every running VR engine to save its next processed frame of
// each eye as PNG (into ScreenshotFolder). ScreenshotRequests() is the counter.
void RequestScreenshot();
long ScreenshotRequests();
// A screenshot was asked for in the last 3 s: frames go through the engine
// even with everything switched off, so the picture is taken anyway.
bool ScreenshotRecent();
// an agent of the original program runs (this fork has none)
bool AgentRunning();
std::wstring ScreenshotFolder(const Settings& s);
// Posted to the control panel when a screenshot was written (lParam unused).
constexpr UINT kScreenshotSavedMsg = WM_APP + 21;

// The hotkey sound: a short chime, played asynchronously
void PlayChime(bool on = true); // rising chime for on, falling for off


// Who handles the hotkeys right now: "agent", "panel", "game" or "" (nobody).
const char* HotkeyOwner();

// Window message the hotkey owner posts to the control panel after a hotkey
// fired (wParam = action). The panel reloads config.ini and shows a toast.
constexpr UINT kHotkeyFiredMsg = WM_APP + 20;
// While the control panel records a new key it holds this mutex: hotkeys are
// then not acted on (pressing Ctrl+F9 to bind it must not toggle DLSS 5).
constexpr const wchar_t* kHotkeyCaptureMutex = L"Local\\" APP_ID_W L".HotkeyCapture";

class HotkeyService {
public:
    explicit HotkeyService(const char* who) : who_(who) {}
    ~HotkeyService();
    // Call every 30..100 ms. Takes the "hotkey owner" role when nobody has it,
    // then acts on key presses. Returns the action that fired, or -1.
    // `settings` is the caller's live copy: it is updated on a hotkey.
    int Poll(Settings& settings, std::wstring* msg = nullptr);
    bool Owner() const { return owner_; }
private:
    const char* who_;
    HANDLE mutex_ = nullptr;
    bool owner_ = false;
    ULONGLONG next_try_ = 0;
    bool down_[kHotkeyCount] = {};
    bool primed_ = false;
};

} // namespace nvr
