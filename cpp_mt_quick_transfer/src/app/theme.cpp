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
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwaSystemBackdropType = 38;
constexpr DWORD kDwmwcpRound = 2;
constexpr DWORD kDwmsbtMainWindow = 2;      // Mica
constexpr DWORD kDwmsbtTransientWindow = 3; // Acrylic

ID2D1Factory*   g_d2d_factory = nullptr;
IDWriteFactory* g_dwrite_factory = nullptr;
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

ThemePalette get_theme_palette(bool dark) {
    ThemePalette p;
    p.dark = dark;
    if (dark) {
        p.bg               = RGB(32, 32, 32);
        p.surface          = RGB(43, 43, 43);
        p.surface_hover    = RGB(54, 54, 54);
        p.surface_selected = RGB(36, 62, 92);
        p.border           = RGB(66, 66, 66);
        p.border_accent    = RGB(96, 205, 255);
        p.text_primary     = RGB(245, 245, 245);
        p.text_secondary   = RGB(176, 176, 176);
        p.accent           = RGB(76, 194, 255);
        p.accent_hover     = RGB(108, 207, 255);
        p.accent_text      = RGB(16, 16, 16);
        p.success          = RGB(108, 203, 95);
        p.warning          = RGB(252, 225, 0);
        p.danger           = RGB(255, 153, 164);
        p.drop_bg          = RGB(38, 46, 56);
        p.drop_active      = RGB(40, 70, 102);
    } else {
        p.bg               = RGB(243, 243, 243);
        p.surface          = RGB(255, 255, 255);
        p.surface_hover    = RGB(247, 249, 252);
        p.surface_selected = RGB(230, 242, 255);
        p.border           = RGB(226, 226, 226);
        p.border_accent    = RGB(0, 103, 192);
        p.text_primary     = RGB(26, 26, 26);
        p.text_secondary   = RGB(96, 96, 96);
        p.accent           = RGB(0, 103, 192);
        p.accent_hover     = RGB(0, 90, 170);
        p.accent_text      = RGB(255, 255, 255);
        p.success          = RGB(15, 123, 15);
        p.warning          = RGB(157, 93, 0);
        p.danger           = RGB(196, 43, 28);
        p.drop_bg          = RGB(242, 248, 255);
        p.drop_active      = RGB(214, 236, 255);
    }
    return p;
}

void apply_fluent_window_style(HWND hwnd, bool dark, bool acrylic_backdrop) {
    if (!hwnd) return;
    BOOL dark_val = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &dark_val, sizeof(dark_val));

    DWORD corner = kDwmwcpRound;
    DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &corner, sizeof(corner));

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

HICON create_app_icon(int size_px) {
    if (size_px < 16) size_px = 32;
    HICON hRes = static_cast<HICON>(LoadImageW(
        GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(IDI_APPICON),
        IMAGE_ICON,
        size_px, size_px,
        LR_DEFAULTCOLOR));
    if (hRes) return hRes;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = size_px;
    bi.bV5Height = -size_px; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !bits) return nullptr;

    uint32_t* px = static_cast<uint32_t*>(bits);
    const float s = static_cast<float>(size_px);
    const float r = s * 0.22f; // rounded square radius
    const float pad = s * 0.06f;

    auto sdf_round_box = [&](float x, float y) -> float {
        float cx = x - s * 0.5f;
        float cy = y - s * 0.5f;
        float bx = s * 0.5f - pad - r;
        float by = s * 0.5f - pad - r;
        float qx = std::abs(cx) - bx;
        float qy = std::abs(cy) - by;
        return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
    };

    // Draw crisp Fluent blue gradient badge with white bidirectional transfer arrows
    for (int y = 0; y < size_px; ++y) {
        for (int x = 0; x < size_px; ++x) {
            float fx = x + 0.5f;
            float fy = y + 0.5f;
            float d = sdf_round_box(fx, fy);
            if (d > 1.0f) {
                px[y * size_px + x] = 0;
                continue;
            }
            float alpha = std::clamp(0.5f - d, 0.0f, 1.0f);

            // Fluent blue gradient (#0078D4 -> #005FB8)
            float t = fy / s;
            float R = 0.0f + t * 8.0f;
            float G = 128.0f - t * 36.0f;
            float B = 224.0f - t * 34.0f;

            // Normalized coords [0..1]
            float u = fx / s;
            float v = fy / s;

            // Right-pointing arrow (upper: y ~ 0.36) and left-pointing arrow (lower: y ~ 0.64)
            bool white = false;
            // Upper shaft
            if (u >= 0.22f && u <= 0.66f && std::abs(v - 0.37f) <= 0.055f) white = true;
            // Upper arrowhead pointing right (tip at u=0.79, v=0.37)
            if (u >= 0.56f && u <= 0.80f && std::abs(v - 0.37f) <= (0.80f - u) * 0.72f) white = true;
            // Lower shaft
            if (u >= 0.34f && u <= 0.78f && std::abs(v - 0.63f) <= 0.055f) white = true;
            // Lower arrowhead pointing left (tip at u=0.20, v=0.63)
            if (u >= 0.20f && u <= 0.44f && std::abs(v - 0.63f) <= (u - 0.20f) * 0.72f) white = true;

            if (white) {
                R = 255.0f; G = 255.0f; B = 255.0f;
            }

            uint8_t a = static_cast<uint8_t>(std::round(alpha * 255.0f));
            uint8_t r8 = static_cast<uint8_t>(std::round(R * alpha));
            uint8_t g8 = static_cast<uint8_t>(std::round(G * alpha));
            uint8_t b8 = static_cast<uint8_t>(std::round(B * alpha));
            px[y * size_px + x] = (static_cast<uint32_t>(a) << 24) |
                                  (static_cast<uint32_t>(r8) << 16) |
                                  (static_cast<uint32_t>(g8) << 8) |
                                  static_cast<uint32_t>(b8);
        }
    }

    HBITMAP hMask = CreateBitmap(size_px, size_px, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(hColor);
    DeleteObject(hMask);
    return icon;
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

void fill_round_rect(ID2D1RenderTarget* rt, const D2D1_RECT_F& r, float radius,
                     COLORREF fill, float fill_alpha,
                     COLORREF stroke, float stroke_width) {
    if (!rt) return;
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, radius, radius);
    if (fill != CLR_INVALID) {
        ID2D1SolidColorBrush* br = nullptr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(to_d2d(fill, fill_alpha), &br))) {
            rt->FillRoundedRectangle(rr, br);
            br->Release();
        }
    }
    if (stroke != CLR_INVALID && stroke_width > 0.0f) {
        ID2D1SolidColorBrush* br = nullptr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(to_d2d(stroke, 1.0f), &br))) {
            rt->DrawRoundedRectangle(rr, br, stroke_width);
            br->Release();
        }
    }
}

void draw_text_d2d(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, const std::wstring& text,
                   const D2D1_RECT_F& r, COLORREF color) {
    if (!rt || !fmt || text.empty()) return;
    ID2D1SolidColorBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(to_d2d(color, 1.0f), &br))) {
        rt->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()), fmt, r, br,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
        br->Release();
    }
}

} // namespace mtqt::ui
