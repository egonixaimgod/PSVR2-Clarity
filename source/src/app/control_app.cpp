// Neural Rendering VR - GPL-3.0-or-later
//
// PSVR2Clarity.exe - the one window. While it is open, PSVR2 Clarity can work in VR games; when it closes, nothing of
// it stays in Windows: no service, no agent, no layer. Two big switches (one at a time): "DLSS 5", or "Without DLSS 5".
// What they put on the picture is chosen below them. Both off: only post-processing may run, on its own switch.
#include "ui.hpp"
#include "deferred.hpp"
#include "install_state.hpp"
#include "dll_check.hpp"
#include "trace.hpp"
#include "update.hpp"
#include "../common/hotkeys.hpp"
#include "../common/pvr_gaze.hpp"
#include "../common/settings.hpp"
#include "../common/status.hpp"
#include "../common/log.hpp"
#include <algorithm>
#include <commdlg.h>
#include <cstdio>
#include <functional>
#include <objbase.h>
#include <shellapi.h>
#include <string>
#include <thread>
#include <vector>

using namespace nvr;
using namespace nvr::ui;

namespace nvr { DWORD WINAPI GameWatchThread(void* quit_event); } // agent.cpp, built into this program

namespace {

// The base look of DLSS 5: the newest model, Natural, full detail, the game's own light and shadow, and the
// model finds faces by itself. At full resolution, one pass.
void BaseLook(Settings& s) {
    s.preset = 0;
    s.style = 1;
    s.intensity = 1.f;
    s.local_structure = 1.f;
    s.local_tone = 0.f;
    s.skin_structure = -1.f; // (follows local_structure)
    s.auto_mask = s.ui_correction = true;
    s.working_scale = 1.f;
    s.passes = 1;
}

// The resolutions the graphics card can shade the outside at (1x1, 2x1, 2x2, 2x4, 4x4 pixels at once)
float OuterStep(float v) {
    float best = 1.f;
    for (float f : {0.7f, 0.5f, 0.35f, 0.25f}) if (std::fabs(v - f) < std::fabs(v - best)) best = f;
    return best;
}

// How wide an eye image games can be asked for. 0: as SteamVR says; kPsvr2: what SteamVR gives a PSVR2 at 100%;
// 4096: one eye of an 8K side-by-side video, and the half, one and a half times and twice of it
constexpr int kPsvr2 = 3400, kEye[] = {0, 2048, kPsvr2, 4096, 6144, 8192};
int EyeStep(int v) { // the nearest of them (the smaller, when it is halfway)
    int best = 0;
    for (int i = 1; i < (int)std::size(kEye); ++i) if (std::abs(v - kEye[i]) < std::abs(v - kEye[best])) best = i;
    return best;
}

constexpr float kNote = 42; // the two small lines at the bottom of a card: what it is for
constexpr float kW = 1090, kH = 912, kSide = 214; // the window's content and its sidebar, unscaled

enum Page : int { kGame, kLook, kPost, kDll };

struct App {
    HWND hwnd = nullptr;
    Context ui;
    Deferred deferred;
    Settings s;
    SettingsWatcher watcher;
    HotkeyService hotkeys{"panel"};
    StatusReader status;
    dll::Checker* dlls = nullptr;
    update::Updater* updater = nullptr;
    bool update_open = false, restart = false; // the "there is a newer build" box; the program was changed for it
    std::wstring update_note;                  // why it cannot start now
    bool painting = false, layer_ok = false;
    int page = kGame;
    std::wstring toast;
    ULONGLONG toast_until = 0;
    install::EyeToolkit toolkit = install::EyeToolkit::NoHeadset;

    void Toast(const std::wstring& t) { toast = t; toast_until = GetTickCount64() + 3500; }
    void Save() { if (!SaveSettings(s)) Toast(L"Nem tudtam elmenteni a beállításokat"); ui.Invalidate(); }
    void NoteSettings() { // into the log: what was set, and every change
        if (!noted) LogSettings(s);
        else LogSettings(s, &noted_s);
        noted = true;
        noted_s = s;
    }
    void NoteDlls() {
        static const char* kState[] = {"not looked at", "ok", "OLD", "MISSING", "BAD", "not needed"};
        std::string all;
        for (int i = 0; i < dll::kCount; ++i) {
            const dll::Row r = dlls->Get(i);
            const int st = (int)r.state;
            all += "\n    " + WideToUtf8(r.file) + " " + WideToUtf8(r.version) + ": " + (st >= 0 && st < 6 ? kState[st] : "?") + " | " + WideToUtf8(r.path) + " | " + WideToUtf8(r.note);
        }
        const std::wstring why = dlls->Error();
        if (!why.empty()) all += "\n    the last action failed: " + WideToUtf8(why);
        if (all == noted_dlls) return;
        noted_dlls = all;
        Log("dll: what the DLL page shows%s", all.c_str());
    }
    bool noted = false;
    Settings noted_s;
    std::string noted_dlls;
    void Refresh() {
        toolkit = install::QueryEyeToolkit(nullptr);
    }
    dll::Paths Paths() const { return {s.nr_dll, s.dlss_sr_dll, s.dlss_rr_dll, s.dlssg_dll, s.vsr_dll}; }
    void TakePaths() { // what the DLL page found or fetched
        const dll::Paths p = dlls->Found();
        if (p.nr == s.nr_dll && p.sr == s.dlss_sr_dll && p.rr == s.dlss_rr_dll && p.fg == s.dlssg_dll && p.vsr == s.vsr_dll) return;
        s.nr_dll = p.nr;
        s.dlss_sr_dll = p.sr;
        s.dlss_rr_dll = p.rr;
        s.dlssg_dll = p.fg;
        s.vsr_dll = p.vsr;
        Save();
    }
    void BrowseNr() {
        wchar_t file[MAX_PATH] = L"nvngx_dlssnr.dll";
        OPENFILENAMEW of{sizeof of};
        of.hwndOwner = hwnd;
        of.lpstrFilter = L"nvngx_dlssnr.dll\0nvngx_dlssnr*.dll\0DLL\0*.dll\0";
        of.lpstrFile = file;
        of.nMaxFile = MAX_PATH;
        of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&of)) dlls->Take(Paths(), file);
    }
    void AskToolkit(bool install) {
        const wchar_t* q = install
            ? L"A PSVR2 Toolkit a headset driverfájlját cseréli le. A Sony eredeti fájlját megtartom mellette, és az Eltávolítás gombbal bármikor visszarakom.\n\nHa utána nem indul a headset a SteamVR-ben, akkor nem fér össze a mostani PS VR2 App verzióval: nyomd meg az Eltávolítást.\n\nMehet?"
            : L"Visszarakom a Sony eredeti driverfájlját. Utána nem lesz szemkövetés.\n\nMehet?";
        if (MessageBoxW(hwnd, q, L"PSVR2 Toolkit", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        if (install) dlls->Fetch(Paths(), dll::kToolkit);
        else dlls->RemoveToolkit(Paths());
    }
    const StatusSlot* Game() { // the VR game PSVR2 Clarity is in now
        const StatusBlock* b = status.Get();
        const StatusSlot* best = nullptr;
        if (b) for (const StatusSlot& k : b->slots)
            if (k.pid && GetTickCount() - k.heartbeat < 3000 && (!best || k.fps > best->fps)) best = &k;
        return best;
    }
    void Paint(float w, float h);
    void UpdateBox(float W, float H);
    bool UpdateBusy() { const update::State u = updater->Get().state; return u == update::State::Fetching || u == update::State::Ready; }
    // the pages; x, w: their column, y: where they start. Each returns where it ends.
    float PageGame(float x, float y, float w, const StatusSlot* game);
    float PageLook(float x, float y, float w);
    float PagePost(float x, float y, float w);
    float PageDll(float x, float y, float w);
    Rect R(float x, float y, float w, float h) const { const float k = ui.Dpi(); return {x * k, y * k - ui.ScrollY(), w * k, h * k}; }
    Rect Side(float x, float y, float w, float h) const { const float k = ui.Dpi(); return {x * k, y * k, w * k, h * k}; }
    // a card with its picture, title and one line about it; `right`: what it keeps free there
    void Head(float x, float y, float w, float h, Pic pic, const std::wstring& title, const std::wstring& about, float right, bool hover = false, bool on = true) {
        ui.Card(R(x, y, w, h), hover);
        const Rect p = R(x + 20, y + 20, 36, 36);
        ui.Art(pic, p.x, p.y, p.w);
        ui.Text(R(x + 74, y + 14, w - 74 - right, 26), title, Font::Title, on ? color::Text : color::Muted);
        ui.Text(R(x + 74, y + 39, w - 74 - right, 22), about, Font::Body, color::Muted);
    }
    // what the setting does, in two small lines at the bottom of its card
    void Note(float x, float bottom, float w, const std::wstring& text) {
        ui.Text(R(x + 20, bottom - kNote + 1, w - 40, kNote - 6), text, Font::Small, color::Soft, 0, true);
    }
    // ...with a switch: the whole card is the switch
    bool Toggle(int id, float x, float y, float w, float h, Pic pic, const std::wstring& title, const std::wstring& about, bool& v, bool enabled = true) {
        const bool plain = h <= 76 + kNote; // (nothing else to press on the card)
        const Rect top = R(x, y, w, plain ? h : 76);
        Head(x, y, w, h, pic, title, about, 90, enabled && plain && ui.Hover(top), enabled);
        ui.Switch(R(x, y, w - 22, 76), v && enabled, enabled);
        if (!ui.Click(id, top, enabled)) return false;
        v = !v;
        return true;
    }
};
App g_app;

std::wstring Wide(const char* c) { return Utf8ToWide(c); }

bool OlderRtx();

float App::PageGame(float x, float y, float w, const StatusSlot* game) {
    int m = s.dlss_sr ? std::clamp(s.dlss_sr_mode, 0, 4) + 1 : 0;
    static const wchar_t* const kDlss[] = {L"Kikapcsolva.", L"Teljes felbontású képből dolgozik (100%). A legszebb, de a leglassabb.",
                                           L"67%-os képből dolgozik, és azt skálázza vissza teljesre.", L"58%-os képből dolgozik, és azt skálázza vissza teljesre.",
                                           L"50%-os képből dolgozik, és azt skálázza vissza teljesre. Gyorsabb, de kevesebb a valódi részlet.",
                                           L"33%-os képből dolgozik, és azt skálázza vissza teljesre. A leggyorsabb, itt a legkevesebb a valódi részlet."};
    Head(x, y, w, 130 + kNote, Pic::Gem, L"DLSS", kDlss[m], 20);
    if (ui.Segmented(10, R(x + 20, y + 73, w - 40, 38), m, {L"Ki", L"DLAA", L"Quality", L"Balanced", L"Performance", L"Ultra Performance"})) {
        s.dlss_sr = m != 0;
        if (m) s.dlss_sr_mode = m - 1;
        Save();
    }
    y += 130 + kNote + 10;
    Note(x, y - 10, w, L"Mesterséges intelligenciával kisimítja a recés éleket, és megszünteti a kép vibrálását. A DLAA-tól jobbra egyre gyorsabb, de egyre kevesebb a részlet. Ha bírja a géped, hagyd DLAA-n.");
    if (Toggle(11, x, y, w, 76 + kNote, Pic::Rays, L"Ray Reconstruction", s.dlss_sr ? L"Több részlet, mint a sima DLSS-szel, de lassabb nála." : L"Ehhez kapcsold be fent a DLSS-t.", s.dlss_rr, s.dlss_sr)) Save();
    y += 76 + kNote + 10;
    Note(x, y - 10, w, L"Az NVIDIA okosabb hálózata dolgozik a sima DLSS helyett: tisztább felületek, több finom részlet. Foveated mellett csak az éles részen fut, körülötte a sima DLSS.");
    Head(x, y, w, (s.vsr ? 130 : 76) + kNote, Pic::Wand, L"RTX Super Resolution", L"Az NVIDIA videójavítója. A 4-es a legszebb, de a leglassabb.", 300);
    if (ui.Segmented(14, R(x + w - 290, y + 19, 270, 38), s.vsr, {L"Ki", L"1", L"2", L"3", L"4"})) Save();
    if (s.vsr) {
        ui.Text(R(x + 74, y + 73, w - 74 - 380, 38), L"Mekkora videót nézel? Játéknál hagyd az elsőn.", Font::Body, color::Soft);
        static const int kVideo[] = {0, 5, 1, 3, 4, 6}; // (settings.hpp)
        int video = (int)(std::find(std::begin(kVideo), std::end(kVideo), s.vsr_source) - kVideo);
        if (ui.Segmented(15, R(x + w - 370, y + 73, 350, 38), video, {L"Játék", L"2K", L"4K", L"6K", L"8K", L"10K"})) { s.vsr_source = kVideo[video]; Save(); }
        y += 54;
    }
    y += 76 + kNote + 10;
    Note(x, y - 10, w, s.vsr ? L"Eltünteti a videó tömörítési hibáit, és élesebbre rajzolja. Az 1-4 az erőssége. A videó méreténél a fájlodhoz legközelebbit válaszd, ebből tudja, mennyi a valódi részlet. Foveated mellett csak az éles részen fut."
                             : L"Főleg videónézéshez: eltünteti a tömörítés kockáit, és élesebbre rajzolja a képet. Az 1-4 az erőssége. Foveated mellett csak az éles részen fut.");
    int fg = s.fg_on ? std::clamp(s.fg_mode, 0, 2) + 1 : 0;
    Head(x, y, w, 76 + kNote, Pic::Forward, L"Frame generation", fg >= 2 && OlderRtx() ? L"RTX 50 alatt a plusz kockákat az FSR csinálja, nem a DLSS." : L"Köztes képkockákat készít, simább tőle a mozgás.", 300);
    if (ui.Segmented(12, R(x + w - 290, y + 19, 270, 38), fg, {L"Ki", L"2x", L"3x", L"4x"})) {
        s.fg_on = fg != 0;
        if (fg) s.fg_mode = fg - 1;
        Save();
    }
    y += 76 + kNote + 10;
    Note(x, y - 10, w, L"A játék két képe közé rajzol továbbiakat: 2x egyet, 3x kettőt, 4x hármat. Ez is a kártyát terheli, ezért a játék saját fps-e csökken tőle, és több videómemória kell hozzá. Foveated mellett az egész képen megy, az éles részen teljes felbontásban.");
    int ew = EyeStep(s.eye_width);
    const std::wstring wide = std::to_wstring(kEye[ew]);
    Head(x, y, w, 76 + kNote, Pic::Gauge, L"Játék felbontása szemenként",
         ew == 0 ? std::wstring(L"Amennyit a SteamVR ad.") : kEye[ew] == kPsvr2 ? wide + L" képpont széles, a SteamVR 100%-a PSVR2-n." : wide + L" képpont széles szemenként.", 380);
    if (ui.Segmented(13, R(x + w - 370, y + 19, 350, 38), ew, {L"Eredeti", L"2048", L"PSVR2", L"4096", L"6144", L"8192"})) { s.eye_width = kEye[ew]; Save(); }
    y += 76 + kNote + 10;
    Note(x, y - 10, w, L"Ekkora képet rajzol a játék. Nagyobb: élesebb, de lassabb. Csak induláskor kérdezi meg, ezért előbb állítsd be és kapcsold be fent, utána indítsd a játékot. A SteamVR saját beállítását a program nem írja át.");

    const bool eye = s.center == CenterMode::EyeTracking;
    const float fh = (s.foveated ? 198 : 76) + kNote;
    if (Toggle(20, x, y, w, fh, Pic::Target, L"Foveated rendering", s.foveated ? L"Csak a kiválasztott rész készül teljes felbontásban, a többi kisebben." : L"Kikapcsolva az egész kép teljes felbontásban készül, ez sokkal lassabb.", s.foveated)) {
        s.vrs = s.foveated && s.outer_scale < 1.f;
        Save();
    } else if (s.foveated) {
        const float col = (w - 40 - 2 * 28) / 3, x2 = x + 20 + col + 28, x3 = x2 + col + 28;
        int c = eye ? 1 : 0;
        ui.Text(R(x + 20, y + 80, col, 20), L"Hol legyen éles?", Font::Label, color::Text);
        if (ui.Segmented(21, R(x + 20, y + 104, col, 38), c, {L"Középen", L"Ahová nézek"})) {
            s.center = c ? CenterMode::EyeTracking : CenterMode::Fixed;
            Save();
        }
        float area = s.fovea_width, outer = s.outer_scale;
        const bool let_go = ui.Slider(22, R(x2, y + 80, col, 50), L"Teljes felbontású rész", area, 0.30f, 1.f, L"%.0f%%", 100.f);
        if (area != s.fovea_width) { s.fovea_width = area; s.fovea_height = std::min(1.f, area * 0.916f); }
        const bool let_go2 = ui.Slider(24, R(x3, y + 80, col, 50), L"A többi felbontása", outer, 0.25f, 1.f, L"%.0f%%", 100.f);
        if (outer != s.outer_scale) { s.outer_scale = OuterStep(outer); s.vrs = s.outer_scale < 1.f; }
        if (let_go || let_go2) Save();
        // does eye tracking work, and if not, why not
        Vec3 dir;
        std::wstring line;
        Pic pic = Pic::Dash;
        bool fix = false;
        if (eye && (SharedGaze(0, dir) || (game && game->gaze))) { line = L"A szemkövetés működik, az éles terület követi a tekintetedet."; pic = Pic::Check; }
        else if (toolkit == install::EyeToolkit::Missing) {
            line = eye ? L"Hiányzik a PSVR2 Toolkit DLL-je, ezért nincs szemkövetés. Addig középen lesz éles." : L"Szemkövetéshez kell a PSVR2 Toolkit DLL-je, az még nincs fent.";
            pic = eye ? Pic::Warn : Pic::Dash;
            fix = true;
        } else if (toolkit == install::EyeToolkit::NoHeadset) { line = L"Nem találom a PlayStation VR2 App programot, PSVR2 szemkövetéshez az is kell."; pic = eye ? Pic::Warn : Pic::Dash; }
        else if (eye) { line = L"A PSVR2 Toolkit megvan, de még nem jön adat. Indítsd el a SteamVR-t, és vedd fel a headsetet."; pic = Pic::Clock; }
        else { line = L"A PSVR2 Toolkit megvan. Szemkövetéshez válaszd az „Ahová nézek” gombot."; pic = Pic::Check; }
        const Rect p = R(x + 20, y + 162, 20, 20);
        ui.Art(pic, p.x, p.y, p.w);
        ui.Text(R(x + 48, y + 160, w - 68 - (fix ? 130 : 0), 24), line, Font::Body, pic == Pic::Warn ? color::Warn : color::Soft);
        if (fix && ui.Button(23, R(x + w - 130, y + 155, 110, 34), L"Megoldás")) { page = kDll; ui.ScrollTop(); }
    }
    y += fh + 14;
    Note(x, y - 14, w, s.foveated ? L"Teljes felbontású rész: mekkora legyen az éles kör. A többi felbontása: a körön kívül mennyire legyen részletes a kép, minél kisebb, annál gyorsabb. Minden bekapcsolt dolog ehhez igazodik."
                                  : L"A szemed csak ott lát élesen, ahová nézel. Ezt használja ki: középen vagy a tekinteted körül teljes a felbontás, a kép szélén kisebb. Ettől lesz a legtöbbel gyorsabb minden, ami fent be van kapcsolva.");
    ui.Text(R(x + 4, y, w - 8, 22), HotkeyText(s.hotkeys[kHkToggleNr]) + L": ki- és bekapcsolás játék közben.  Ha bezárod ezt az ablakot, semmi nem fut tovább.", Font::Small, color::Muted);
    return y + 22;
}

// NVIDIA's DLSS 5 file only starts on RTX 50: on an older card its page has one switch more
bool OlderRtx() {
    static const bool older = [] {
        if (GetEnvironmentVariableW(L"NVR_TEST_OLD_CARD", nullptr, 0)) return true;
        DISPLAY_DEVICEW d{sizeof d};
        bool rtx50 = false, old = false;
        for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &d, 0); ++i) {
            const std::wstring n = d.DeviceString;
            rtx50 = rtx50 || n.find(L"RTX 50") != std::wstring::npos;
            old = old || n.find(L"RTX 20") != std::wstring::npos || n.find(L"RTX 30") != std::wstring::npos || n.find(L"RTX 40") != std::wstring::npos;
        }
        return old && !rtx50;
    }();
    return older;
}

float App::PageLook(float x, float y, float w) {
    if (dlls->Get(dll::kNr).state == dll::State::Missing) {
        Head(x, y, w, 76, Pic::Warn, L"Hiányzik a DLSS 5 fájlja", L"Az nvngx_dlssnr.dll nélkül nincs DLSS 5.", 170);
        if (ui.Button(33, R(x + w - 140, y + 20, 120, 36), L"Megoldás", true)) { page = kDll; ui.ScrollTop(); }
        y += 76 + 10;
    }
    Head(x, y, w, 76 + kNote, Pic::Palette, L"Stílus", L"A DLSS 5 összhatása.", 350);
    if (ui.Segmented(31, R(x + w - 340, y + 19, 320, 38), s.style, {L"Standard", L"Natural", L"Cinematic"})) Save();
    y += 76 + kNote + 10;
    Note(x, y - 10, w, L"Standard: az NVIDIA alapbeállítása. Natural: természetesebb fények és árnyékok. Cinematic: erősebb, filmszerű.");
    Head(x, y, w, 150 + kNote, Pic::Sliders, L"Mennyire szóljon bele?", L"Azonnal látszik a headsetben, amikor elengeded a csúszkát.", 20);
    const float third = (w - 40 - 48) / 3;
    if (ui.Slider(30, R(x + 20, y + 82, third, 50), L"Erősség", s.intensity, 0.f, 1.f, L"%.0f%%", 100.f)) Save();
    if (ui.Slider(34, R(x + 20 + third + 24, y + 82, third, 50), L"Részletesség", s.local_structure, 0.f, 1.f, L"%.0f%%", 100.f)) Save();
    if (ui.Slider(35, R(x + 20 + 2 * (third + 24), y + 82, third, 50), L"Fény-árnyék", s.local_tone, 0.f, 1.f, L"%.0f%%", 100.f)) Save();
    y += 150 + kNote + 10;
    Note(x, y - 10, w, L"Erősség: mennyi látszik a DLSS 5 munkájából, 0%-on az eredeti képet látod. Részletesség: mennyire rajzolja újra a felületeket, a bőrt, a hajat. Fény-árnyék: mennyire nyúljon a fényekhez és a színekhez.");
    Head(x, y, w, 76 + kNote, Pic::Gauge, L"Modell", L"Az új kb. ugyanolyan szép, és gyorsabb.", 350);
    int old = s.preset == 1 ? 1 : 0;
    if (ui.Segmented(36, R(x + w - 340, y + 19, 320, 38), old, {L"Új", L"Régi"})) { s.preset = old ? 1 : 0; Save(); }
    y += 76 + kNote + 10;
    Note(x, y - 10, w, L"Melyik hálózat készítse a képet. Az NVIDIA a DLSS 5 frissítésével adott ki egy gyorsabbat, a régi az első kiadásból való. Ha nem tetszik az egyik, próbáld ki a másikat.");
    Head(x, y, w, 76 + kNote, Pic::Clock, L"Melyik képkockán fusson?", L"Mindegyiken a legszebb. Ritkábban gyorsabb.", 350);
    int often = std::clamp(s.nr_cadence, 1, 4) - 1;
    if (ui.Segmented(32, R(x + w - 340, y + 19, 320, 38), often, {L"Mindegyik", L"Minden 2.", L"Minden 3.", L"Minden 4."})) { s.nr_cadence = often + 1; Save(); }
    y += 76 + kNote + 10;
    Note(x, y - 10, w, L"A DLSS 5 a leglassabb az egészben. Ha csak minden második képen fut, közben az előző eredményét viszi tovább a fejed mozgásával: jóval gyorsabb, de mozgó dolgoknál kicsit lemaradhat.");
    if (OlderRtx()) {
        if (Toggle(38, x, y, w, 76, Pic::Warn, L"Fusson RTX 20, 30 és 40-es kártyán is", L"Az NVIDIA csak RTX 50-re adta ki a DLSS 5-öt. Ha nem megy, indítsd újra vele a játékot.", s.arch_spoof)) Save();
        y += 76 + 10;
    }
    y += 6;
    if (ui.Button(37, R(x, y, 260, 40), L"Vissza az alapra")) { BaseLook(s); Save(); Toast(L"Visszaállítva az alapra"); }
    ui.Text(R(x + 276, y, w - 276, 40), L"Ez az oldal csak a DLSS 5 kapcsolóval együtt számít.", Font::Small, color::Muted);
    return y + 40;
}

float App::PagePost(float x, float y, float w) {
    if (Toggle(40, x, y, w, 76 + kNote, Pic::Sliders, L"Post-processing", L"A két nagy kapcsoló nélkül is működik.", s.post)) Save();
    y += 76 + kNote + 10;
    Note(x, y - 10, w, L"Egyszerű képjavítás a kész képen: élesség, kontraszt, színek. Alig kerül fps-be, és nem kell hozzá se DLSS, se DLSS 5.");
    ui.Card(R(x, y, w, 180));
    auto about = [&](float ax, float ay, float aw, const wchar_t* text) { ui.Text(R(ax, ay, aw, 18), text, Font::Small, color::Soft); };
    const float half = (w - 40 - 32) / 2, x2 = x + 20 + half + 32;
    if (ui.Slider(41, R(x + 20, y + 14, half, 50), L"Élesítés", s.post_sharpen, 0.f, 1.f, L"%.0f%%", 100.f, s.post)) Save();
    if (ui.Slider(42, R(x2, y + 14, half, 50), L"Részletek", s.post_detail, 0.f, 1.f, L"%.0f%%", 100.f, s.post)) Save();
    if (ui.Slider(43, R(x + 20, y + 96, half, 50), L"Kontraszt", s.post_contrast, -0.5f, 0.5f, L"%+.0f%%", 100.f, s.post)) Save();
    if (ui.Slider(44, R(x2, y + 96, half, 50), L"Színek", s.post_saturation, 0.f, 2.f, L"%.0f%%", 100.f, s.post)) Save();
    about(x + 20, y + 64, half, L"Az éleket emeli ki. Sokra húzva szemcsés lesz a kép.");
    about(x2, y + 64, half, L"A finom mintákat erősíti, például szövetet, bőrt, falat.");
    about(x + 20, y + 146, half, L"Nagyobb különbség a sötét és a világos között. 0% az eredeti.");
    about(x2, y + 146, half, L"Mennyire legyenek élénkek. 100% az eredeti, 0% fekete-fehér.");
    y += 180 + 10;
    const float dh = (s.depth_boost ? 134 : 76) + kNote;
    if (Toggle(45, x, y, w, dh, Pic::Cube, L"3D mélység", L"Mélyebbnek látszik a kép. Csak a két nagy kapcsoló egyikével együtt működik.", s.depth_boost)) Save();
    else if (s.depth_boost && ui.Slider(46, R(x + 20, y + 78, w - 40, 50), L"Erőssége", s.depth_shift, 0.f, 1.f, L"%.0f%%", 100.f)) Save();
    Note(x, y + dh, w, L"A két szem képét kicsit eltolja egymáshoz képest, ettől a közeli dolgok jobban kiemelkednek. Ha fáraszt, vagy duplán látsz tőle, vedd kisebbre. Nem lassít.");
    return y + dh;
}

float App::PageDll(float x, float y, float w) {
    const bool busy = dlls->Busy();
    bool need = false;
    for (int i = 0; i < dll::kToolkit; ++i) { const dll::State st = dlls->Get(i).state; need |= st == dll::State::Missing || st == dll::State::Old || st == dll::State::Bad; }
    const std::wstring latest = dlls->Latest(), err = dlls->Error();
    ui.Text(R(x, y, w - 380, 26), L"Megvan minden fájl?", Font::Title, color::Text);
    ui.Text(R(x, y + 24, w - 380, 22), latest.empty() ? L"Az Ellenőrzés az NVIDIA oldalán is megnézi, van-e újabb." : L"Az NVIDIA legújabb kiadása most: " + latest, Font::Body, color::Muted);
    if (ui.Button(60, R(x + w - 366, y + 4, 190, 40), L"Hiányzók letöltése", false, !busy && need)) dlls->Fetch(Paths(), -1);
    if (ui.Button(61, R(x + w - 166, y + 4, 166, 40), busy ? L"Dolgozom…" : L"Ellenőrzés", true, !busy)) dlls->Check(Paths(), true);
    y += 58;
    static const wchar_t* const kWhat[dll::kCount] = {
        L"A DLSS 5 hálózata, a fenti DLSS 5 kapcsolóhoz kell.", L"A DLSS sorhoz kell, a DLAA-tól az Ultra Performance-ig.",
        L"A Ray Reconstruction kapcsolóhoz kell.", L"A köztes képkockákhoz kell. Ha nincs meg, az FSR készíti őket.",
        L"Az RTX Super Resolution 1-4 fokozatához kell.", L"Ettől tudja a program, hová nézel. A headset driverfájlját cseréli, az eredetit megtartja.",
        L"Ezek kötik be a programot a játékokba. Nélkülük semmi nem megy."};
    for (int i = 0; i < dll::kCount; ++i) {
        const dll::Row r = dlls->Get(i);
        const bool bad = r.state == dll::State::Missing || r.state == dll::State::Old || r.state == dll::State::Bad;
        const float bw = i == dll::kNr ? 256 : 130;
        const bool btn = (i < dll::kToolkit && bad) || (i == dll::kToolkit && (r.state == dll::State::Missing || r.state == dll::State::Ok));
        ui.Card(R(x, y, w, 92));
        const Rect p = R(x + 20, y + 31, 30, 30);
        ui.Art(r.state == dll::State::Ok ? Pic::Check : r.state == dll::State::Unknown ? Pic::Clock : r.state == dll::State::NotNeeded ? Pic::Dash : r.state == dll::State::Old ? Pic::Warn : Pic::Cross, p.x, p.y, p.w);
        const float tw = w - 66 - (btn ? bw + 34 : 20);
        ui.Text(R(x + 66, y + 10, tw, 26), std::wstring(r.name) + (r.version.empty() ? L"" : L"  " + r.version), Font::Title, color::Text);
        if (r.progress >= 0) {
            ui.Fill(R(x + 66, y + 48, tw, 6), color::Well, 3 * ui.Dpi());
            ui.Fill(R(x + 66, y + 48, tw * std::max(2, r.progress) / 100.f, 6), color::Green, 3 * ui.Dpi());
        } else {
            ui.Text(R(x + 66, y + 35, tw, 22), std::wstring(r.file) + L"  ·  " + (r.note.empty() ? L"Ellenőrzöm…" : r.note), Font::Body, bad && i != dll::kToolkit ? color::Warn : color::Muted);
        }
        ui.Text(R(x + 66, y + 59, tw, 20), kWhat[i], Font::Small, color::Soft);
        if (btn && i == dll::kNr) {
            if (ui.Button(70, R(x + w - bw - 20, y + 27, 146, 38), L"Keresés a gépen", true, !busy)) dlls->Fetch(Paths(), i);
            if (ui.Button(71, R(x + w - 120, y + 27, 100, 38), L"Tallózás", false, !busy)) deferred.Later([this] { BrowseNr(); });
        } else if (btn && i == dll::kToolkit) {
            const bool have = r.state == dll::State::Ok;
            if (ui.Button(72, R(x + w - bw - 20, y + 27, bw, 38), have ? L"Eltávolítás" : L"Telepítés", !have, !busy)) deferred.Later([this, have] { AskToolkit(!have); });
        } else if (btn && ui.Button(73 + i, R(x + w - bw - 20, y + 27, bw, 38), r.state == dll::State::Missing ? L"Letöltés" : L"Frissítés", true, !busy)) dlls->Fetch(Paths(), i);
        y += 92 + 8;
    }
    if (!err.empty()) {
        const Rect p = R(x + 4, y + 6, 22, 22);
        ui.Art(Pic::Warn, p.x, p.y, p.w);
        ui.Text(R(x + 34, y + 5, w - 40, 44), err, Font::Body, color::Warn, 0, true);
        y += 40;
    }
    return y;
}

void App::Paint(float width, float height) {
    const float k = ui.Dpi(), W = width / k, H = height / k, x = kSide + 24, w = W - x - 24;
    const bool nr = s.enabled && !s.dlss_only, only = s.enabled && s.dlss_only;
    const StatusSlot* game = Game();
    ui.Block(update_open);

    // ---- the two switches, one at a time
    float y = 22;
    const float half = (w - 14) / 2;
    auto big = [&](int id, float bx, Pic pic, const wchar_t* name, const wchar_t* what, bool on) {
        const Rect r = R(bx, y, half, 92);
        if (on) {
            ui.Fill({r.x, r.y + 3 * k, r.w, r.h}, 0x40000000, 10 * k);
            ui.Fill(r, color::GreenEdge, 10 * k);
            ui.Gradient({r.x, r.y + k, r.w, r.h - k}, color::GreenTop, color::GreenBottom, 10 * k);
        } else ui.Card(r, ui.Hover(r));
        const Rect p = R(bx + 20, y + 25, 42, 42);
        ui.Art(pic, p.x, p.y, p.w);
        ui.Text(R(bx + 78, y + 16, half - 160, 32), name, Font::Hero, color::Text);
        ui.Text(R(bx + 78, y + 48, half - 160, 24), what, Font::Body, on ? 0xFFEAF5DF : color::Muted);
        const Rect sw = R(bx, y, half - 20, 92);
        if (on) { // (white on the green card)
            const float sw_w = 58 * k, sw_h = 32 * k;
            const Rect t{sw.r() - sw_w, sw.y + (sw.h - sw_h) / 2, sw_w, sw_h};
            ui.Fill(t, 0xFFFFFFFF, sw_h / 2);
            ui.Circle(t.r() - sw_h / 2, t.y + sw_h / 2, sw_h / 2 - 4 * k, color::GreenBottom);
        } else ui.Switch(sw, false, true, 58.f / 46.f);
        return ui.Click(id, r);
    };
    if (big(1, x, Pic::Bolt, L"DLSS 5", L"DLSS 5, meg amit lent bekapcsolsz", nr)) {
        s.enabled = !nr;
        s.dlss_only = false;
        Save();
    }
    if (big(2, x + half + 14, Pic::Gem, L"Without DLSS 5", L"Csak az, amit lent bekapcsolsz", only)) {
        s.enabled = !only;
        s.dlss_only = true;
        Save();
    }
    y += 92 + 10;
    const bool trouble = s.enabled && game && game->state >= 4, warn = (s.enabled || s.post) && game && game->message[0] == '!';
    // what is switched on but has no file yet: said here, before a game is started for nothing
    std::wstring gone;
    if (s.enabled) {
        auto need = [&](bool on, int i, const wchar_t* name) {
            if (on && dlls->Get(i).state == dll::State::Missing) gone += (gone.empty() ? L"" : L", ") + std::wstring(name);
        };
        need(!s.dlss_only, dll::kNr, L"DLSS 5");
        need(s.dlss_sr, dll::kSr, L"DLSS");
        need(s.dlss_sr && s.dlss_rr, dll::kRr, L"Ray Reconstruction");
        need(s.vsr > 0, dll::kVsr, L"RTX Super Resolution");
    }
    std::wstring line = !gone.empty() ? L"Hiányzik a DLL-je, ezért nem fog menni: " + gone + L". A DLL-ek oldalon pótolható."
                        : warn ? Wide(game->message + 1)
                        : trouble ? L"Hiba: " + Wide(game->message)
                        : s.enabled ? (game ? L"Be van kapcsolva, fut a játékban." : L"Be van kapcsolva. Indíts el egy VR játékot, abban fog futni.")
                        : s.post    ? L"Mindkettő ki van kapcsolva, csak a Post-processing fut."
                                    : L"Mindkettő ki van kapcsolva, a játék eredeti képét látod.";
    ui.Text(R(x + 4, y, w - 8, 22), line, Font::Body, warn || !gone.empty() ? color::Warn : trouble ? color::Bad : s.enabled ? color::Good : color::Muted);
    y += 22 + 12;
    const float end = page == kLook ? PageLook(x, y, w) : page == kPost ? PagePost(x, y, w) : page == kDll ? PageDll(x, y, w) : PageGame(x, y, w, game);
    ui.SetContentHeight((end + 20) * k);

    // ---- the sidebar
    ui.Fill(Side(0, 0, kSide, H), color::Side);
    const Rect home = Side(10, 10, kSide - 20, 56); // the logo leads to the first page
    if (ui.Hover(home)) ui.Fill(home, 0xFF302E2B, 7 * k);
    if (ui.Click(79, home)) { page = kGame; ui.ScrollTop(); ui.Invalidate(); }
    const Rect logo = Side(20, 20, 34, 34);
    ui.Art(Pic::Headset, logo.x, logo.y, logo.w);
    static const std::wstring app = APP_NAME_W; // "PSVR2" in white, the rest of it in green
    const size_t cut = std::min(app.find(L' '), app.size());
    ui.Text(Side(60, 10, 80, 38), app.substr(0, cut), Font::Title, color::Text);
    ui.Text(Side(60 + ui.TextWidth(app.substr(0, cut) + L" ", Font::Title) / k, 10, 90, 38), app.substr(std::min(cut + 1, app.size())), Font::Title, color::Good);
    ui.Text(Side(60, 39, 80, 18), AppVersionW(), Font::Small, color::Muted);
    struct { Pic pic; const wchar_t* name; } nav[] = {{Pic::Bolt, L"Játék"}, {Pic::Palette, L"DLSS 5 kinézete"}, {Pic::Sliders, L"Post-processing"}, {Pic::Box, L"DLL-ek"}};
    for (int i = 0; i < 4; ++i) {
        const Rect r = Side(10, 78 + i * 50.f, kSide - 20, 44), p = Side(22, 88 + i * 50.f, 24, 24);
        if (page == i) ui.Fill(r, 0xFF3A3835, 7 * k);
        else if (ui.Hover(r)) ui.Fill(r, 0xFF302E2B, 7 * k);
        ui.Art(nav[i].pic, p.x, p.y, p.w);
        ui.Text(Side(58, 78 + i * 50.f, kSide - 90, 44), nav[i].name, Font::Label, page == i ? color::Text : color::Soft);
        if (ui.Click(80 + i, r)) { page = i; ui.ScrollTop(); ui.Invalidate(); }
    }
    for (int i = 0; i < dll::kToolkit; ++i) { // something is missing or old
        const dll::State st = dlls->Get(i).state;
        if (st != dll::State::Missing && st != dll::State::Old && st != dll::State::Bad) continue;
        const Rect p = Side(kSide - 40, 78 + (int)kDll * 50.f + 12, 20, 20);
        ui.Art(Pic::Warn, p.x, p.y, p.w);
        break;
    }
    ui.Card(Side(12, H - 190, kSide - 24, 72));
    std::wstring name = L"Nincs VR játék", sub = L"Indíts el egyet";
    uint32_t dot = color::Faint;
    if (!layer_ok) { name = L"Nem tudok csatlakozni"; sub = L"Nézd meg a DLL-ek oldalt"; dot = color::Bad; }
    else if (game) {
        name = Wide(game->exe);
        if (name.size() > 4 && _wcsicmp(name.c_str() + name.size() - 4, L".exe") == 0) name.resize(name.size() - 4);
        wchar_t b[96];
        swprintf(b, 96, L"%.0f fps  ·  %ux%u", game->fps, game->eye_w, game->eye_h);
        sub = b;
        dot = s.enabled || s.post ? color::Good : color::Muted;
    }
    ui.Circle(30 * k, (H - 190 + 25) * k, 5 * k, dot);
    ui.Text(Side(42, H - 190 + 12, kSide - 62, 26), name, Font::Label, color::Text);
    ui.Text(Side(42, H - 190 + 36, kSide - 62, 22), sub, Font::Small, color::Muted);
    if (ui.Button(51, Side(12, H - 104, kSide - 24, 40), updater->Get().state == update::State::Checking ? L"Keresem..." : L"Frissítések keresése")) updater->Check(true);
    if (ui.Button(50, Side(12, H - 56, kSide - 24, 40), L"Napló")) deferred.Later([this] {
        ShellExecuteW(hwnd, nullptr, L"explorer.exe", (L"\"" + LogDir() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    });
    if (GetTickCount64() < toast_until) {
        const float tw = ui.TextWidth(toast, Font::Label) / k + 44;
        const Rect r = Side(kSide + (W - kSide - tw) / 2, H - 62, tw, 40);
        ui.Fill({r.x, r.y + 3 * k, r.w, r.h}, 0x60000000, 9 * k);
        ui.Fill(r, 0xFF1D1C1A, 9 * k);
        ui.Stroke(r, 0xFF5E5B57, 9 * k, k);
        ui.Text(r, toast, Font::Label, color::Text, 1);
    }
    if (update_open) {
        ui.Block(false);
        UpdateBox(W, H);
        ui.Block(update_open);
    }
}

// "There is a newer build": asked every time the window opens, until the tick says not to
void App::UpdateBox(float W, float H) {
    const float k = ui.Dpi(), w = 460, h = 262, x = (W - w) / 2, y = std::max(8.f, (H - h) / 2);
    const update::View v = updater->Get();
    const bool busy = UpdateBusy();
    ui.Fill(Side(0, 0, W, H), 0xA0000000);
    const Rect box = Side(x, y, w, h);
    ui.Fill({box.x, box.y + 5 * k, box.w, box.h}, 0x60000000, 10 * k);
    ui.Card(box);
    const Rect p = Side(x + 22, y + 22, 36, 36);
    ui.Art(Pic::Headset, p.x, p.y, p.w);
    wchar_t b[96];
    swprintf(b, 96, L"Nálad: %ls  ·  Elérhető: build %03d", AppVersionW(), v.build);
    ui.Text(Side(x + 74, y + 16, w - 94, 26), L"Új verzió érhető el", Font::Title, color::Text);
    ui.Text(Side(x + 74, y + 42, w - 94, 22), b, Font::Body, color::Muted);
    if (busy) {
        swprintf(b, 96, L"Letöltés... %d%%", v.progress);
        ui.Text(Side(x + 24, y + 82, w - 48, 20), v.state == update::State::Ready ? L"Kész, újraindul..." : b, Font::Small, color::Soft);
        ui.Fill(Side(x + 24, y + 108, w - 48, 8), color::Well, 4 * k);
        ui.Fill(Side(x + 24, y + 108, (w - 48) * v.progress / 100.f, 8), color::Green, 4 * k);
    } else {
        const std::wstring bad = !update_note.empty() ? update_note : v.state == update::State::Failed ? v.error : L"";
        ui.Text(Side(x + 24, y + 80, w - 48, 42), bad.empty() ? L"A program letölti, kicseréli magát, és újraindul. Minden beállításod megmarad." : bad, Font::Small, bad.empty() ? color::Soft : color::Bad, 0, true);
    }
    const Rect row = Side(x + 16, y + 134, w - 32, 48), tick = Side(x + 24, y + 142, 20, 20);
    if (ui.Hover(row) && !busy) ui.Fill(row, 0x14FFFFFF, 7 * k);
    if (s.update_notice) { ui.Fill(tick, color::Well, 5 * k); ui.Stroke(tick, 0xFF6F6C68, 5 * k, k); }
    else ui.Art(Pic::Check, tick.x, tick.y, tick.w);
    ui.Text(Side(x + 56, y + 137, w - 90, 22), L"Ne jelenjen meg többé", Font::Label, color::Text);
    ui.Text(Side(x + 56, y + 158, w - 90, 18), L"A Frissítések keresése gombbal akkor is megnézheted.", Font::Small, color::Muted);
    if (ui.Click(60, row, !busy)) { s.update_notice = !s.update_notice; Save(); }
    if (ui.Button(61, Side(x + w - 138, y + h - 60, 118, 40), L"Később", false, !busy)) { update_open = false; ui.Invalidate(); }
    if (ui.Button(62, Side(x + w - 272, y + h - 60, 124, 40), L"Frissítés", true, !busy)) {
        update_note = Game() ? L"Fut egy VR játék. Zárd be, és nyomd meg újra." : L"";
        if (update_note.empty()) updater->Fetch();
        ui.Invalidate();
    }
}

// The program's own values, and on them only what this window shows: nothing hidden in the file can change what a
// switch or a slider here promises. Everything starts switched off, and is left switched off.
void Clean(Settings& s) {
    if (s.fork_rev < 1) { // the first start of this version, once
        const auto old = s.profiles.find(L"playavr.exe");
        s.eye_width = old != s.profiles.end() ? old->second.eye_width : 0;
        UseProfile(s, L"playavr.exe"); // the values used so far (PLAY'A's) become everyone's
        s.depth_boost = false;
        s.dlss_sr = s.dlss_rr = true; // DLAA and Ray Reconstruction
        s.dlss_sr_mode = 0;
        s.foveated = true;
        s.center = CenterMode::EyeTracking;
        s.fg_mode = 0;
        BaseLook(s);
    }
    Settings d;
    BaseLook(d);
    d.fork_rev = 1;
    d.update_notice = s.update_notice; d.shortcut_for = s.shortcut_for;
    // the Game page
    d.dlss_only = s.dlss_only;
    d.dlss_sr = s.dlss_sr; d.dlss_sr_mode = s.dlss_sr_mode; d.dlss_rr = s.dlss_rr;
    d.fg_on = s.fg_on; d.fg_mode = std::min(s.fg_mode, 2);
    d.eye_width = kEye[EyeStep(s.eye_width)];
    d.vsr = s.vsr; d.vsr_source = s.vsr_source == 2 ? 3 : s.vsr_source; // (5.7K is not offered any more: 6K)
    d.foveated = s.foveated; d.center = s.center;
    d.fovea_width = std::max(0.3f, s.fovea_width); d.fovea_height = std::min(1.f, d.fovea_width * 0.916f);
    d.outer_scale = OuterStep(s.outer_scale);
    // the DLSS 5 page
    d.style = s.style; d.intensity = s.intensity; d.local_structure = s.local_structure; d.local_tone = s.local_tone;
    d.preset = s.preset == 1 ? 1 : 0; d.nr_cadence = s.nr_cadence; d.arch_spoof = s.arch_spoof;
    // the picture page
    d.post_sharpen = s.post_sharpen; d.post_detail = s.post_detail; d.post_contrast = s.post_contrast; d.post_saturation = s.post_saturation;
    d.depth_boost = s.depth_boost; d.depth_shift = s.depth_shift;
    // the DLL page, the hotkey
    d.nr_dll = s.nr_dll; d.dlss_sr_dll = s.dlss_sr_dll; d.dlss_rr_dll = s.dlss_rr_dll; d.dlssg_dll = s.dlssg_dll; d.vsr_dll = s.vsr_dll;
    for (int i = 0; i < kHotkeyCount; ++i) d.hotkeys[i] = i == kHkToggleNr ? s.hotkeys[i] : Hotkey{};
    // how it does it
    d.enabled = d.post = false;
    d.post_without_nr = true;
    d.roundness = 1.f; d.feather = 0.2f; // an ellipse with a soft edge
    d.periph_nr = true;   // the outside gets DLSS 5 / DLSS too, at its own resolution: no visible edge
    d.vrs = d.foveated && d.outer_scale < 1.f;
    d.fg_method = 2;      // DLSS Frame Generation
    d.fg_quality = 2;
    d.post_global = d.depth_global = d.world_global = true;
    // what a game may need in the file itself ([advanced]): kept
    d.engine_host = s.engine_host;
    d.d3d12_state_openxr = s.d3d12_state_openxr; d.d3d12_state_openvr = s.d3d12_state_openvr; d.d3d12_state_oculus = s.d3d12_state_oculus;
    d.vk_layout_openxr = s.vk_layout_openxr; d.vk_layout_openvr = s.vk_layout_openvr; d.vk_layout_oculus = s.vk_layout_oculus;
    d.profiles = s.profiles;
    for (auto& [g, p] : d.profiles) { p.fov_off = false; p.cam_x = p.cam_y = p.cam_z = 0.f; p.fg_aer = 0; p.fg_aer_swap = false; }
    StoreProfile(d);
    s = d;
}

// The compiled shaders that come with the program (shaders\ next to it): in place before the first game needs them
void PlaceShaders() {
    wchar_t exe[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    std::wstring from = exe;
    from = from.substr(0, from.find_last_of(L'\\') + 1) + L"shaders\\";
    const std::wstring to = DataDir() + L"\\shadercache\\";
    CreateDirectoryW(to.c_str(), nullptr);
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((from + L"*.cso").c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do CopyFileW((from + d.cFileName).c_str(), (to + d.cFileName).c_str(), TRUE); while (FindNextFileW(h, &d)); // (never over one that is there)
    FindClose(h);
}

void CloseDown() {
    install::SetAppLayer(false);
    g_app.s.enabled = g_app.s.post = false;
    SaveSettings(g_app.s);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App& a = g_app;
    if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) { a.ui.Pointer(); return TRUE; }
    if (a.ui.Message(msg, wp, lp)) return 0;
    switch (msg) {
    case WM_CREATE:
        a.hwnd = hwnd;
        a.ui.Attach(hwnd);
        a.dlls = new dll::Checker(hwnd); // (lives as long as the program: its thread may still run)
        a.dlls->Check(a.Paths(), false);
        a.updater = new update::Updater(hwnd);
        if (a.s.update_notice) a.updater->Check(false);
        StyleWindow(hwnd);
        SetTimer(hwnd, 1, 500, nullptr);
        SetTimer(hwnd, 2, 3000, nullptr);
        SetTimer(hwnd, 3, 40, nullptr);
        return 0;
    case kHotkeyFiredMsg:
        if (!a.ui.AnyActive()) { LoadSettings(a.s); UseProfile(a.s, L""); }
        a.watcher.Poll(a.s);
        a.Toast(HotkeyStateText((int)wp, a.s));
        a.ui.Invalidate();
        return 0;
    case dll::kChanged:
        if (!a.dlls->Busy()) { a.TakePaths(); a.Refresh(); a.NoteDlls(); }
        a.ui.Invalidate();
        return 0;
    case update::kChanged: {
        const update::View v = a.updater->Get();
        if (v.state == update::State::Ready && !a.restart) {
            if (a.updater->Swap()) { a.restart = true; DestroyWindow(hwnd); return 0; }
        } else if (v.state == update::State::Found) { a.update_open = true; a.update_note.clear(); }
        else if (!a.update_open && v.by_hand && v.state == update::State::None) a.Toast(std::wstring(L"Nincs újabb, a legfrissebb van meg (") + AppVersionW() + L")");
        else if (!a.update_open && v.by_hand && v.state == update::State::Failed) a.Toast(v.error);
        a.ui.Invalidate();
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE && a.update_open && !a.UpdateBusy()) { a.update_open = false; a.ui.Invalidate(); }
        return 0;
    case kRunDeferred:
        a.deferred.Run();
        a.ui.Invalidate();
        return 0;
    case WM_TIMER:
        if (wp == 3) { a.hotkeys.Poll(a.s); return 0; }
        if (wp == 1 && !a.ui.AnyActive()) a.watcher.Poll(a.s); // (changed by the hotkey)
        if (wp == 1 && !a.ui.AnyActive()) a.NoteSettings();
        if (wp == 2) a.Refresh();
        if (!a.ui.AnyActive()) a.ui.Invalidate();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (!a.painting) { // never paint inside a paint
            a.painting = true;
            RECT r;
            GetClientRect(hwnd, &r);
            a.ui.BeginFrame(dc, r.right, r.bottom);
            a.Paint((float)r.right, (float)r.bottom);
            a.ui.EndFrame();
            a.painting = false;
            a.deferred.Schedule(hwnd);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)lp)->ptMinTrackSize = POINT{(LONG)(1010 * a.ui.Dpi()), (LONG)(480 * a.ui.Dpi())};
        return 0;
    case WM_ENDSESSION: // (Windows shuts down with the window open: no WM_DESTROY comes)
        if (wp) CloseDown();
        return 0;
    case WM_DESTROY:
        CloseDown();
        a.ui.Detach();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR args, int show) {
    DWORD before = 0; // started by the build this one replaced: that one closes first
    if (args && swscanf(args, L"/frissitve %lu", &before) == 1)
        if (HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, before)) { WaitForSingleObject(p, 15000); CloseHandle(p); }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    // (the layer and the hook look for this name: they work only while it exists)
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\" APP_ID_W L".ControlPanel");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND w = FindWindowW(APP_ID_W L".Control", nullptr)) { ShowWindow(w, SW_RESTORE); SetForegroundWindow(w); }
        return 0;
    }
    App& a = g_app;
    LoadSettings(a.s);
    Clean(a.s);
    a.Refresh();
    const std::wstring me = install::ExeDir() + L"\\" APP_ID_W L".exe";
    const bool first = _wcsicmp(a.s.shortcut_for.c_str(), me.c_str()) != 0; // the first start from here
    a.s.shortcut_for = me;
    SaveSettings(a.s);
    update::CleanUp();
    PlaceShaders();
    LogInit("app");
    a.NoteSettings();
    a.watcher.Poll(a.s);
    std::thread([first] { install::DesktopShortcut(first); }).detach();
    a.layer_ok = install::SetAppLayer(true);
    Log("window: opened, the OpenXR / Vulkan layers are %s", a.layer_ok ? "registered" : "NOT REGISTERED");
    // SteamVR (OpenVR) games: found and joined by a thread of this window, gone with it
    static HANDLE quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE games = CreateThread(nullptr, 0, &GameWatchThread, quit, 0, nullptr);
    HANDLE trace = CreateThread(nullptr, 0, &TraceThread, quit, 0, nullptr);

    WNDCLASSEXW wc{sizeof wc};
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = wc.hIconSm = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0x30, 0x2E, 0x2B));
    wc.lpszClassName = APP_ID_W L".Control";
    RegisterClassExW(&wc);
    UINT dpi = 96;
    if (HDC dc = GetDC(nullptr)) { dpi = GetDeviceCaps(dc, LOGPIXELSX); ReleaseDC(nullptr, dc); }
    const float sc = dpi / 96.f;
    RECT work, r{0, 0, (LONG)(kW * sc), (LONG)(kH * sc)};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    AdjustWindowRectEx(&r, WS_OVERLAPPEDWINDOW, FALSE, 0);
    const int w = std::min<int>(r.right - r.left, work.right - work.left), h = std::min<int>(r.bottom - r.top, work.bottom - work.top);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, APP_NAME_W, WS_OVERLAPPEDWINDOW, work.left + (work.right - work.left - w) / 2,
                                work.top + (work.bottom - work.top - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) { TranslateMessage(&m); DispatchMessageW(&m); }
    SetEvent(quit);
    if (games) WaitForSingleObject(games, 1500);
    if (trace) WaitForSingleObject(trace, 1500);
    Log("window: closed");
    if (a.restart) { // the new build, in the place of this one
        CloseHandle(single);
        std::wstring cmd = L"\"" + me + L"\" /frissitve " + std::to_wstring(GetCurrentProcessId());
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(me.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, install::ExeDir().c_str(), &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
        else Log("update: the new build did not start (%lu)", GetLastError());
    }
    return 0;
}
