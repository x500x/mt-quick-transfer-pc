#include "app/theme.h"
#include "app/resource.h"

#include <dwmapi.h>
#include <uxtheme.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace mtqt::ui {

namespace {
// Windows 11 DWM attribute constants (safe on Win10 1903+ and Win11 22H2+)
constexpr DWORD kDwmwaUseImmersiveDarkMode    = 20;
constexpr DWORD kDwmwaWindowCornerPreference  = 33;
constexpr DWORD kDwmwaBorderColor             = 34;
constexpr DWORD kDwmwaCaptionColor            = 35;
constexpr DWORD kDwmwaSystemBackdropType      = 38;
constexpr DWORD kDwmwcpRound                  = 2;
constexpr DWORD kDwmsbtMainWindow             = 2; // Mica
constexpr DWORD kDwmsbtTransientWindow        = 3; // Acrylic

ID2D1Factory*   g_d2d_factory = nullptr;
IDWriteFactory* g_dwrite_factory = nullptr;

int CALLBACK enum_font_cb(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) {
    *reinterpret_cast<bool*>(lp) = true;
    return 0;
}

bool is_font_installed(const wchar_t* face) {
    HDC hdc = GetDC(nullptr);
    if (!hdc) return false;
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy_s(lf.lfFaceName, face, _TRUNCATE);
    bool found = false;
    EnumFontFamiliesExW(hdc, &lf, enum_font_cb, reinterpret_cast<LPARAM>(&found), 0);
    ReleaseDC(nullptr, hdc);
    return found;
}

COLORREF adjust_brightness(COLORREF c, float factor) {
    int r = std::clamp(static_cast<int>(GetRValue(c) * factor), 0, 255);
    int g = std::clamp(static_cast<int>(GetGValue(c) * factor), 0, 255);
    int b = std::clamp(static_cast<int>(GetBValue(c) * factor), 0, 255);
    return RGB(r, g, b);
}

COLORREF blend_color(COLORREF a, COLORREF b, float t) {
    int r = std::clamp(static_cast<int>(GetRValue(a) * (1.0f - t) + GetRValue(b) * t), 0, 255);
    int g = std::clamp(static_cast<int>(GetGValue(a) * (1.0f - t) + GetGValue(b) * t), 0, 255);
    int bl = std::clamp(static_cast<int>(GetBValue(a) * (1.0f - t) + GetBValue(b) * t), 0, 255);
    return RGB(r, g, bl);
}

} // namespace

bool is_system_dark_mode() {
    DWORD val = 1;
    DWORD cb = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val == 0;
    }
    return false;
}

COLORREF get_system_accent_color(bool dark) {
    DWORD abgr = 0;
    DWORD cb = sizeof(abgr);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\DWM",
                     L"AccentColor",
                     RRF_RT_REG_DWORD, nullptr, &abgr, &cb) == ERROR_SUCCESS && abgr != 0) {
        COLORREF base = RGB(abgr & 0xFF, (abgr >> 8) & 0xFF, (abgr >> 16) & 0xFF);
        // Ensure good WinUI 3 contrast in both dark and light modes
        float lum = (0.299f * GetRValue(base) + 0.587f * GetGValue(base) + 0.114f * GetBValue(base)) / 255.0f;
        if (dark) {
            return lum < 0.55f ? blend_color(base, RGB(255, 255, 255), 0.35f) : base;
        } else {
            return lum > 0.65f ? adjust_brightness(base, 0.72f) : base;
        }
    }
    return dark ? RGB(96, 205, 255) : RGB(0, 95, 184);
}

ThemePalette get_theme_palette(bool dark) {
    ThemePalette p;
    p.dark = dark;
    COLORREF acc = get_system_accent_color(dark);
    p.accent = acc;
    p.border_accent = acc;

    if (dark) {
        p.bg               = RGB(32, 32, 32);    // #202020 Explorer frame / status bar
        p.command_bar      = RGB(39, 39, 39);    // #272727 Explorer command bar
        p.canvas           = RGB(25, 25, 25);    // #191919 Explorer main file list canvas
        p.surface          = RGB(45, 45, 45);    // #2D2D2D Address bar / card surface
        p.surface_hover    = RGB(54, 54, 54);    // #363636 Hover fill
        p.surface_pressed  = RGB(41, 41, 41);    // #292929 Pressed fill
        p.surface_selected = blend_color(RGB(32, 32, 32), acc, 0.22f);
        p.border           = RGB(56, 56, 56);    // #383838 Subtle hairline divider
        p.control_border   = RGB(72, 72, 72);    // #484848 Control border
        p.text_primary     = RGB(255, 255, 255); // #FFFFFF
        p.text_secondary   = RGB(196, 196, 196); // #C4C4C4
        p.text_tertiary    = RGB(148, 148, 148); // #949494
        p.accent_hover     = blend_color(acc, RGB(255, 255, 255), 0.14f);
        p.accent_text      = RGB(16, 16, 16);
        p.success          = RGB(108, 203, 95);  // #6CCB5F
        p.success_bg       = RGB(34, 58, 36);
        p.warning          = RGB(252, 225, 0);
        p.danger           = RGB(255, 153, 164);
        p.drop_bg          = RGB(32, 36, 42);
        p.drop_active      = blend_color(RGB(25, 25, 25), acc, 0.28f);
    } else {
        p.bg               = RGB(243, 243, 243); // #F3F3F3 Explorer frame / status bar
        p.command_bar      = RGB(249, 249, 249); // #F9F9F9 Explorer command bar
        p.canvas           = RGB(255, 255, 255); // #FFFFFF Explorer main file list canvas
        p.surface          = RGB(255, 255, 255); // #FFFFFF Address bar / card surface
        p.surface_hover    = RGB(245, 245, 245); // #F5F5F5 Hover fill
        p.surface_pressed  = RGB(237, 237, 237); // #EDEDED Pressed fill
        p.surface_selected = blend_color(RGB(255, 255, 255), acc, 0.11f);
        p.border           = RGB(229, 229, 229); // #E5E5E5 Subtle hairline divider
        p.control_border   = RGB(212, 212, 212); // #D4D4D4 Control border
        p.text_primary     = RGB(26, 26, 26);    // #1A1A1A
        p.text_secondary   = RGB(92, 92, 92);    // #5C5C5C
        p.text_tertiary    = RGB(128, 128, 128); // #808080
        p.accent_hover     = adjust_brightness(acc, 0.88f);
        p.accent_text      = RGB(255, 255, 255);
        p.success          = RGB(15, 123, 15);   // #0F7B0F
        p.success_bg       = RGB(223, 246, 221); // #DFF6DD
        p.warning          = RGB(157, 93, 0);
        p.danger           = RGB(196, 43, 28);
        p.drop_bg          = RGB(248, 250, 253);
        p.drop_active      = blend_color(RGB(255, 255, 255), acc, 0.16f);
    }
    return p;
}

void apply_fluent_window_style(HWND hwnd, bool dark, bool acrylic_backdrop, COLORREF caption_color) {
    if (!hwnd) return;
    BOOL dark_val = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &dark_val, sizeof(dark_val));

    DWORD corner = kDwmwcpRound;
    DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &corner, sizeof(corner));

    auto pal = get_theme_palette(dark);
    COLORREF cap = (caption_color != CLR_INVALID) ? caption_color : pal.bg;
    DwmSetWindowAttribute(hwnd, kDwmwaCaptionColor, &cap, sizeof(cap));

    COLORREF bdr = pal.border;
    DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &bdr, sizeof(bdr));

    DWORD backdrop = acrylic_backdrop ? kDwmsbtTransientWindow : kDwmsbtMainWindow;
    DwmSetWindowAttribute(hwnd, kDwmwaSystemBackdropType, &backdrop, sizeof(backdrop));
}

int get_window_dpi(HWND hwnd) {
    if (hwnd) {
        UINT dpi = GetDpiForWindow(hwnd);
        if (dpi > 0) return static_cast<int>(dpi);
    }
    HDC hdc = GetDC(nullptr);
    int dpi = GetDeviceCaps(hdc, LOGPIXELSX);
    ReleaseDC(nullptr, hdc);
    return dpi > 0 ? dpi : 96;
}

int scale_dpi(int px, int dpi) {
    return MulDiv(px, dpi, 96);
}

float scale_dpi_f(float px, int dpi) {
    return px * (static_cast<float>(dpi) / 96.0f);
}

HFONT create_ui_font(int pt_size, int dpi, bool bold, bool mono) {
    int height = -MulDiv(pt_size, dpi, 72);
    const wchar_t* face = mono ? L"Cascadia Mono" : L"Microsoft YaHei UI";
    return CreateFontW(height, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL,
                       FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_SWISS, face);
}

const wchar_t* get_fluent_icon_font_name() {
    static const wchar_t* cached = []() -> const wchar_t* {
        if (is_font_installed(L"Segoe Fluent Icons")) return L"Segoe Fluent Icons";
        if (is_font_installed(L"Segoe MDL2 Assets"))  return L"Segoe MDL2 Assets";
        return L"Segoe UI Symbol";
    }();
    return cached;
}

HICON create_app_icon(int size_px) {
    if (size_px < 16) size_px = 32;
    HICON hRes = static_cast<HICON>(LoadImageW(
        GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(IDI_APPICON),
        IMAGE_ICON,
        size_px, size_px,
        LR_DEFAULTCOLOR));
    if (hRes) return hRes;
    return LoadIconW(nullptr, IDI_APPLICATION);
}

ID2D1Factory* get_d2d_factory() {
    if (!g_d2d_factory) {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d_factory);
    }
    return g_d2d_factory;
}

IDWriteFactory* get_dwrite_factory() {
    if (!g_dwrite_factory) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(&g_dwrite_factory));
    }
    return g_dwrite_factory;
}

// ============================================================
// D2DCanvas — Crisp Anti-Aliased Windows 11 Explorer Renderer
// ============================================================

D2DCanvas::~D2DCanvas() {
    if (in_draw_ && rt_) {
        rt_->EndDraw();
        in_draw_ = false;
    }
    if (dash_style_) { dash_style_->Release(); dash_style_ = nullptr; }
    if (rt_) { rt_->Release(); rt_ = nullptr; }
    if (mem_dc_) {
        if (old_bmp_) SelectObject(mem_dc_, old_bmp_);
        DeleteDC(mem_dc_);
        mem_dc_ = nullptr;
    }
    if (dib_) { DeleteObject(dib_); dib_ = nullptr; }
}

bool D2DCanvas::begin(HDC target_hdc, int width, int height) {
    if (!target_hdc || width <= 0 || height <= 0) return false;
    auto* fac = get_d2d_factory();
    if (!fac) return false;

    target_hdc_ = target_hdc;
    w_ = width;
    h_ = height;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down 32bpp
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    mem_dc_ = CreateCompatibleDC(target_hdc);
    dib_ = CreateDIBSection(target_hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!mem_dc_ || !dib_) return false;
    old_bmp_ = SelectObject(mem_dc_, dib_);

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    if (FAILED(fac->CreateDCRenderTarget(&props, &rt_)) || !rt_) return false;

    RECT sub{ 0, 0, width, height };
    if (FAILED(rt_->BindDC(mem_dc_, &sub))) return false;

    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    rt_->BeginDraw();
    in_draw_ = true;
    active_ = true;
    return true;
}

void D2DCanvas::end_and_blit() {
    if (!active_) return;
    if (in_draw_ && rt_) {
        rt_->EndDraw();
        in_draw_ = false;
    }
    if (target_hdc_ && mem_dc_) {
        BitBlt(target_hdc_, 0, 0, w_, h_, mem_dc_, 0, 0, SRCCOPY);
    }
    active_ = false;
}

void D2DCanvas::draw_hicon(HICON icon, int x, int y, int size_px) {
    if (!active_ || !icon || !mem_dc_) return;
    if (in_draw_ && rt_) {
        rt_->EndDraw();
        in_draw_ = false;
    }
    DrawIconEx(mem_dc_, x, y, icon, size_px, size_px, 0, nullptr, DI_NORMAL);
    if (rt_) {
        rt_->BeginDraw();
        in_draw_ = true;
    }
}

void D2DCanvas::clear(COLORREF color) {
    if (!in_draw_ || !rt_) return;
    rt_->Clear(to_d2d(color, 1.0f));
}

void D2DCanvas::fill_rect(const RECT& r, COLORREF color, float alpha) {
    if (!in_draw_ || !rt_) return;
    ID2D1SolidColorBrush* br = nullptr;
    if (SUCCEEDED(rt_->CreateSolidColorBrush(to_d2d(color, alpha), &br))) {
        rt_->FillRectangle(D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom), br);
        br->Release();
    }
}

void D2DCanvas::draw_line(float x1, float y1, float x2, float y2, COLORREF color, float width, float alpha) {
    if (!in_draw_ || !rt_) return;
    ID2D1SolidColorBrush* br = nullptr;
    if (SUCCEEDED(rt_->CreateSolidColorBrush(to_d2d(color, alpha), &br))) {
        // Snap horizontal/vertical 1px hairlines to pixel center for razor sharpness
        if (width <= 1.1f && std::abs(y1 - y2) < 0.01f) { y1 = std::floor(y1) + 0.5f; y2 = y1; }
        if (width <= 1.1f && std::abs(x1 - x2) < 0.01f) { x1 = std::floor(x1) + 0.5f; x2 = x1; }
        rt_->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), br, width);
        br->Release();
    }
}

void D2DCanvas::fill_round_rect(const RECT& r, float radius, COLORREF fill, float fill_alpha,
                                COLORREF stroke, float stroke_width, bool dashed) {
    fill_round_rect_f(D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom),
                      radius, fill, fill_alpha, stroke, stroke_width, dashed);
}

void D2DCanvas::fill_round_rect_f(const D2D1_RECT_F& r, float radius, COLORREF fill, float fill_alpha,
                                  COLORREF stroke, float stroke_width, bool dashed) {
    if (!in_draw_ || !rt_) return;
    if (fill != CLR_INVALID && fill_alpha > 0.0f) {
        ID2D1SolidColorBrush* br = nullptr;
        if (SUCCEEDED(rt_->CreateSolidColorBrush(to_d2d(fill, fill_alpha), &br))) {
            rt_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), br);
            br->Release();
        }
    }
    if (stroke != CLR_INVALID && stroke_width > 0.0f) {
        float inset = stroke_width * 0.5f;
        D2D1_RECT_F sr = D2D1::RectF(r.left + inset, r.top + inset, r.right - inset, r.bottom - inset);
        float srad = std::max(0.0f, radius - inset);
        ID2D1StrokeStyle* style = nullptr;
        if (dashed) {
            if (!dash_style_) {
                float dashes[] = { 4.5f, 3.5f };
                D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
                    D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                    D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f);
                get_d2d_factory()->CreateStrokeStyle(sp, dashes, 2, &dash_style_);
            }
            style = dash_style_;
        }
        ID2D1SolidColorBrush* br = nullptr;
        if (SUCCEEDED(rt_->CreateSolidColorBrush(to_d2d(stroke, 1.0f), &br))) {
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(sr, srad, srad), br, stroke_width, style);
            br->Release();
        }
    }
}

void D2DCanvas::fill_circle(float cx, float cy, float radius, COLORREF fill, COLORREF stroke, float stroke_width) {
    if (!in_draw_ || !rt_) return;
    D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius);
    if (fill != CLR_INVALID) {
        ID2D1SolidColorBrush* br = nullptr;
        if (SUCCEEDED(rt_->CreateSolidColorBrush(to_d2d(fill, 1.0f), &br))) {
            rt_->FillEllipse(el, br);
            br->Release();
        }
    }
    if (stroke != CLR_INVALID && stroke_width > 0.0f) {
        ID2D1SolidColorBrush* br = nullptr;
        if (SUCCEEDED(rt_->CreateSolidColorBrush(to_d2d(stroke, 1.0f), &br))) {
            rt_->DrawEllipse(el, br, stroke_width);
            br->Release();
        }
    }
}

void D2DCanvas::push_clip(const RECT& r) {
    if (!in_draw_ || !rt_) return;
    rt_->PushAxisAlignedClip(D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom),
                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
}

void D2DCanvas::pop_clip() {
    if (!in_draw_ || !rt_) return;
    rt_->PopAxisAlignedClip();
}

IDWriteTextFormat* D2DCanvas::make_format(const wchar_t* family, float px_size, bool bold, Align h_align, bool single_line) {
    auto* dw = get_dwrite_factory();
    if (!dw) return nullptr;
    IDWriteTextFormat* fmt = nullptr;
    if (FAILED(dw->CreateTextFormat(family, nullptr,
                                    bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                    px_size, L"zh-CN", &fmt)) || !fmt) {
        return nullptr;
    }
    DWRITE_TEXT_ALIGNMENT ta = DWRITE_TEXT_ALIGNMENT_LEADING;
    if (h_align == Align::Center) ta = DWRITE_TEXT_ALIGNMENT_CENTER;
    else if (h_align == Align::Right) ta = DWRITE_TEXT_ALIGNMENT_TRAILING;
    fmt->SetTextAlignment(ta);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt->SetWordWrapping(single_line ? DWRITE_WORD_WRAPPING_NO_WRAP : DWRITE_WORD_WRAPPING_WRAP);
    if (single_line) {
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        IDWriteInlineObject* ellip = nullptr;
        if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(fmt, &ellip)) && ellip) {
            fmt->SetTrimming(&trim, ellip);
            ellip->Release();
        }
    }
    return fmt;
}

void D2DCanvas::draw_text(const std::wstring& text, const RECT& r, float px_size, COLORREF color,
                          bool bold, Align h_align, bool single_line, bool mono) {
    if (!in_draw_ || !rt_ || text.empty()) return;
    const wchar_t* family = mono ? L"Cascadia Mono" : L"Microsoft YaHei UI";
    IDWriteTextFormat* fmt = make_format(family, px_size, bold, h_align, single_line);
    if (!fmt) return;
    ID2D1SolidColorBrush* br = nullptr;
    if (SUCCEEDED(rt_->CreateSolidColorBrush(to_d2d(color, 1.0f), &br))) {
        D2D1_RECT_F dr = D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom);
        rt_->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), fmt, dr, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        br->Release();
    }
    fmt->Release();
}

void D2DCanvas::draw_icon(const wchar_t* glyph, const RECT& r, float px_size, COLORREF color, Align h_align) {
    if (!in_draw_ || !rt_ || !glyph || !glyph[0]) return;
    IDWriteTextFormat* fmt = make_format(get_fluent_icon_font_name(), px_size, false, h_align, true);
    if (!fmt) return;
    ID2D1SolidColorBrush* br = nullptr;
    if (SUCCEEDED(rt_->CreateSolidColorBrush(to_d2d(color, 1.0f), &br))) {
        D2D1_RECT_F dr = D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom);
        rt_->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), fmt, dr, br, D2D1_DRAW_TEXT_OPTIONS_NONE);
        br->Release();
    }
    fmt->Release();
}

float D2DCanvas::measure_text_width(const std::wstring& text, float px_size, bool bold, bool mono) {
    auto* dw = get_dwrite_factory();
    if (!dw || text.empty()) return 0.0f;
    const wchar_t* family = mono ? L"Cascadia Mono" : L"Microsoft YaHei UI";
    IDWriteTextFormat* fmt = make_format(family, px_size, bold, Align::Left, true);
    if (!fmt) return 0.0f;
    IDWriteTextLayout* layout = nullptr;
    float w = 0.0f;
    if (SUCCEEDED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fmt, 4096.0f, 128.0f, &layout)) && layout) {
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(layout->GetMetrics(&tm))) w = tm.widthIncludingTrailingWhitespace;
        layout->Release();
    }
    fmt->Release();
    return w;
}

} // namespace mtqt::ui
