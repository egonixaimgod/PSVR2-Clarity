// PSVR2 Clarity - GPL-3.0-or-later
//
// Tiny immediate-mode UI on GDI+: a calm dark look - warm greys, soft rounded cards with a light top edge, green
// for what is on, small coloured pictures. DPI-aware. Coordinates are window pixels; S() scales a design size.
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace nvr::ui {

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float r() const { return x + w; }
    float b() const { return y + h; }
    bool Contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

namespace color {
constexpr uint32_t Bg = 0xFF302E2B;       // the page
constexpr uint32_t Side = 0xFF262522;     // the sidebar, wells
constexpr uint32_t CardTop = 0xFF3E3C39, CardBottom = 0xFF363431, CardEdge = 0xFF4B4946;
constexpr uint32_t Well = 0xFF262522;     // tracks, segmented rows
constexpr uint32_t Off = 0xFF5A5854;      // a switch that is off
constexpr uint32_t Text = 0xFFFFFFFF, Soft = 0xFFC9C7C4, Muted = 0xFF9E9B97, Faint = 0xFF6F6C68;
constexpr uint32_t Green = 0xFF81B64C, GreenTop = 0xFF85BB4F, GreenBottom = 0xFF5F9A49, GreenEdge = 0xFFA4D06F;
constexpr uint32_t Good = 0xFF96C95F, Warn = 0xFFF2B33D, Bad = 0xFFF0625A;
} // namespace color

enum class Font { Body, Small, Label, Title, Hero, Big, kCount };
// Small coloured pictures (Context::Art)
enum class Pic { Headset, Bolt, Gem, Rays, Forward, Target, Palette, Sliders, Cube, Box, Check, Cross, Warn, Dash, Clock, Gauge, Wand };

class Context {
public:
    void Attach(HWND hwnd);
    void Detach();
    bool Message(UINT msg, WPARAM wp, LPARAM lp); // true: handled
    void BeginFrame(HDC target, int width, int height);
    void EndFrame();
    float Dpi() const { return scale_; }
    float S(float v) const { return v * scale_; }
    // the wheel scrolls the page: what is drawn at y belongs at y - ScrollY()
    float ScrollY() const { return scroll_; }
    void SetContentHeight(float h) { content_h_ = h; }
    void ScrollTop() { scroll_ = 0; }

    void Fill(const Rect& r, uint32_t argb, float radius = 0);
    void Gradient(const Rect& r, uint32_t top, uint32_t bottom, float radius);
    void Stroke(const Rect& r, uint32_t argb, float radius = 0, float width = 1);
    void Circle(float cx, float cy, float rad, uint32_t argb);
    void Card(const Rect& r, bool hover = false);  // the raised grey card
    void Art(Pic pic, float x, float y, float size); // in a size x size box at (x, y)
    void Text(const Rect& r, const std::wstring& s, Font f, uint32_t argb, int align = 0 /*0 left, 1 centre, 2 right*/, bool wrap = false);
    float TextWidth(const std::wstring& s, Font f);

    // Widgets: true when clicked / the value changed
    bool Hover(const Rect& r) const;
    bool Click(int id, const Rect& r, bool enabled = true);
    void Switch(const Rect& r, bool on, bool enabled = true, float size = 1.f); // drawn only, right-aligned in r
    bool Slider(int id, const Rect& r, const wchar_t* label, float& v, float lo, float hi, const wchar_t* fmt, float shown_x, bool enabled = true); // true: let go
    bool Segmented(int id, const Rect& r, int& v, const std::vector<std::wstring>& items, bool enabled = true);
    bool Button(int id, const Rect& r, const std::wstring& label, bool green = false, bool enabled = true);

    // while a dialog is open: what is drawn behind it takes no clicks and does not scroll
    void Block(bool on) { blocked_ = on; }

    bool AnyActive() const { return active_ != 0; }
    void Pointer() const; // WM_SETCURSOR: the hand over what can be pressed, the arrow elsewhere
    void Invalidate();

private:
    void* gfx_ = nullptr; // Gdiplus::Graphics*
    void* fonts_[(int)Font::kCount] = {};
    HWND hwnd_ = nullptr;
    float scale_ = 1, mx_ = -1, my_ = -1;
    bool down_ = false, pressed_ = false, released_ = false, blocked_ = false;
    bool hand_ = false, over_ = false; // the pointer is the hand; this frame: the mouse is on something to press
    int active_ = 0;
    float scroll_ = 0, content_h_ = 0;
    ULONG_PTR token_ = 0;
    HDC mem_dc_ = nullptr, target_ = nullptr;
    HBITMAP mem_bmp_ = nullptr;
    int w_ = 0, h_ = 0;
    void MakeFonts();
    void FreeFonts();
};

void StyleWindow(HWND hwnd); // dark title bar

} // namespace nvr::ui
