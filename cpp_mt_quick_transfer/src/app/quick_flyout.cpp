#include "app/quick_flyout.h"
#include "app/theme.h"

#include <windowsx.h>

#include <algorithm>

namespace mtqt::ui {

namespace {

constexpr int HIT_RESCAN   = 1;
constexpr int HIT_CLOSE    = 2;
constexpr int HIT_QR       = 3;
constexpr int HIT_PAIR     = 4;
constexpr int HIT_MAIN     = 5;
constexpr int HIT_PEER_BASE = 1000;

constexpr UINT_PTR TIMER_FLYOUT_ANIM = 201;

std::wstring basename_of(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

} // namespace

QuickFlyoutWindow::~QuickFlyoutWindow() {
    if (hwnd_ && IsWindow(hwnd_)) DestroyWindow(hwnd_);
    if (mt_icon_) DestroyIcon(mt_icon_);
}

void QuickFlyoutWindow::show_at(int screen_x, int screen_y,
                                const std::vector<std::wstring>& paths,
                                const std::vector<PeerEndpoint>& initial_peers) {
    if (paths.empty()) return;
    paths_ = paths;
    peers_ = initial_peers;
    hover_id_ = -1;
    kbd_peer_idx_ = peers_.empty() ? -1 : 0;
    anim_tick_ = 0;
    scanning_hint_ = true;

    if (screen_x < 0 || screen_y < 0) {
        POINT pt{};
        GetCursorPos(&pt);
        anchor_x_ = pt.x;
        anchor_y_ = pt.y;
    } else {
        anchor_x_ = screen_x;
        anchor_y_ = screen_y;
    }

    if (!hwnd_ || !IsWindow(hwnd_)) {
        static bool reg = false;
        if (!reg) {
            WNDCLASSEXW wc{ sizeof(wc) };
            wc.style = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
            wc.lpfnWndProc = &QuickFlyoutWindow::wnd_proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"MTQT_DynamicQuickFlyout";
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassExW(&wc);
            reg = true;
        }
        if (!mt_icon_) mt_icon_ = create_app_icon(scale_dpi(20, get_window_dpi(nullptr)));
        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            L"MTQT_DynamicQuickFlyout",
            L"MT 文件快传",
            WS_POPUP | WS_CLIPSIBLINGS,
            anchor_x_, anchor_y_, 340, 260,
            nullptr, nullptr, GetModuleHandleW(nullptr), this);
    }

    if (!hwnd_) return;
    apply_fluent_window_style(hwnd_, is_system_dark_mode(), true);
    reposition_and_resize();
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    SetTimer(hwnd_, TIMER_FLYOUT_ANIM, 400, nullptr);
    if (on_visibility_changed_) on_visibility_changed_(true);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void QuickFlyoutWindow::update_peers(const std::vector<PeerEndpoint>& peers) {
    if (!is_visible()) return;
    peers_ = peers;
    if (kbd_peer_idx_ >= static_cast<int>(peers_.size())) {
        kbd_peer_idx_ = peers_.empty() ? -1 : 0;
    } else if (kbd_peer_idx_ < 0 && !peers_.empty()) {
        kbd_peer_idx_ = 0;
    }
    reposition_and_resize();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void QuickFlyoutWindow::hide() {
    if (hwnd_ && IsWindow(hwnd_)) {
        bool was_vis = IsWindowVisible(hwnd_) != FALSE;
        KillTimer(hwnd_, TIMER_FLYOUT_ANIM);
        ShowWindow(hwnd_, SW_HIDE);
        if (was_vis && on_visibility_changed_) on_visibility_changed_(false);
    }
}

bool QuickFlyoutWindow::is_visible() const {
    return hwnd_ && IsWindow(hwnd_) && IsWindowVisible(hwnd_);
}

void QuickFlyoutWindow::reposition_and_resize() {
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    int dpi = get_window_dpi(hwnd_);
    int w = scale_dpi(344, dpi);
    int hdr_h = scale_dpi(54, dpi);
    int row_h = scale_dpi(52, dpi);
    int empty_h = scale_dpi(66, dpi);
    int foot_h = scale_dpi(48, dpi);
    int visible_rows = static_cast<int>(std::min<size_t>(peers_.size(), 7));
    int body_h = visible_rows > 0 ? (visible_rows * row_h + scale_dpi(6, dpi)) : empty_h;
    int h = hdr_h + body_h + foot_h + scale_dpi(12, dpi);

    POINT pt{ anchor_x_, anchor_y_ };
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    RECT wa{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (GetMonitorInfoW(mon, &mi)) wa = mi.rcWork;

    int x = anchor_x_ + scale_dpi(4, dpi);
    int y = anchor_y_ + scale_dpi(4, dpi);
    if (x + w > wa.right - 8) x = std::max<int>(wa.left + 8, anchor_x_ - w - scale_dpi(4, dpi));
    if (y + h > wa.bottom - 8) y = std::max<int>(wa.top + 8, wa.bottom - h - 8);
    if (x < wa.left + 8) x = wa.left + 8;
    if (y < wa.top + 8) y = wa.top + 8;

    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
}

void QuickFlyoutWindow::trigger_item(int id) {
    auto saved_paths = paths_;
    if (id == HIT_CLOSE) {
        hide();
        return;
    }
    if (id == HIT_RESCAN) {
        scanning_hint_ = true;
        anim_tick_ = 0;
        if (on_rescan_) on_rescan_();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    hide();
    if (id == HIT_QR) {
        if (on_qr_) on_qr_(saved_paths);
    } else if (id == HIT_PAIR) {
        if (on_pair_) on_pair_(saved_paths);
    } else if (id == HIT_MAIN) {
        if (on_open_main_) on_open_main_(saved_paths);
    } else if (id >= HIT_PEER_BASE) {
        size_t idx = static_cast<size_t>(id - HIT_PEER_BASE);
        if (idx < peers_.size() && on_send_peer_) {
            on_send_peer_(peers_[idx], saved_paths);
        }
    }
}

LRESULT CALLBACK QuickFlyoutWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    QuickFlyoutWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<QuickFlyoutWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<QuickFlyoutWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handle_msg(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT QuickFlyoutWindow::handle_msg(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paint();
            return 0;
        case WM_TIMER:
            if (wp == TIMER_FLYOUT_ANIM) {
                ++anim_tick_;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                hide();
            }
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                hide();
                return 0;
            }
            if (wp == VK_DOWN && !peers_.empty()) {
                kbd_peer_idx_ = (kbd_peer_idx_ + 1) % static_cast<int>(std::min<size_t>(peers_.size(), 7));
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_UP && !peers_.empty()) {
                int cnt = static_cast<int>(std::min<size_t>(peers_.size(), 7));
                kbd_peer_idx_ = (kbd_peer_idx_ - 1 + cnt) % cnt;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_RETURN && kbd_peer_idx_ >= 0 && static_cast<size_t>(kbd_peer_idx_) < peers_.size()) {
                trigger_item(HIT_PEER_BASE + kbd_peer_idx_);
                return 0;
            }
            return 0;
        case WM_MOUSEMOVE: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            int found = -1;
            for (const auto& h : hits_) {
                if (PtInRect(&h.rect, pt)) { found = h.id; break; }
            }
            if (found != hover_id_) {
                hover_id_ = found;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            hover_id_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            for (const auto& h : hits_) {
                if (PtInRect(&h.rect, pt)) {
                    trigger_item(h.id);
                    return 0;
                }
            }
            return 0;
        }
        case WM_SETTINGCHANGE:
            apply_fluent_window_style(hwnd_, is_system_dark_mode(), true);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd_, TIMER_FLYOUT_ANIM);
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

void QuickFlyoutWindow::paint() {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd_, &ps);
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    int dpi = get_window_dpi(hwnd_);
    auto pal = get_current_palette();

    hits_.clear();

    D2DCanvas cv;
    if (!cv.begin(hdc, cw, ch)) {
        EndPaint(hwnd_, &ps);
        return;
    }

    float r4 = scale_dpi_f(4.0f, dpi);
    float r6 = scale_dpi_f(6.0f, dpi);
    float f_title = scale_dpi_f(13.0f, dpi);
    float f_bold  = scale_dpi_f(12.5f, dpi);
    float f_small = scale_dpi_f(11.0f, dpi);
    float f_mono  = scale_dpi_f(11.5f, dpi);

    // Explorer Acrylic context flyout surface
    cv.clear(pal.command_bar);
    cv.fill_round_rect_f(D2D1::RectF(0.0f, 0.0f, (float)cw, (float)ch), 0.0f,
                         CLR_INVALID, 0.0f, pal.control_border, 1.0f);

    // 1. Header bar with MT icon, selection summary, Refresh & Close vector icons
    int pad = scale_dpi(12, dpi);
    int ico_sz = scale_dpi(20, dpi);
    if (mt_icon_) {
        cv.draw_hicon(mt_icon_, pad, scale_dpi(10, dpi), ico_sz);
    }

    RECT r_close{ cw - scale_dpi(34, dpi), scale_dpi(8, dpi), cw - scale_dpi(8, dpi), scale_dpi(32, dpi) };
    RECT r_scan{ cw - scale_dpi(66, dpi), scale_dpi(8, dpi), cw - scale_dpi(38, dpi), scale_dpi(32, dpi) };
    hits_.push_back({ HIT_RESCAN, r_scan });
    hits_.push_back({ HIT_CLOSE, r_close });

    auto draw_mini_icon_btn = [&](const RECT& r, int id, const wchar_t* glyph, bool danger = false) {
        if (hover_id_ == id) {
            cv.fill_round_rect(r, r4, danger ? pal.danger : pal.surface_hover, 1.0f,
                               danger ? pal.danger : pal.border, 1.0f);
            cv.draw_icon(glyph, r, scale_dpi_f(12.0f, dpi), danger ? RGB(255, 255, 255) : pal.accent);
        } else {
            cv.draw_icon(glyph, r, scale_dpi_f(12.0f, dpi), pal.text_secondary);
        }
    };
    draw_mini_icon_btn(r_scan, HIT_RESCAN, icons::Refresh);
    draw_mini_icon_btn(r_close, HIT_CLOSE, icons::Cancel, true);

    std::wstring title = L"MT 文件快传 · ";
    if (paths_.size() == 1) title += basename_of(paths_[0]);
    else title += std::to_wstring(paths_.size()) + L" 项";
    RECT r_title{ pad + ico_sz + scale_dpi(8, dpi), scale_dpi(8, dpi), r_scan.left - 4, scale_dpi(30, dpi) };
    cv.draw_text(title, r_title, f_title, pal.text_primary, true);

    // Live continuous monitoring status line
    static const wchar_t* dots[] = { L".", L"..", L"..." };
    float dot_x = (float)(pad + scale_dpi(4, dpi));
    float dot_y = (float)scale_dpi(41, dpi);
    cv.fill_circle(dot_x, dot_y, scale_dpi_f(3.0f, dpi), peers_.empty() ? pal.accent : pal.success);
    std::wstring sub = !peers_.empty()
        ? (L"实时在线 " + std::to_wstring(peers_.size()) + L" 台（上下线自动同步，点击即发）")
        : (std::wstring(L"正在实时监测局域网 MT 管理器 / Python 客户端") + dots[anim_tick_ % 3]);
    RECT r_sub{ pad + scale_dpi(12, dpi), scale_dpi(32, dpi), cw - pad, scale_dpi(50, dpi) };
    cv.draw_text(sub, r_sub, f_small, peers_.empty() ? pal.text_secondary : pal.success);

    // Hairline divider
    int y = scale_dpi(54, dpi);
    cv.draw_line(0, (float)y, (float)cw, (float)y, pal.border, 1.0f);
    y += scale_dpi(6, dpi);

    // 2. Live Peer Rows (Explorer Context Flyout style with 3px accent pill!)
    int row_h = scale_dpi(52, dpi);
    if (peers_.empty()) {
        RECT re{ pad, y, cw - pad, y + scale_dpi(58, dpi) };
        cv.draw_text(
            scanning_hint_
                ? L"已绕过 VPN 虚拟网卡并在物理局域网实时探测...\n如手机刚打开「文件快传 -> 接收」，设备将自动出现"
                : L"未检测到在线接收端\n请确认手机 MT 管理器处于「接收」界面，或使用下方扫码/配对码",
            re, f_small, pal.text_tertiary, false, D2DCanvas::Align::Center, false);
        y += scale_dpi(64, dpi);
    } else {
        size_t max_show = std::min<size_t>(peers_.size(), 7);
        for (size_t i = 0; i < max_show; ++i) {
            const auto& p = peers_[i];
            int hit_id = HIT_PEER_BASE + static_cast<int>(i);
            RECT r_row{ scale_dpi(6, dpi), y, cw - scale_dpi(6, dpi), y + row_h - scale_dpi(4, dpi) };
            hits_.push_back({ hit_id, r_row });

            bool active = (hover_id_ == hit_id) || (hover_id_ < HIT_PEER_BASE && kbd_peer_idx_ == static_cast<int>(i));
            if (active) {
                cv.fill_round_rect(r_row, r4, pal.surface_selected, 1.0f, pal.border, 0.8f);
                float pw = scale_dpi_f(3.0f, dpi);
                float ph = scale_dpi_f(18.0f, dpi);
                float py = (r_row.top + r_row.bottom - ph) * 0.5f;
                cv.fill_round_rect_f(D2D1::RectF((float)r_row.left + 2.0f, py,
                                                 (float)r_row.left + 2.0f + pw, py + ph),
                                     pw * 0.5f, pal.accent);
            }

            // Device vector icon
            int isz = scale_dpi(30, dpi);
            int ix = r_row.left + scale_dpi(10, dpi);
            int iy = r_row.top + (r_row.bottom - r_row.top - isz) / 2;
            RECT rg{ ix, iy, ix + isz, iy + isz };
            cv.fill_round_rect(rg, r6, pal.surface, 1.0f, pal.border, 1.0f);
            const wchar_t* glyph = (p.device_type == "phone") ? icons::Phone
                                   : (p.device_type == "tablet" ? icons::Tablet : icons::ThisPC);
            cv.draw_icon(glyph, rg, scale_dpi_f(14.0f, dpi), pal.accent);

            // SAS pill on right
            int sas_w = scale_dpi(72, dpi);
            RECT rsas{ r_row.right - sas_w - scale_dpi(8, dpi), r_row.top + scale_dpi(11, dpi),
                       r_row.right - scale_dpi(8, dpi), r_row.bottom - scale_dpi(11, dpi) };
            if (!p.pairing_code.empty()) {
                cv.fill_round_rect(rsas, r4, pal.surface, 1.0f, pal.border, 1.0f);
                cv.draw_text(utf8_to_wide(p.pairing_code), rsas, f_mono, pal.accent, true,
                             D2DCanvas::Align::Center, true, true);
            }

            // Name + IP:Port
            int tx = rg.right + scale_dpi(8, dpi);
            RECT rn{ tx, r_row.top + scale_dpi(5, dpi), rsas.left - 6, r_row.top + scale_dpi(24, dpi) };
            cv.draw_text(utf8_to_wide(p.name), rn, f_bold, pal.text_primary, true);

            RECT ra{ tx, r_row.top + scale_dpi(25, dpi), rsas.left - 6, r_row.bottom - scale_dpi(4, dpi) };
            cv.draw_text(utf8_to_wide(p.host + ":" + std::to_string(p.port) + " · " + p.source),
                         ra, f_small, pal.text_secondary);

            y += row_h;
        }
    }

    // 3. Explorer Footer Quick Actions Bar
    int fy = ch - scale_dpi(42, dpi);
    cv.draw_line(0, (float)(fy - scale_dpi(6, dpi)), (float)cw, (float)(fy - scale_dpi(6, dpi)), pal.border, 1.0f);

    int gap = scale_dpi(6, dpi);
    int bw = (cw - pad * 2 - gap * 2) / 3;
    int bh = scale_dpi(30, dpi);
    struct FBtn { int id; const wchar_t* ico; const wchar_t* label; };
    FBtn fbtns[3] = {
        { HIT_QR,   icons::QRCode,     L"扫码发送" },
        { HIT_PAIR, icons::Dialpad,    L"配对码/IP" },
        { HIT_MAIN, icons::OpenNewWin, L"主窗口" },
    };
    for (int i = 0; i < 3; ++i) {
        RECT rb{ pad + i * (bw + gap), fy, pad + i * (bw + gap) + bw, fy + bh };
        hits_.push_back({ fbtns[i].id, rb });
        bool hov = (hover_id_ == fbtns[i].id);
        cv.fill_round_rect(rb, r4, hov ? pal.surface_hover : pal.surface, 1.0f,
                           hov ? pal.accent : pal.control_border, 1.0f);
        RECT ri{ rb.left + scale_dpi(8, dpi), rb.top, rb.left + scale_dpi(22, dpi), rb.bottom };
        cv.draw_icon(fbtns[i].ico, ri, scale_dpi_f(12.0f, dpi), hov ? pal.accent : pal.text_secondary);
        RECT rt{ ri.right + scale_dpi(4, dpi), rb.top, rb.right - scale_dpi(4, dpi), rb.bottom };
        cv.draw_text(fbtns[i].label, rt, f_small, hov ? pal.accent : pal.text_primary);
    }

    cv.end_and_blit();
    EndPaint(hwnd_, &ps);
}

} // namespace mtqt::ui
