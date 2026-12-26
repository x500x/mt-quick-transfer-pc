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
        if (!mt_icon_) mt_icon_ = create_app_icon(20);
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

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP hbuf = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ obuf = SelectObject(mem, hbuf);

    HBRUSH bg = CreateSolidBrush(pal.surface);
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    HPEN bpen = CreatePen(PS_SOLID, 1, pal.border);
    HGDIOBJ op0 = SelectObject(mem, bpen);
    HGDIOBJ ob0 = SelectObject(mem, GetStockObject(NULL_BRUSH));
    Rectangle(mem, 0, 0, cw, ch);
    SelectObject(mem, ob0);
    SelectObject(mem, op0);
    DeleteObject(bpen);

    SetBkMode(mem, TRANSPARENT);
    HFONT f_title = create_ui_font(10, dpi, true);
    HFONT f_ui    = create_ui_font(9, dpi, false);
    HFONT f_bold  = create_ui_font(9, dpi, true);
    HFONT f_small = create_ui_font(8, dpi, false);
    HFONT f_mono  = create_ui_font(9, dpi, true, true);

    HGDIOBJ of0 = SelectObject(mem, f_title);

    // 1. Header bar with MT icon, selection summary, Refresh & Close
    int pad = scale_dpi(12, dpi);
    int ico_sz = scale_dpi(20, dpi);
    if (mt_icon_) {
        DrawIconEx(mem, pad, scale_dpi(10, dpi), mt_icon_, ico_sz, ico_sz, 0, nullptr, DI_NORMAL);
    }

    RECT r_close{ cw - scale_dpi(34, dpi), scale_dpi(8, dpi), cw - scale_dpi(8, dpi), scale_dpi(32, dpi) };
    RECT r_scan{ cw - scale_dpi(66, dpi), scale_dpi(8, dpi), cw - scale_dpi(38, dpi), scale_dpi(32, dpi) };
    hits_.push_back({ HIT_RESCAN, r_scan });
    hits_.push_back({ HIT_CLOSE, r_close });

    auto draw_mini_icon_btn = [&](const RECT& r, int id, const wchar_t* glyph, bool danger = false) {
        if (hover_id_ == id) {
            HBRUSH hb = CreateSolidBrush(danger ? pal.danger : pal.surface_selected);
            HPEN hp = CreatePen(PS_NULL, 0, 0);
            HGDIOBJ ob = SelectObject(mem, hb);
            HGDIOBJ op = SelectObject(mem, hp);
            RoundRect(mem, r.left, r.top, r.right, r.bottom, scale_dpi(6, dpi), scale_dpi(6, dpi));
            SelectObject(mem, ob); SelectObject(mem, op);
            DeleteObject(hb); DeleteObject(hp);
            SetTextColor(mem, danger ? RGB(255, 255, 255) : pal.accent);
        } else {
            SetTextColor(mem, pal.text_secondary);
        }
        SelectObject(mem, f_ui);
        RECT tr = r;
        DrawTextW(mem, glyph, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    };
    draw_mini_icon_btn(r_scan, HIT_RESCAN, L"🔄");
    draw_mini_icon_btn(r_close, HIT_CLOSE, L"×", true);

    SelectObject(mem, f_title);
    SetTextColor(mem, pal.text_primary);
    std::wstring title = L"MT 文件快传 · ";
    if (paths_.size() == 1) title += basename_of(paths_[0]);
    else title += std::to_wstring(paths_.size()) + L" 项";
    RECT r_title{ pad + ico_sz + scale_dpi(8, dpi), scale_dpi(8, dpi), r_scan.left - 4, scale_dpi(30, dpi) };
    DrawTextW(mem, title.c_str(), static_cast<int>(title.size()), &r_title,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // Live continuous monitoring subtitle
    SelectObject(mem, f_small);
    SetTextColor(mem, peers_.empty() ? pal.text_secondary : pal.success);
    static const wchar_t* dots[] = { L".", L"..", L"..." };
    std::wstring sub;
    if (!peers_.empty()) {
        sub = L"● 实时在线 " + std::to_wstring(peers_.size()) + L" 台（上下线自动同步，点击即发）";
    } else {
        sub = std::wstring(L"● 正在实时监测局域网 MT 管理器 / Python 客户端") + dots[anim_tick_ % 3];
    }
    RECT r_sub{ pad, scale_dpi(32, dpi), cw - pad, scale_dpi(50, dpi) };
    DrawTextW(mem, sub.c_str(), static_cast<int>(sub.size()), &r_sub,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // Header divider
    int y = scale_dpi(54, dpi);
    HPEN dpen = CreatePen(PS_SOLID, 1, pal.border);
    HGDIOBJ op1 = SelectObject(mem, dpen);
    MoveToEx(mem, pad, y, nullptr);
    LineTo(mem, cw - pad, y);
    SelectObject(mem, op1);
    DeleteObject(dpen);
    y += scale_dpi(6, dpi);

    // 2. Live Peer Rows
    int row_h = scale_dpi(52, dpi);
    if (peers_.empty()) {
        RECT re{ pad, y, cw - pad, y + scale_dpi(58, dpi) };
        SelectObject(mem, f_small);
        SetTextColor(mem, pal.text_secondary);
        DrawTextW(mem,
            scanning_hint_
                ? L"已自动绕过 VPN 虚拟网卡并在物理局域网/本机实时探测...\n如手机刚打开「文件快传 -> 接收」，设备将自动出现"
                : L"未检测到在线接收端\n请确认手机 MT 管理器处于「接收」界面，或直接用下方扫码/配对码发送",
            -1, &re, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
        y += scale_dpi(64, dpi);
    } else {
        size_t max_show = std::min<size_t>(peers_.size(), 7);
        for (size_t i = 0; i < max_show; ++i) {
            const auto& p = peers_[i];
            int hit_id = HIT_PEER_BASE + static_cast<int>(i);
            RECT r_row{ scale_dpi(8, dpi), y, cw - scale_dpi(8, dpi), y + row_h - scale_dpi(4, dpi) };
            hits_.push_back({ hit_id, r_row });

            bool active = (hover_id_ == hit_id) || (hover_id_ < HIT_PEER_BASE && kbd_peer_idx_ == static_cast<int>(i));
            if (active) {
                HBRUSH rb = CreateSolidBrush(pal.surface_selected);
                HPEN rp = CreatePen(PS_SOLID, 1, pal.accent);
                HGDIOBJ ob = SelectObject(mem, rb);
                HGDIOBJ op = SelectObject(mem, rp);
                RoundRect(mem, r_row.left, r_row.top, r_row.right, r_row.bottom, scale_dpi(8, dpi), scale_dpi(8, dpi));
                SelectObject(mem, ob); SelectObject(mem, op);
                DeleteObject(rb); DeleteObject(rp);
            }

            // Device glyph
            RECT rg{ r_row.left + scale_dpi(8, dpi), r_row.top, r_row.left + scale_dpi(34, dpi), r_row.bottom };
            SelectObject(mem, f_title);
            SetTextColor(mem, pal.accent);
            const wchar_t* glyph = (p.device_type == "phone") ? L"📱" : (p.device_type == "tablet" ? L"📲" : L"💻");
            DrawTextW(mem, glyph, -1, &rg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            // SAS pill on right
            int sas_w = scale_dpi(74, dpi);
            RECT rsas{ r_row.right - sas_w - scale_dpi(8, dpi), r_row.top + scale_dpi(11, dpi),
                       r_row.right - scale_dpi(8, dpi), r_row.bottom - scale_dpi(11, dpi) };
            if (!p.pairing_code.empty()) {
                HBRUSH sb = CreateSolidBrush(pal.drop_bg);
                HPEN sp = CreatePen(PS_SOLID, 1, pal.border);
                HGDIOBJ ob = SelectObject(mem, sb);
                HGDIOBJ op = SelectObject(mem, sp);
                RoundRect(mem, rsas.left, rsas.top, rsas.right, rsas.bottom, scale_dpi(6, dpi), scale_dpi(6, dpi));
                SelectObject(mem, ob); SelectObject(mem, op);
                DeleteObject(sb); DeleteObject(sp);

                SelectObject(mem, f_mono);
                SetTextColor(mem, pal.accent);
                std::wstring wc = utf8_to_wide(p.pairing_code);
                DrawTextW(mem, wc.c_str(), static_cast<int>(wc.size()), &rsas, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }

            // Name + IP:Port
            int tx = rg.right + scale_dpi(6, dpi);
            SelectObject(mem, f_bold);
            SetTextColor(mem, pal.text_primary);
            std::wstring wn = utf8_to_wide(p.name);
            RECT rn{ tx, r_row.top + scale_dpi(5, dpi), rsas.left - 6, r_row.top + scale_dpi(25, dpi) };
            DrawTextW(mem, wn.c_str(), static_cast<int>(wn.size()), &rn, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            SelectObject(mem, f_small);
            SetTextColor(mem, pal.text_secondary);
            std::wstring wa = utf8_to_wide(p.host + ":" + std::to_string(p.port) + " · " + p.source);
            RECT ra{ tx, r_row.top + scale_dpi(26, dpi), rsas.left - 6, r_row.bottom - scale_dpi(4, dpi) };
            DrawTextW(mem, wa.c_str(), static_cast<int>(wa.size()), &ra, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            y += row_h;
        }
    }

    // 3. Footer Quick Actions Strip (QR / Pairing / Open Main)
    int fy = ch - scale_dpi(44, dpi);
    HPEN fpen = CreatePen(PS_SOLID, 1, pal.border);
    HGDIOBJ op2 = SelectObject(mem, fpen);
    MoveToEx(mem, pad, fy - scale_dpi(6, dpi), nullptr);
    LineTo(mem, cw - pad, fy - scale_dpi(6, dpi));
    SelectObject(mem, op2);
    DeleteObject(fpen);

    int gap = scale_dpi(6, dpi);
    int bw = (cw - pad * 2 - gap * 2) / 3;
    int bh = scale_dpi(32, dpi);
    struct FBtn { int id; const wchar_t* label; };
    FBtn fbtns[3] = {
        { HIT_QR,   L"📷 扫码发送" },
        { HIT_PAIR, L"🔢 配对码/IP" },
        { HIT_MAIN, L"↗ 主窗口" },
    };
    for (int i = 0; i < 3; ++i) {
        RECT rb{ pad + i * (bw + gap), fy, pad + i * (bw + gap) + bw, fy + bh };
        hits_.push_back({ fbtns[i].id, rb });
        bool hov = (hover_id_ == fbtns[i].id);
        HBRUSH bb = CreateSolidBrush(hov ? pal.surface_selected : pal.bg);
        HPEN bp = CreatePen(PS_SOLID, 1, hov ? pal.accent : pal.border);
        HGDIOBJ ob = SelectObject(mem, bb);
        HGDIOBJ op = SelectObject(mem, bp);
        RoundRect(mem, rb.left, rb.top, rb.right, rb.bottom, scale_dpi(7, dpi), scale_dpi(7, dpi));
        SelectObject(mem, ob); SelectObject(mem, op);
        DeleteObject(bb); DeleteObject(bp);

        SelectObject(mem, f_small);
        SetTextColor(mem, hov ? pal.accent : pal.text_primary);
        DrawTextW(mem, fbtns[i].label, -1, &rb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    SelectObject(mem, of0);
    DeleteObject(f_title);
    DeleteObject(f_ui);
    DeleteObject(f_bold);
    DeleteObject(f_small);
    DeleteObject(f_mono);

    BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, obuf);
    DeleteObject(hbuf);
    DeleteDC(mem);
    EndPaint(hwnd_, &ps);
}

} // namespace mtqt::ui
