#include "app/drop_window.h"
#include "app/theme.h"

#include <ole2.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>

namespace mtqt::ui {

namespace {

std::vector<std::wstring> extract_hdrop_paths(HDROP hdrop) {
    std::vector<std::wstring> paths;
    if (!hdrop) return paths;
    UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
    paths.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
        if (len > 0) {
            std::wstring s(len + 1, L'\0');
            DragQueryFileW(hdrop, i, s.data(), len + 1);
            s.resize(len);
            paths.push_back(std::move(s));
        }
    }
    return paths;
}

} // namespace

// COM IDropTarget for smooth Explorer drag-over highlight & multi-file/folder drop
class FloatingDropWindow::DropTargetImpl : public IDropTarget {
public:
    explicit DropTargetImpl(FloatingDropWindow* owner) : owner_(owner) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD, POINTL, DWORD* pdwEffect) override {
        FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        can_accept_ = pDataObj && (pDataObj->QueryGetData(&fmt) == S_OK);
        if (pdwEffect) *pdwEffect = can_accept_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        if (owner_ && can_accept_) owner_->set_drag_over(true);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* pdwEffect) override {
        if (pdwEffect) *pdwEffect = can_accept_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        can_accept_ = false;
        if (owner_) owner_->set_drag_over(false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD, POINTL, DWORD* pdwEffect) override {
        if (owner_) owner_->set_drag_over(false);
        if (!can_accept_ || !pDataObj) {
            if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM stg{};
        if (SUCCEEDED(pDataObj->GetData(&fmt, &stg))) {
            HDROP hdrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
            std::vector<std::wstring> paths;
            if (hdrop) {
                paths = extract_hdrop_paths(hdrop);
                GlobalUnlock(stg.hGlobal);
            }
            ReleaseStgMedium(&stg);
            if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
            if (owner_ && !paths.empty()) {
                owner_->handle_dropped_paths(std::move(paths));
            }
        }
        return S_OK;
    }

    void detach() { owner_ = nullptr; }

private:
    std::atomic<ULONG>  ref_{ 1 };
    FloatingDropWindow* owner_ = nullptr;
    bool                can_accept_ = false;
};

FloatingDropWindow::~FloatingDropWindow() {
    destroy();
}

bool FloatingDropWindow::create(HWND owner) {
    if (hwnd_ && IsWindow(hwnd_)) return true;

    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = &FloatingDropWindow::wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_FloatingDropWindow";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }

    int dpi = get_window_dpi(owner);
    int w = scale_dpi(288, dpi);
    int h = scale_dpi(196, dpi);

    // Position neatly near bottom-right of work area
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int x = wa.right - w - scale_dpi(24, dpi);
    int y = wa.bottom - h - scale_dpi(24, dpi);

    hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_ACCEPTFILES,
        L"MTQT_FloatingDropWindow",
        L"MT 悬浮拖放快传",
        WS_POPUP,
        x, y, w, h,
        nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (!hwnd_) return false;

    apply_fluent_window_style(hwnd_, is_system_dark_mode(), true);

    drop_target_ = new DropTargetImpl(this);
    if (FAILED(RegisterDragDrop(hwnd_, drop_target_))) {
        drop_target_->Release();
        drop_target_ = nullptr;
        DragAcceptFiles(hwnd_, TRUE);
    }
    return true;
}

void FloatingDropWindow::destroy() {
    if (hwnd_ && IsWindow(hwnd_)) {
        if (drop_target_) {
            RevokeDragDrop(hwnd_);
            drop_target_->detach();
            drop_target_->Release();
            drop_target_ = nullptr;
        }
        DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
}

void FloatingDropWindow::show(bool visible) {
    if (!hwnd_ || !IsWindow(hwnd_)) {
        if (!visible) return;
        create();
    }
    ShowWindow(hwnd_, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (visible) {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool FloatingDropWindow::is_visible() const {
    return hwnd_ && IsWindow(hwnd_) && IsWindowVisible(hwnd_);
}

void FloatingDropWindow::set_target_label(const std::string& label, bool has_pinned_target) {
    target_label_ = label.empty() ? "拖放时自动选择接收端" : label;
    pinned_target_ = has_pinned_target;
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void FloatingDropWindow::set_online_count(size_t count) {
    online_count_ = count;
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void FloatingDropWindow::refresh_theme() {
    if (hwnd_ && IsWindow(hwnd_)) {
        apply_fluent_window_style(hwnd_, is_system_dark_mode(), true);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void FloatingDropWindow::set_drag_over(bool active) {
    if (drag_active_ != active) {
        drag_active_ = active;
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void FloatingDropWindow::handle_dropped_paths(std::vector<std::wstring> paths) {
    if (paths.empty()) return;
    if (on_drop_) on_drop_(paths, hwnd_);
}

LRESULT CALLBACK FloatingDropWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    FloatingDropWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<FloatingDropWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<FloatingDropWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handle_msg(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT FloatingDropWindow::handle_msg(UINT msg, WPARAM wp, LPARAM lp) {
    int dpi = get_window_dpi(hwnd_);
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;

    RECT r_close{ cw - scale_dpi(34, dpi), scale_dpi(6, dpi), cw - scale_dpi(8, dpi), scale_dpi(30, dpi) };
    RECT r_main{ cw - scale_dpi(66, dpi), scale_dpi(6, dpi), cw - scale_dpi(38, dpi), scale_dpi(30, dpi) };
    RECT r_target{ scale_dpi(12, dpi), ch - scale_dpi(38, dpi), cw - scale_dpi(12, dpi), ch - scale_dpi(10, dpi) };

    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paint();
            return 0;
        case WM_DROPFILES: {
            HDROP hdrop = reinterpret_cast<HDROP>(wp);
            auto paths = extract_hdrop_paths(hdrop);
            DragFinish(hdrop);
            handle_dropped_paths(std::move(paths));
            return 0;
        }
        case WM_MOUSEMOVE: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            bool hc = PtInRect(&r_close, pt) != FALSE;
            bool hm = PtInRect(&r_main, pt) != FALSE;
            bool ht = PtInRect(&r_target, pt) != FALSE;
            if (hc != hover_close_ || hm != hover_main_ || ht != hover_target_) {
                hover_close_ = hc;
                hover_main_ = hm;
                hover_target_ = ht;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            hover_close_ = hover_main_ = hover_target_ = false;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (PtInRect(&r_close, pt)) {
                show(false);
                return 0;
            }
            if (PtInRect(&r_main, pt)) {
                if (on_open_main_) on_open_main_();
                return 0;
            }
            if (PtInRect(&r_target, pt)) {
                POINT spt = pt;
                ClientToScreen(hwnd_, &spt);
                if (on_pick_target_) on_pick_target_(hwnd_, spt);
                return 0;
            }
            // Drag anywhere else to move the floating drop window
            ReleaseCapture();
            SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return 0;
        }
        case WM_RBUTTONUP: {
            POINT spt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd_, &spt);
            if (on_pick_target_) on_pick_target_(hwnd_, spt);
            return 0;
        }
        case WM_LBUTTONDBLCLK:
            if (on_open_main_) on_open_main_();
            return 0;
        case WM_SETTINGCHANGE:
            refresh_theme();
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

void FloatingDropWindow::paint() {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd_, &ps);
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    int dpi = get_window_dpi(hwnd_);
    auto pal = get_current_palette();

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP hbuf = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ obuf = SelectObject(mem, hbuf);

    // Outer card surface
    HBRUSH bg = CreateSolidBrush(pal.bg);
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    HPEN border_pen = CreatePen(PS_SOLID, drag_active_ ? 2 : 1, drag_active_ ? pal.accent : pal.border);
    HGDIOBJ op0 = SelectObject(mem, border_pen);
    HGDIOBJ ob0 = SelectObject(mem, GetStockObject(NULL_BRUSH));
    Rectangle(mem, 0, 0, cw, ch);
    SelectObject(mem, ob0);
    SelectObject(mem, op0);
    DeleteObject(border_pen);

    SetBkMode(mem, TRANSPARENT);
    HFONT f_title = create_ui_font(9, dpi, true);
    HFONT f_body  = create_ui_font(10, dpi, true);
    HFONT f_small = create_ui_font(8, dpi, false);

    // Title bar
    HGDIOBJ of = SelectObject(mem, f_title);
    SetTextColor(mem, pal.text_primary);
    RECT r_hdr{ scale_dpi(12, dpi), scale_dpi(6, dpi), cw - scale_dpi(72, dpi), scale_dpi(30, dpi) };
    std::wstring hdr = L"MT 悬浮快传  •  在线 " + std::to_wstring(online_count_);
    DrawTextW(mem, hdr.c_str(), static_cast<int>(hdr.size()), &r_hdr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // Header mini buttons (Main window & Hide)
    RECT r_main{ cw - scale_dpi(66, dpi), scale_dpi(6, dpi), cw - scale_dpi(38, dpi), scale_dpi(30, dpi) };
    RECT r_close{ cw - scale_dpi(34, dpi), scale_dpi(6, dpi), cw - scale_dpi(8, dpi), scale_dpi(30, dpi) };
    if (hover_main_) {
        HBRUSH hb = CreateSolidBrush(pal.surface_hover);
        FillRect(mem, &r_main, hb);
        DeleteObject(hb);
    }
    SetTextColor(mem, pal.text_secondary);
    DrawTextW(mem, L"↗", -1, &r_main, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    if (hover_close_) {
        HBRUSH hb = CreateSolidBrush(pal.danger);
        FillRect(mem, &r_close, hb);
        DeleteObject(hb);
        SetTextColor(mem, RGB(255, 255, 255));
    } else {
        SetTextColor(mem, pal.text_secondary);
    }
    DrawTextW(mem, L"×", -1, &r_close, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // Central Drop Zone
    RECT dz{ scale_dpi(12, dpi), scale_dpi(36, dpi), cw - scale_dpi(12, dpi), ch - scale_dpi(46, dpi) };
    HBRUSH dzb = CreateSolidBrush(drag_active_ ? pal.drop_active : pal.drop_bg);
    HPEN dzp = CreatePen(drag_active_ ? PS_SOLID : PS_DASH, drag_active_ ? 2 : 1,
                         drag_active_ ? pal.accent : pal.border_accent);
    HGDIOBJ ob1 = SelectObject(mem, dzb);
    HGDIOBJ op1 = SelectObject(mem, dzp);
    RoundRect(mem, dz.left, dz.top, dz.right, dz.bottom, scale_dpi(12, dpi), scale_dpi(12, dpi));
    SelectObject(mem, ob1);
    SelectObject(mem, op1);
    DeleteObject(dzb);
    DeleteObject(dzp);

    SelectObject(mem, f_body);
    SetTextColor(mem, drag_active_ ? pal.accent : pal.text_primary);
    RECT r_dz1{ dz.left + 8, dz.top + scale_dpi(22, dpi), dz.right - 8, dz.top + scale_dpi(54, dpi) };
    DrawTextW(mem, drag_active_ ? L"松开鼠标，立即快传！" : L"拖入文件 / 文件夹即刻发送",
              -1, &r_dz1, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(mem, f_small);
    SetTextColor(mem, pal.text_secondary);
    RECT r_dz2{ dz.left + 8, dz.top + scale_dpi(56, dpi), dz.right - 8, dz.bottom - scale_dpi(10, dpi) };
    DrawTextW(mem, L"支持多文件与多级目录  •  右键切换设备",
              -1, &r_dz2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // Bottom target pill
    RECT r_target{ scale_dpi(12, dpi), ch - scale_dpi(38, dpi), cw - scale_dpi(12, dpi), ch - scale_dpi(10, dpi) };
    HBRUSH tb = CreateSolidBrush(hover_target_ ? pal.surface_selected : pal.surface);
    HPEN tp = CreatePen(PS_SOLID, 1, pinned_target_ ? pal.accent : pal.border);
    HGDIOBJ ob2 = SelectObject(mem, tb);
    HGDIOBJ op2 = SelectObject(mem, tp);
    RoundRect(mem, r_target.left, r_target.top, r_target.right, r_target.bottom, scale_dpi(8, dpi), scale_dpi(8, dpi));
    SelectObject(mem, ob2);
    SelectObject(mem, op2);
    DeleteObject(tb);
    DeleteObject(tp);

    SelectObject(mem, f_small);
    SetTextColor(mem, pinned_target_ ? pal.accent : pal.text_secondary);
    std::wstring wt = (pinned_target_ ? L"📌 目标: " : L"🎯 ") + utf8_to_wide(target_label_) + L"  ▾";
    RECT r_tt = r_target;
    r_tt.left += scale_dpi(10, dpi);
    r_tt.right -= scale_dpi(10, dpi);
    DrawTextW(mem, wt.c_str(), static_cast<int>(wt.size()), &r_tt,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    SelectObject(mem, of);
    DeleteObject(f_title);
    DeleteObject(f_body);
    DeleteObject(f_small);

    BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, obuf);
    DeleteObject(hbuf);
    DeleteDC(mem);
    EndPaint(hwnd_, &ps);
}

} // namespace mtqt::ui
