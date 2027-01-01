// PSVR2 Clarity - GPL-3.0-or-later
#include "ui.hpp"
#include <algorithm>
using std::max;
using std::min;
#include <objidl.h>
#include <gdiplus.h>
#include <dwmapi.h>
#include <windowsx.h>
#include <cmath>
#include <cstdio>

namespace G = Gdiplus;

namespace nvr::ui {

static G::Color C(uint32_t a) { return G::Color((BYTE)(a >> 24), (BYTE)(a >> 16), (BYTE)(a >> 8), (BYTE)a); }
static uint32_t Dim(uint32_t a, bool on) { return on ? a : (a & 0x00FFFFFF) | 0x59000000; }

static void RoundPath(G::GraphicsPath& p, const Rect& r, float rad) {
    const float c = std::min(rad, std::min(r.w, r.h) * 0.5f), d = c * 2;
    if (c <= 0.5f) { p.AddRectangle(G::RectF(r.x, r.y, r.w, r.h)); return; }
    p.AddArc(r.x, r.y, d, d, 180, 90);
    p.AddArc(r.r() - d, r.y, d, d, 270, 90);
    p.AddArc(r.r() - d, r.b() - d, d, d, 0, 90);
    p.AddArc(r.x, r.b() - d, d, d, 90, 90);
    p.CloseFigure();
}

void StyleWindow(HWND hwnd) {
    BOOL dark = TRUE;
    if (FAILED(DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark)))
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof dark);
    COLORREF caption = RGB(0x26, 0x25, 0x22), text = RGB(0xFF, 0xFF, 0xFF); // (Windows 11)
    DwmSetWindowAttribute(hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &caption, sizeof caption);
    DwmSetWindowAttribute(hwnd, 36 /*DWMWA_TEXT_COLOR*/, &text, sizeof text);
}

void Context::Attach(HWND hwnd) {
    hwnd_ = hwnd;
    G::GdiplusStartupInput in;
    G::GdiplusStartup(&token_, &in, nullptr);
    UINT dpi = 96;
    if (auto f = (UINT(WINAPI*)(HWND))(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow")) dpi = f(hwnd);
    scale_ = dpi / 96.f;
    MakeFonts();
}

void Context::Detach() {
    FreeFonts();
    if (mem_dc_) DeleteDC(mem_dc_);
    if (mem_bmp_) DeleteObject(mem_bmp_);
    if (token_) G::GdiplusShutdown(token_);
}

void Context::MakeFonts() {
    FreeFonts();
    struct { const wchar_t* fam; float px; int style; } spec[(int)Font::kCount] = {
        {L"Segoe UI", 14, G::FontStyleRegular},            // Body
        {L"Segoe UI", 12.5f, G::FontStyleRegular},         // Small
        {L"Segoe UI Semibold", 14, G::FontStyleRegular},   // Label
        {L"Segoe UI", 16.5f, G::FontStyleBold},            // Title
        {L"Segoe UI Black", 20, G::FontStyleRegular},      // Hero
        {L"Segoe UI Black", 26, G::FontStyleRegular},      // Big
    };
    for (int i = 0; i < (int)Font::kCount; ++i) {
        G::FontFamily fam(spec[i].fam), fb(L"Segoe UI");
        const bool have = fam.IsAvailable();
        fonts_[i] = new G::Font(have ? &fam : fb.IsAvailable() ? &fb : G::FontFamily::GenericSansSerif(), spec[i].px * scale_,
                                have ? spec[i].style : (int)G::FontStyleBold, G::UnitPixel);
    }
}

void Context::FreeFonts() { for (auto& f : fonts_) { delete (G::Font*)f; f = nullptr; } }

void Context::Pointer() const { SetCursor(LoadCursorW(nullptr, hand_ ? IDC_HAND : IDC_ARROW)); }

void Context::Invalidate() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); }

bool Context::Message(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEMOVE: {
        mx_ = (float)GET_X_LPARAM(lp);
        my_ = (float)GET_Y_LPARAM(lp);
        TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&t);
        break;
    }
    case WM_MOUSELEAVE:
        if (!down_) mx_ = my_ = -1;
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        mx_ = (float)GET_X_LPARAM(lp);
        my_ = (float)GET_Y_LPARAM(lp);
        down_ = pressed_ = true;
        SetCapture(hwnd_);
        break;
    case WM_LBUTTONUP:
        mx_ = (float)GET_X_LPARAM(lp);
        my_ = (float)GET_Y_LPARAM(lp);
        down_ = false;
        released_ = true;
        ReleaseCapture();
        break;
    case WM_MOUSEWHEEL:
        if (blocked_) break;
        scroll_ = std::clamp(scroll_ - GET_WHEEL_DELTA_WPARAM(wp) / 120.f * S(72), 0.f, std::max(0.f, content_h_ - h_));
        break;
    case WM_DPICHANGED: {
        scale_ = HIWORD(wp) / 96.f;
        MakeFonts();
        auto* r = (RECT*)lp;
        SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        break;
    }
    default: return false;
    }
    Invalidate();
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_LBUTTONUP) UpdateWindow(hwnd_); // (a quick click: both are seen)
    return true;
}

void Context::BeginFrame(HDC target, int w, int h) {
    target_ = target;
    if (!mem_dc_ || w != w_ || h != h_) {
        if (!mem_dc_) mem_dc_ = CreateCompatibleDC(target);
        HBITMAP b = CreateCompatibleBitmap(target, std::max(1, w), std::max(1, h));
        SelectObject(mem_dc_, b);
        if (mem_bmp_) DeleteObject(mem_bmp_);
        mem_bmp_ = b;
        w_ = w;
        h_ = h;
    }
    scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, content_h_ - h_));
    auto* g = new G::Graphics(mem_dc_);
    g->SetSmoothingMode(G::SmoothingModeAntiAlias);
    g->SetTextRenderingHint(G::TextRenderingHintClearTypeGridFit);
    g->SetPixelOffsetMode(G::PixelOffsetModeHalf);
    g->Clear(C(color::Bg));
    gfx_ = g;
}

void Context::EndFrame() {
    if (content_h_ > h_ + 1) { // scrollbar
        const float bar = std::max(S(40), h_ * (h_ / content_h_)), y = scroll_ / (content_h_ - h_) * (h_ - bar);
        Fill(Rect{w_ - S(9), y + S(2), S(6), bar - S(4)}, 0x55FFFFFF, S(3));
    }
    delete (G::Graphics*)gfx_;
    gfx_ = nullptr;
    BitBlt(target_, 0, 0, w_, h_, mem_dc_, 0, 0, SRCCOPY);
    if (released_) active_ = 0;
    pressed_ = released_ = false;
    if (over_ != hand_) { // (also when the page changes or scrolls under a mouse that stands still)
        hand_ = over_;
        if (mx_ >= 0 || down_) Pointer();
    }
    over_ = false;
}

// ---- drawing -------------------------------------------------------------------
void Context::Fill(const Rect& r, uint32_t argb, float radius) {
    if (r.w <= 0 || r.h <= 0) return;
    G::SolidBrush b(C(argb));
    G::GraphicsPath p;
    RoundPath(p, r, radius);
    ((G::Graphics*)gfx_)->FillPath(&b, &p);
}

void Context::Gradient(const Rect& r, uint32_t top, uint32_t bottom, float radius) {
    G::LinearGradientBrush b(G::PointF(0, r.y - 1), G::PointF(0, r.b() + 1), C(top), C(bottom));
    G::GraphicsPath p;
    RoundPath(p, r, radius);
    ((G::Graphics*)gfx_)->FillPath(&b, &p);
}

void Context::Stroke(const Rect& r, uint32_t argb, float radius, float width) {
    G::Pen pen(C(argb), width);
    G::GraphicsPath p;
    RoundPath(p, r, radius);
    ((G::Graphics*)gfx_)->DrawPath(&pen, &p);
}

void Context::Circle(float cx, float cy, float rad, uint32_t argb) {
    G::SolidBrush b(C(argb));
    ((G::Graphics*)gfx_)->FillEllipse(&b, cx - rad, cy - rad, rad * 2, rad * 2);
}

// a soft shadow below, a light edge on top
static void Raised(Context& c, const Rect& r, uint32_t top, uint32_t bottom, uint32_t edge, float rad) {
    c.Fill(Rect{r.x, r.y + c.S(2), r.w, r.h}, 0x38000000, rad);
    c.Fill(r, edge, rad);
    c.Gradient(Rect{r.x, r.y + c.S(1), r.w, r.h - c.S(1)}, top, bottom, rad);
}

void Context::Card(const Rect& r, bool hover) {
    Raised(*this, r, hover ? 0xFF474542 : color::CardTop, hover ? 0xFF3E3C39 : color::CardBottom, hover ? 0xFF565450 : color::CardEdge, S(9));
}

void Context::Text(const Rect& r, const std::wstring& s, Font f, uint32_t argb, int align, bool wrap) {
    G::StringFormat fmt;
    fmt.SetAlignment(align == 1 ? G::StringAlignmentCenter : align == 2 ? G::StringAlignmentFar : G::StringAlignmentNear);
    fmt.SetLineAlignment(wrap ? G::StringAlignmentNear : G::StringAlignmentCenter);
    fmt.SetTrimming(G::StringTrimmingEllipsisCharacter);
    if (!wrap) fmt.SetFormatFlags(G::StringFormatFlagsNoWrap);
    G::SolidBrush b(C(argb));
    ((G::Graphics*)gfx_)->DrawString(s.c_str(), (INT)s.size(), (G::Font*)fonts_[(int)f], G::RectF(r.x, r.y, r.w, r.h), &fmt, &b);
}

float Context::TextWidth(const std::wstring& s, Font f) {
    G::RectF out;
    G::StringFormat fmt;
    fmt.SetFormatFlags(G::StringFormatFlagsNoWrap);
    ((G::Graphics*)gfx_)->MeasureString(s.c_str(), (INT)s.size(), (G::Font*)fonts_[(int)f], G::PointF(0, 0), &fmt, &out);
    return out.Width;
}

// Drawn on a 24 x 24 grid: a base colour, a darker side, a light spot.
void Context::Art(Pic pic, float x, float y, float size) {
    auto* g = (G::Graphics*)gfx_;
    const float u = size / 24.f;
    auto P = [&](float a, float b) { return G::PointF(x + a * u, y + b * u); };
    auto poly = [&](std::initializer_list<G::PointF> pts, uint32_t col) {
        std::vector<G::PointF> v;
        for (const auto& p : pts) v.push_back(P(p.X, p.Y));
        G::SolidBrush b(C(col));
        g->FillPolygon(&b, v.data(), (INT)v.size());
        G::Pen pen(C(col), 1.2f * u); // (rounds the corners a little)
        pen.SetLineJoin(G::LineJoinRound);
        g->DrawPolygon(&pen, v.data(), (INT)v.size());
    };
    auto disc = [&](float cx, float cy, float r, uint32_t col) { Circle(x + cx * u, y + cy * u, r * u, col); };
    auto box = [&](float a, float b, float w, float h, float r, uint32_t col) { Fill(Rect{x + a * u, y + b * u, w * u, h * u}, col, r * u); };
    auto line = [&](std::initializer_list<G::PointF> pts, uint32_t col, float w) {
        std::vector<G::PointF> v;
        for (const auto& p : pts) v.push_back(P(p.X, p.Y));
        G::Pen pen(C(col), w * u);
        pen.SetLineJoin(G::LineJoinRound);
        pen.SetStartCap(G::LineCapRound);
        pen.SetEndCap(G::LineCapRound);
        g->DrawLines(&pen, v.data(), (INT)v.size());
    };
    switch (pic) {
    case Pic::Headset:
        box(1, 7, 22, 12, 5, 0xFF5F9A49);
        box(1, 6, 22, 11.5f, 5, 0xFF9CCB62);
        disc(7.6f, 11.7f, 3.3f, 0xFF35502A); disc(16.4f, 11.7f, 3.3f, 0xFF35502A);
        disc(6.7f, 10.7f, 1.0f, 0xB0FFFFFF); disc(15.5f, 10.7f, 1.0f, 0xB0FFFFFF);
        break;
    case Pic::Bolt:
        poly({{14.5f, 1.5f}, {5, 13.5f}, {11, 13.5f}, {9, 22.5f}, {19, 9.5f}, {13, 9.5f}}, 0xFFE09B1E);
        poly({{13.5f, 1.5f}, {4.5f, 13}, {10.6f, 13}, {9, 20.5f}, {17.6f, 9.5f}, {12, 9.5f}}, 0xFFFFCB3D);
        break;
    case Pic::Gem:
        poly({{6, 4}, {18, 4}, {22.5f, 10}, {12, 21.5f}, {1.5f, 10}}, 0xFF3E9BD6);
        poly({{6, 4}, {9, 10}, {1.5f, 10}}, 0xFF7CCBF2);
        poly({{6, 4}, {18, 4}, {15, 10}, {9, 10}}, 0xFFB5E5FB);
        poly({{9, 10}, {15, 10}, {12, 21.5f}}, 0xFF5DB4E6);
        break;
    case Pic::Rays:
        for (int i = 0; i < 8; ++i) {
            const float a = i * 0.7853982f, c = std::cos(a), s = std::sin(a);
            line({{12 + 7.6f * c, 12 + 7.6f * s}, {12 + 10.4f * c, 12 + 10.4f * s}}, 0xFFF2A32E, 2.4f);
        }
        disc(12, 12, 5.6f, 0xFFF2A32E); disc(11.6f, 11.6f, 5.0f, 0xFFFFD25A); disc(10.2f, 10.0f, 1.4f, 0xC0FFFFFF);
        break;
    case Pic::Forward:
        poly({{2.5f, 5}, {12, 12}, {2.5f, 19}}, 0xFFD9553A); poly({{12, 5}, {22, 12}, {12, 19}}, 0xFFD9553A);
        poly({{2.5f, 5}, {11, 11}, {2.5f, 16.5f}}, 0xFFFF8A66); poly({{12, 5}, {21, 11}, {12, 16.5f}}, 0xFFFF8A66);
        break;
    case Pic::Target:
        disc(12, 12, 10.5f, 0xFFC94842); disc(12, 12, 7.8f, 0xFFF4F1EC); disc(12, 12, 5.1f, 0xFFE8635B); disc(12, 12, 2.3f, 0xFFF4F1EC);
        break;
    case Pic::Palette: {
        disc(12, 12, 10.5f, 0xFFB98556); disc(11.7f, 11.6f, 9.8f, 0xFFD9A873);
        disc(15.8f, 16.4f, 2.6f, color::CardBottom);
        disc(7.2f, 8.4f, 1.9f, 0xFFE8635B); disc(12.4f, 6.2f, 1.9f, 0xFFFFCB3D); disc(17.2f, 9.6f, 1.9f, 0xFF5DB4E6); disc(6.9f, 14, 1.9f, 0xFF81B64C);
        break;
    }
    case Pic::Sliders:
        for (int i = 0; i < 3; ++i) {
            const float yy = 5.f + i * 7.f, k = i == 0 ? 16.f : i == 1 ? 8.f : 14.f;
            box(2, yy - 1.2f, 20, 2.4f, 1.2f, 0xFF7A7773);
            box(2, yy - 1.2f, k - 2, 2.4f, 1.2f, i == 0 ? 0xFFE8635B : i == 1 ? 0xFFFFCB3D : 0xFF5DB4E6);
            disc(k, yy, 2.9f, 0xFFF4F1EC);
        }
        break;
    case Pic::Cube:
        poly({{12, 2}, {21, 7}, {12, 12}, {3, 7}}, 0xFFB79CF2);
        poly({{3, 7}, {12, 12}, {12, 22}, {3, 17}}, 0xFF8A6AD6);
        poly({{21, 7}, {12, 12}, {12, 22}, {21, 17}}, 0xFF6B4DB5);
        break;
    case Pic::Box:
        poly({{12, 2.5f}, {21.5f, 7}, {12, 11.5f}, {2.5f, 7}}, 0xFFFFA566);
        poly({{2.5f, 7}, {12, 11.5f}, {12, 22}, {2.5f, 17.5f}}, 0xFFF07C35);
        poly({{21.5f, 7}, {12, 11.5f}, {12, 22}, {21.5f, 17.5f}}, 0xFFCF5F1E);
        poly({{7, 4.9f}, {16.5f, 9.4f}, {16.5f, 13}, {13.8f, 14.2f}, {13.8f, 10.7f}, {4.4f, 6.2f}}, 0xFFFFD9B8);
        break;
    case Pic::Check:
        disc(12, 12, 10.5f, 0xFF5F9A49); disc(12, 11.6f, 10.1f, 0xFF81B64C);
        line({{7, 12.2f}, {10.6f, 15.8f}, {17.2f, 8.4f}}, 0xFFFFFFFF, 2.8f);
        break;
    case Pic::Cross:
        disc(12, 12, 10.5f, 0xFFB8433C); disc(12, 11.6f, 10.1f, 0xFFE8635B);
        line({{8.2f, 8}, {15.8f, 15.6f}}, 0xFFFFFFFF, 2.8f); line({{15.8f, 8}, {8.2f, 15.6f}}, 0xFFFFFFFF, 2.8f);
        break;
    case Pic::Warn:
        poly({{12, 2.8f}, {22, 20.5f}, {2, 20.5f}}, 0xFFF2B33D);
        line({{12, 9}, {12, 13.6f}}, 0xFF3A2A08, 2.5f); disc(12, 17.4f, 1.4f, 0xFF3A2A08);
        break;
    case Pic::Wand: { // a small picture growing into a sharp one
        box(2, 3, 20, 15.5f, 2.6f, 0xFF3E7FB5); box(2, 2.4f, 20, 15.2f, 2.6f, 0xFF5DB4E6); box(3.8f, 4.2f, 16.4f, 11.6f, 1.4f, 0xFF1F4660);
        box(5.2f, 9.6f, 5.4f, 4.8f, 0.8f, 0xFFB5E5FB);
        line({{12, 8.4f}, {16.8f, 6.4f}}, 0xFFFFCB3D, 1.8f); line({{13.6f, 6.0f}, {17.2f, 6.2f}, {16.4f, 9.6f}}, 0xFFFFCB3D, 1.8f);
        box(8.4f, 19.4f, 7.2f, 2.4f, 1.2f, 0xFF3E7FB5);
        break;
    }
    case Pic::Dash:
        disc(12, 12, 10.5f, 0xFF5A5854); line({{7.6f, 12}, {16.4f, 12}}, 0xFFFFFFFF, 2.6f);
        break;
    case Pic::Clock:
        disc(12, 12, 10.5f, 0xFF7A7773); disc(12, 12, 8.4f, 0xFFF4F1EC); line({{12, 6.8f}, {12, 12}, {15.6f, 14}}, 0xFF45433F, 1.9f);
        break;
    case Pic::Gauge: {
        G::Pen a(C(0xFF81B64C), 3.4f * u), b(C(0xFFFFCB3D), 3.4f * u), r(C(0xFFE8635B), 3.4f * u);
        g->DrawArc(&a, x + 3 * u, y + 4.5f * u, 18 * u, 18 * u, 170, 68);
        g->DrawArc(&b, x + 3 * u, y + 4.5f * u, 18 * u, 18 * u, 238, 64);
        g->DrawArc(&r, x + 3 * u, y + 4.5f * u, 18 * u, 18 * u, 302, 68);
        line({{12, 14.5f}, {16.4f, 8.8f}}, 0xFFF4F1EC, 2.2f); disc(12, 14.5f, 2.3f, 0xFFF4F1EC);
        break;
    }
    }
}

// ---- widgets --------------------------------------------------------------------
bool Context::Hover(const Rect& r) const { return !blocked_ && mx_ >= 0 && r.Contains(mx_, my_); }

bool Context::Click(int id, const Rect& r, bool enabled) {
    const bool hover = enabled && Hover(r);
    if (hover && pressed_ && !active_) active_ = id;
    if (hover && (!down_ || active_ == id)) over_ = true;
    return hover && released_ && active_ == id;
}

void Context::Switch(const Rect& r, bool on, bool enabled, float size) {
    const float w = S(46 * size), h = S(26 * size), pad = S(3 * size);
    const Rect t{r.r() - w, r.y + (r.h - h) / 2, w, h};
    if (on) { Fill(t, Dim(color::GreenEdge, enabled), h / 2); Gradient(Rect{t.x, t.y + S(1), t.w, t.h - S(1)}, Dim(color::GreenTop, enabled), Dim(color::GreenBottom, enabled), h / 2); }
    else Fill(t, Dim(color::Off, enabled), h / 2);
    const float k = h / 2 - pad, cx = on ? t.r() - h / 2 : t.x + h / 2, cy = t.y + h / 2;
    Circle(cx, cy + S(1), k, 0x40000000);
    Circle(cx, cy, k, Dim(0xFFFFFFFF, enabled));
}

bool Context::Slider(int id, const Rect& r, const wchar_t* label, float& v, float lo, float hi, const wchar_t* fmt, float shown_x, bool enabled) {
    const Rect track{r.x + S(8), r.y + S(29), r.w - S(16), S(6)}, hit{r.x, track.y - S(10), r.w, S(26)};
    if (enabled && Hover(hit) && pressed_ && !active_) active_ = id;
    if (enabled && (down_ ? active_ == id : Hover(hit))) over_ = true;
    const bool drag = enabled && active_ == id && (down_ || pressed_ || released_);
    if (drag) v = lo + std::clamp((mx_ - track.x) / track.w, 0.f, 1.f) * (hi - lo);
    wchar_t b[64];
    swprintf(b, 64, fmt, v * shown_x);
    Text(Rect{r.x, r.y, r.w * 0.75f, S(20)}, label, Font::Label, Dim(color::Text, enabled));
    Text(Rect{r.x + r.w * 0.5f, r.y, r.w * 0.5f, S(20)}, b, Font::Label, Dim(color::Good, enabled), 2);
    const float t = std::clamp((v - lo) / (hi - lo), 0.f, 1.f), kx = track.x + track.w * t, ky = track.y + track.h / 2;
    Fill(track, color::Well, S(3));
    Fill(Rect{track.x, track.y, track.w * t, track.h}, Dim(color::Green, enabled), S(3));
    if (enabled && (Hover(hit) || active_ == id)) Circle(kx, ky, S(13), 0x30FFFFFF);
    Circle(kx, ky + S(1), S(8), 0x50000000);
    Circle(kx, ky, S(8), enabled ? 0xFFFFFFFF : 0xFF7A7773);
    return drag && released_;
}

bool Context::Segmented(int id, const Rect& r, int& v, const std::vector<std::wstring>& items, bool enabled) {
    Fill(r, color::Well, S(8));
    bool changed = false;
    const float w = (r.w - S(6)) / items.size();
    for (size_t i = 0; i < items.size(); ++i) {
        const Rect s{r.x + S(3) + w * i, r.y + S(3), w, r.h - S(6)};
        if (Click(id * 16 + (int)i, s, enabled) && v != (int)i) { v = (int)i; changed = true; }
        const bool sel = v == (int)i;
        if (sel && enabled) Raised(*this, Rect{s.x, s.y, s.w, s.h - S(1)}, color::GreenTop, color::GreenBottom, color::GreenEdge, S(6));
        else if (sel) Fill(s, 0xFF45433F, S(6));
        else if (enabled && Hover(s)) Fill(s, 0x14FFFFFF, S(6));
        Text(s, items[i], TextWidth(items[i], Font::Label) > s.w - S(4) ? Font::Small : Font::Label, sel ? Dim(color::Text, enabled) : Dim(color::Soft, enabled), 1);
    }
    return changed;
}

bool Context::Button(int id, const Rect& r, const std::wstring& label, bool green, bool enabled) {
    const bool hit = Click(id, r, enabled), hover = enabled && Hover(r), down = hover && down_ && active_ == id;
    const Rect q{r.x, r.y + (down ? S(1) : 0), r.w, r.h};
    if (green && enabled) Raised(*this, q, hover ? 0xFF93C95C : color::GreenTop, hover ? 0xFF6BA854 : color::GreenBottom, color::GreenEdge, S(7));
    else Raised(*this, q, hover ? 0xFF55524F : 0xFF484643, hover ? 0xFF4A4845 : 0xFF3F3D3A, 0xFF5E5B57, S(7));
    Text(q, label, Font::Label, Dim(color::Text, enabled), 1);
    return hit;
}

} // namespace nvr::ui
