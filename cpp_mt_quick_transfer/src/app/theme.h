#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include <cstdint>
#include <string>

namespace mtqt::ui {

// Authentic Windows 11 File Explorer (WinUI 3 / Fluent 2) Color Tokens
struct ThemePalette {
    bool     dark = false;
    COLORREF bg = RGB(243, 243, 243);               // Chrome / Mica base / Status bar
    COLORREF command_bar = RGB(249, 249, 249);      // Explorer Command Bar surface
    COLORREF canvas = RGB(255, 255, 255);           // Explorer content list canvas
    COLORREF surface = RGB(255, 255, 255);          // Elevated card / address bar / input
    COLORREF surface_hover = RGB(245, 245, 245);    // Subtle hover fill
    COLORREF surface_pressed = RGB(238, 238, 238);  // Subtle active/pressed fill
    COLORREF surface_selected = RGB(232, 243, 252); // Explorer item selection fill
    COLORREF border = RGB(229, 229, 229);           // Hairline divider / card stroke
    COLORREF control_border = RGB(214, 214, 214);   // Control outline
    COLORREF border_accent = RGB(0, 95, 184);       // Focus / active accent outline
    COLORREF text_primary = RGB(26, 26, 26);        // Primary label
    COLORREF text_secondary = RGB(92, 92, 92);      // Secondary metadata
    COLORREF text_tertiary = RGB(130, 130, 130);    // Column headers / subtle hints
    COLORREF accent = RGB(0, 95, 184);              // Windows Accent (live from DWM)
    COLORREF accent_hover = RGB(0, 82, 160);        // Accent hover
    COLORREF accent_text = RGB(255, 255, 255);      // Text on accent fill
    COLORREF success = RGB(15, 123, 15);            // Online / active green
    COLORREF success_bg = RGB(223, 246, 221);       // Soft green pill fill
    COLORREF warning = RGB(157, 93, 0);
    COLORREF danger = RGB(196, 43, 28);
    COLORREF drop_bg = RGB(246, 250, 255);          // Subtle drop zone fill
    COLORREF drop_active = RGB(221, 238, 255);      // Active drag-over fill
};

// Segoe Fluent Icons / Segoe MDL2 Assets codepoints (native Windows 11 File Explorer icons)
namespace icons {
constexpr wchar_t Refresh[]      = L"\uE72C";
constexpr wchar_t Camera[]       = L"\uE722";
constexpr wchar_t QRCode[]       = L"\uED14";
constexpr wchar_t Dialpad[]      = L"\uE75F";
constexpr wchar_t OpenNewWin[]   = L"\uE8A7";
constexpr wchar_t Download[]     = L"\uE896";
constexpr wchar_t Upload[]       = L"\uE898";
constexpr wchar_t Settings[]     = L"\uE713";
constexpr wchar_t Puzzle[]       = L"\uEA86";
constexpr wchar_t ContextMenu[]  = L"\uE712";
constexpr wchar_t CheckMark[]    = L"\uE73E";
constexpr wchar_t Cancel[]       = L"\uE711";
constexpr wchar_t Phone[]        = L"\uE8EA";
constexpr wchar_t Tablet[]       = L"\uE70A";
constexpr wchar_t ThisPC[]       = L"\uE7F8";
constexpr wchar_t Folder[]       = L"\uE8B7";
constexpr wchar_t FolderOpen[]   = L"\uE838";
constexpr wchar_t Document[]     = L"\uE8A5";
constexpr wchar_t Send[]         = L"\uE724";
constexpr wchar_t Shield[]       = L"\uEA18";
constexpr wchar_t Pin[]          = L"\uE718";
constexpr wchar_t ChevronDown[]  = L"\uE70D";
constexpr wchar_t ChevronRight[] = L"\uE76C";
constexpr wchar_t Delete[]       = L"\uE74D";
constexpr wchar_t Add[]          = L"\uE710";
constexpr wchar_t TextDoc[]      = L"\uE8A5";
constexpr wchar_t Edit[]         = L"\uE70F";
constexpr wchar_t Share[]        = L"\uE72D";
constexpr wchar_t Info[]         = L"\uE946";
} // namespace icons

// Detect Windows 10/11 Light/Dark app preference & user Accent color
bool         is_system_dark_mode();
COLORREF     get_system_accent_color(bool dark);
ThemePalette get_theme_palette(bool dark);
inline ThemePalette get_current_palette() { return get_theme_palette(is_system_dark_mode()); }

// Apply Windows 11 Mica / Acrylic / Rounded corners / Caption color / Dark title bar
void apply_fluent_window_style(HWND hwnd, bool dark, bool acrylic_backdrop = false, COLORREF caption_color = CLR_INVALID);

// DPI scaling helpers
int   get_window_dpi(HWND hwnd);
int   scale_dpi(int px, int dpi);
float scale_dpi_f(float px, int dpi);

// Segoe UI Variable / Microsoft YaHei UI font creation
HFONT create_ui_font(int pt_size, int dpi, bool bold = false, bool mono = false);
const wchar_t* get_fluent_icon_font_name();

// Programmatic / resource high-DPI MT official icon
HICON create_app_icon(int size_px = 32);

// Direct2D / DirectWrite shared factories
ID2D1Factory*   get_d2d_factory();
IDWriteFactory* get_dwrite_factory();

inline D2D1_COLOR_F to_d2d(COLORREF c, float alpha = 1.0f) {
    return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, alpha);
}

// Double-buffered Direct2D + DirectWrite drawing surface for anti-aliased Windows 11 Explorer UI
class D2DCanvas {
public:
    D2DCanvas() = default;
    ~D2DCanvas();
    D2DCanvas(const D2DCanvas&) = delete;
    D2DCanvas& operator=(const D2DCanvas&) = delete;

    bool begin(HDC target_hdc, int width, int height);
    void end_and_blit();

    // Flush D2D, draw a native Win32 HICON directly onto the backing DIB, and resume D2D if needed
    void draw_hicon(HICON icon, int x, int y, int size_px);

    void clear(COLORREF color);
    void fill_rect(const RECT& r, COLORREF color, float alpha = 1.0f);
    void draw_line(float x1, float y1, float x2, float y2, COLORREF color, float width = 1.0f, float alpha = 1.0f);

    void fill_round_rect(const RECT& r, float radius, COLORREF fill, float fill_alpha = 1.0f,
                         COLORREF stroke = CLR_INVALID, float stroke_width = 1.0f, bool dashed = false);
    void fill_round_rect_f(const D2D1_RECT_F& r, float radius, COLORREF fill, float fill_alpha = 1.0f,
                           COLORREF stroke = CLR_INVALID, float stroke_width = 1.0f, bool dashed = false);
    void fill_circle(float cx, float cy, float radius, COLORREF fill, COLORREF stroke = CLR_INVALID, float stroke_width = 1.0f);

    void push_clip(const RECT& r);
    void pop_clip();

    enum class Align { Left, Center, Right };

    void draw_text(const std::wstring& text, const RECT& r, float px_size, COLORREF color,
                   bool bold = false, Align h_align = Align::Left, bool single_line = true,
                   bool mono = false);

    void draw_icon(const wchar_t* glyph, const RECT& r, float px_size, COLORREF color,
                   Align h_align = Align::Center);

    float measure_text_width(const std::wstring& text, float px_size, bool bold = false, bool mono = false);

    ID2D1DCRenderTarget* rt() const { return rt_; }
    bool valid() const { return active_; }

private:
    IDWriteTextFormat* make_format(const wchar_t* family, float px_size, bool bold, Align h_align, bool single_line);

    HDC                  target_hdc_ = nullptr;
    HDC                  mem_dc_ = nullptr;
    HBITMAP              dib_ = nullptr;
    HGDIOBJ              old_bmp_ = nullptr;
    ID2D1DCRenderTarget* rt_ = nullptr;
    ID2D1StrokeStyle*    dash_style_ = nullptr;
    int                  w_ = 0;
    int                  h_ = 0;
    bool                 active_ = false;
    bool                 in_draw_ = false;
};

} // namespace mtqt::ui
