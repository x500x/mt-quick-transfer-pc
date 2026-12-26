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

struct ThemePalette {
    bool     dark = false;
    COLORREF bg = RGB(243, 243, 243);
    COLORREF surface = RGB(255, 255, 255);
    COLORREF surface_hover = RGB(246, 249, 254);
    COLORREF surface_selected = RGB(230, 242, 255);
    COLORREF border = RGB(224, 224, 224);
    COLORREF border_accent = RGB(0, 103, 192);
    COLORREF text_primary = RGB(26, 26, 26);
    COLORREF text_secondary = RGB(96, 96, 96);
    COLORREF accent = RGB(0, 103, 192);
    COLORREF accent_hover = RGB(0, 90, 170);
    COLORREF accent_text = RGB(255, 255, 255);
    COLORREF success = RGB(16, 124, 16);
    COLORREF warning = RGB(157, 93, 0);
    COLORREF danger = RGB(196, 43, 28);
    COLORREF drop_bg = RGB(240, 247, 255);
    COLORREF drop_active = RGB(214, 236, 255);
};

// Detect Windows 10/11 Light/Dark app preference
bool         is_system_dark_mode();
ThemePalette get_theme_palette(bool dark);
inline ThemePalette get_current_palette() { return get_theme_palette(is_system_dark_mode()); }

// Apply Windows 11 Mica / Acrylic / Rounded corners / Dark title bar
void apply_fluent_window_style(HWND hwnd, bool dark, bool acrylic_backdrop = false);

// DPI scaling helpers
int   get_window_dpi(HWND hwnd);
int   scale_dpi(int px, int dpi);
float scale_dpi_f(float px, int dpi);

// Segoe UI Variable / Microsoft YaHei UI font creation
HFONT create_ui_font(int pt_size, int dpi, bool bold = false, bool mono = false);

// Programmatic crisp high-DPI Fluent application icon
HICON create_app_icon(int size_px = 32);

// Direct2D / DirectWrite shared factories
ID2D1Factory*  get_d2d_factory();
IDWriteFactory* get_dwrite_factory();

inline D2D1_COLOR_F to_d2d(COLORREF c, float alpha = 1.0f) {
    return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, alpha);
}

// Helper to draw a rounded pill/card in GDI or D2D
void fill_round_rect(ID2D1RenderTarget* rt, const D2D1_RECT_F& r, float radius,
                     COLORREF fill, float fill_alpha = 1.0f,
                     COLORREF stroke = CLR_INVALID, float stroke_width = 1.0f);

void draw_text_d2d(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, const std::wstring& text,
                   const D2D1_RECT_F& r, COLORREF color);

} // namespace mtqt::ui
