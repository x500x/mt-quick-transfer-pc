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

    if (!mt_icon_) mt_icon_ = create_app_icon(scale_dpi(18, dpi));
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
    if (mt_icon_) {
        DestroyIcon(mt_icon_);
        mt_icon_ = nullptr;
    }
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

    D2DCanvas cv;
    if (!cv.begin(hdc, cw, ch)) {
        EndPaint(hwnd_, &ps);
        return;
    }

    float r4 = scale_dpi_f(4.0f, dpi);
    float r6 = scale_dpi_f(6.0f, dpi);

    // Outer Windows 11 Explorer card surface
    cv.clear(pal.command_bar);
    cv.fill_round_rect_f(D2D1::RectF(0.0f, 0.0f, (float)cw, (float)ch), 0.0f,
                         CLR_INVALID, 0.0f, drag_active_ ? pal.accent : pal.control_border,
                         drag_active_ ? 2.0f : 1.0f);

    // Header bar with MT icon, live count, OpenMain & Close icons
    int pad = scale_dpi(12, dpi);
    int isz = scale_dpi(18, dpi);
    if (mt_icon_) {
        cv.draw_hicon(mt_icon_, pad, scale_dpi(10, dpi), isz);
    }

    RECT r_hdr{ pad + isz + scale_dpi(8, dpi), scale_dpi(6, dpi), cw - scale_dpi(72, dpi), scale_dpi(32, dpi) };
    std::wstring hdr = L"MT 快传 · 在线 " + std::to_wstring(online_count_);
    cv.draw_text(hdr, r_hdr, scale_dpi_f(12.5f, dpi), pal.text_primary, true);

    RECT r_main{ cw - scale_dpi(66, dpi), scale_dpi(6, dpi), cw - scale_dpi(38, dpi), scale_dpi(30, dpi) };
    RECT r_close{ cw - scale_dpi(34, dpi), scale_dpi(6, dpi), cw - scale_dpi(8, dpi), scale_dpi(30, dpi) };

    if (hover_main_) cv.fill_round_rect(r_main, r4, pal.surface_hover);
    cv.draw_icon(icons::OpenNewWin, r_main, scale_dpi_f(12.0f, dpi), hover_main_ ? pal.accent : pal.text_secondary);

    if (hover_close_) cv.fill_round_rect(r_close, r4, pal.danger);
    cv.draw_icon(icons::Cancel, r_close, scale_dpi_f(11.0f, dpi), hover_close_ ? RGB(255, 255, 255) : pal.text_secondary);

    cv.draw_line(0, (float)scale_dpi(36, dpi), (float)cw, (float)scale_dpi(36, dpi), pal.border, 1.0f);

    // Central Explorer Drop Canvas
    RECT dz{ pad, scale_dpi(44, dpi), cw - pad, ch - scale_dpi(46, dpi) };
    cv.fill_round_rect(dz, r6,
                       drag_active_ ? pal.drop_active : pal.canvas, 1.0f,
                       drag_active_ ? pal.accent : pal.control_border,
                       drag_active_ ? 2.0f : 1.0f, !drag_active_);

    RECT r_ico{ dz.left, dz.top + scale_dpi(12, dpi), dz.right, dz.top + scale_dpi(42, dpi) };
    cv.draw_icon(icons::Upload, r_ico, scale_dpi_f(22.0f, dpi), pal.accent);

    RECT r_dz1{ dz.left + 8, dz.top + scale_dpi(44, dpi), dz.right - 8, dz.top + scale_dpi(66, dpi) };
    cv.draw_text(drag_active_ ? L"松开鼠标，立即发送" : L"拖入文件或文件夹即刻快传",
                 r_dz1, scale_dpi_f(12.5f, dpi), drag_active_ ? pal.accent : pal.text_primary, true, D2DCanvas::Align::Center);

    RECT r_dz2{ dz.left + 8, dz.top + scale_dpi(68, dpi), dz.right - 8, dz.bottom - scale_dpi(8, dpi) };
    cv.draw_text(L"支持多选与文件夹 · 右键切换设备",
                 r_dz2, scale_dpi_f(11.0f, dpi), pal.text_tertiary, false, D2DCanvas::Align::Center);

    // Bottom Explorer Dropdown Selector Pill
    RECT r_target{ pad, ch - scale_dpi(38, dpi), cw - pad, ch - scale_dpi(10, dpi) };
    cv.fill_round_rect(r_target, r4,
                       hover_target_ ? pal.surface_hover : pal.surface, 1.0f,
                       pinned_target_ ? pal.accent : pal.control_border, 1.0f);

    RECT r_ti{ r_target.left + scale_dpi(8, dpi), r_target.top, r_target.left + scale_dpi(24, dpi), r_target.bottom };
    cv.draw_icon(pinned_target_ ? icons::Pin : icons::Share, r_ti, scale_dpi_f(11.5f, dpi),
                 pinned_target_ ? pal.accent : pal.text_secondary);

    RECT r_tc{ r_target.right - scale_dpi(22, dpi), r_target.top, r_target.right - scale_dpi(6, dpi), r_target.bottom };
    cv.draw_icon(icons::ChevronDown, r_tc, scale_dpi_f(9.0f, dpi), pal.text_secondary);

    RECT r_tt{ r_ti.right + scale_dpi(4, dpi), r_target.top, r_tc.left - scale_dpi(4, dpi), r_target.bottom };
    std::wstring wt = (pinned_target_ ? L"默认: " : L"") + utf8_to_wide(target_label_);
    cv.draw_text(wt, r_tt, scale_dpi_f(11.5f, dpi), pinned_target_ ? pal.accent : pal.text_secondary, pinned_target_);

    cv.end_and_blit();
    EndPaint(hwnd_, &ps);
}

} // namespace mtqt::ui
