#include "app/qr_capture.h"
#include "app/theme.h"
#include "core/discovery.h"
#include "core/qr_codec.h"

#include <commdlg.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <uxtheme.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace mtqt::ui {

namespace {

std::wstring get_window_text_w(HWND hwnd) {
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring s(len + 1, L'\0');
    GetWindowTextW(hwnd, s.data(), len + 1);
    s.resize(len);
    return s;
}

void center_window_on_owner(HWND hwnd, HWND owner) {
    RECT wr{};
    GetWindowRect(hwnd, &wr);
    int w = wr.right - wr.left;
    int h = wr.bottom - wr.top;
    RECT pr{};
    if (owner && IsWindow(owner) && IsWindowVisible(owner)) {
        GetWindowRect(owner, &pr);
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &pr, 0);
    }
    int x = pr.left + ((pr.right - pr.left) - w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - h) / 2;
    SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

// ============================================================
// 1. Screen-Snip Overlay Window
// ============================================================

struct SnipState {
    int     vx = 0, vy = 0, vw = 0, vh = 0;
    HBITMAP hbm_screen = nullptr;
    HBITMAP hbm_dim = nullptr;
    bool    dragging = false;
    POINT   p0{};
    POINT   p1{};
    RECT    sel{};
    bool    confirmed = false;
    bool    done = false;
};

LRESULT CALLBACK SnipWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<SnipState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return 0;
        }
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return TRUE;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                if (st) { st->confirmed = false; st->done = true; }
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_RBUTTONDOWN:
            if (st) { st->confirmed = false; st->done = true; }
            DestroyWindow(hwnd);
            return 0;
        case WM_LBUTTONDOWN:
            if (st) {
                st->dragging = true;
                st->p0.x = static_cast<short>(LOWORD(lp));
                st->p0.y = static_cast<short>(HIWORD(lp));
                st->p1 = st->p0;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEMOVE:
            if (st && st->dragging) {
                st->p1.x = static_cast<short>(LOWORD(lp));
                st->p1.y = static_cast<short>(HIWORD(lp));
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (st && st->dragging) {
                ReleaseCapture();
                st->dragging = false;
                st->p1.x = static_cast<short>(LOWORD(lp));
                st->p1.y = static_cast<short>(HIWORD(lp));
                st->sel.left = std::min(st->p0.x, st->p1.x);
                st->sel.top = std::min(st->p0.y, st->p1.y);
                st->sel.right = std::max(st->p0.x, st->p1.x);
                st->sel.bottom = std::max(st->p0.y, st->p1.y);
                st->confirmed = true;
                st->done = true;
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (st && st->hbm_dim && st->hbm_screen) {
                HDC mem = CreateCompatibleDC(hdc);
                HDC buf_dc = CreateCompatibleDC(hdc);
                HBITMAP hbuf = CreateCompatibleBitmap(hdc, st->vw, st->vh);
                HGDIOBJ old_buf = SelectObject(buf_dc, hbuf);

                HGDIOBJ old_m = SelectObject(mem, st->hbm_dim);
                BitBlt(buf_dc, 0, 0, st->vw, st->vh, mem, 0, 0, SRCCOPY);

                if (st->dragging) {
                    RECT r{
                        std::min(st->p0.x, st->p1.x),
                        std::min(st->p0.y, st->p1.y),
                        std::max(st->p0.x, st->p1.x),
                        std::max(st->p0.y, st->p1.y)
                    };
                    if (r.right - r.left > 4 && r.bottom - r.top > 4) {
                        SelectObject(mem, st->hbm_screen);
                        BitBlt(buf_dc, r.left, r.top, r.right - r.left, r.bottom - r.top,
                               mem, r.left, r.top, SRCCOPY);
                        HPEN pen = CreatePen(PS_SOLID, 2, RGB(0, 150, 255));
                        HGDIOBJ op = SelectObject(buf_dc, pen);
                        HGDIOBJ ob = SelectObject(buf_dc, GetStockObject(NULL_BRUSH));
                        Rectangle(buf_dc, r.left, r.top, r.right, r.bottom);
                        SelectObject(buf_dc, ob);
                        SelectObject(buf_dc, op);
                        DeleteObject(pen);
                    }
                }

                // Draw crisp top hint pill on primary monitor
                int dpi = get_window_dpi(hwnd);
                HFONT hf = create_ui_font(11, dpi, true);
                HGDIOBJ of = SelectObject(buf_dc, hf);
                std::wstring hint = L"  拖动框选屏幕上的 MT 快传二维码  |  单击直接扫描全屏  |  右键或 ESC 取消  ";
                SIZE tsz{};
                GetTextExtentPoint32W(buf_dc, hint.c_str(), static_cast<int>(hint.size()), &tsz);
                int px = (GetSystemMetrics(SM_CXSCREEN) - tsz.cx) / 2 - st->vx;
                int py = scale_dpi(28, dpi) - st->vy;
                RECT pill{ px - 14, py - 8, px + tsz.cx + 14, py + tsz.cy + 8 };
                HBRUSH br = CreateSolidBrush(RGB(24, 24, 28));
                HPEN pen = CreatePen(PS_SOLID, 1, RGB(0, 140, 240));
                HGDIOBJ ob2 = SelectObject(buf_dc, br);
                HGDIOBJ op2 = SelectObject(buf_dc, pen);
                RoundRect(buf_dc, pill.left, pill.top, pill.right, pill.bottom, 12, 12);
                SelectObject(buf_dc, ob2);
                SelectObject(buf_dc, op2);
                DeleteObject(br);
                DeleteObject(pen);
                SetBkMode(buf_dc, TRANSPARENT);
                SetTextColor(buf_dc, RGB(248, 248, 252));
                DrawTextW(buf_dc, hint.c_str(), static_cast<int>(hint.size()), &pill,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(buf_dc, of);
                DeleteObject(hf);

                BitBlt(hdc, 0, 0, st->vw, st->vh, buf_dc, 0, 0, SRCCOPY);
                SelectObject(mem, old_m);
                SelectObject(buf_dc, old_buf);
                DeleteObject(hbuf);
                DeleteDC(buf_dc);
                DeleteDC(mem);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DESTROY:
            if (st) st->done = true;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// 2. Live Webcam QR Scanner (Media Foundation)
// ============================================================

struct WebcamState {
    HWND                hwnd = nullptr;
    std::atomic<bool>   stop{ false };
    std::atomic<bool>   found{ false };
    std::string         qr_text;
    std::string         status_msg = "正在打开摄像头...";
    std::mutex          frame_mtx;
    std::vector<uint8_t> frame_bgra;
    int                 frame_w = 0;
    int                 frame_h = 0;
    float               corners[4][2]{};
    bool                has_corners = false;
    std::thread         worker;
    bool                done = false;
};

constexpr UINT WM_WEBCAM_FRAME = WM_APP + 50;
constexpr UINT WM_WEBCAM_FOUND = WM_APP + 51;

void webcam_worker(WebcamState* st) {
    HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool uninit_com = SUCCEEDED(hr_com);
    HRESULT hr_mf = MFStartup(MF_VERSION);
    if (FAILED(hr_mf)) {
        {
            std::lock_guard<std::mutex> lk(st->frame_mtx);
            st->status_msg = "Media Foundation 初始化失败";
        }
        PostMessageW(st->hwnd, WM_WEBCAM_FRAME, 0, 0);
        if (uninit_com) CoUninitialize();
        return;
    }

    IMFAttributes* attrs = nullptr;
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    IMFMediaSource* source = nullptr;
    IMFSourceReader* reader = nullptr;

    HRESULT hr = MFCreateAttributes(&attrs, 1);
    if (SUCCEEDED(hr)) {
        hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    }
    if (SUCCEEDED(hr)) {
        hr = MFEnumDeviceSources(attrs, &devices, &count);
    }
    if (FAILED(hr) || count == 0) {
        {
            std::lock_guard<std::mutex> lk(st->frame_mtx);
            st->status_msg = "未检测到可用摄像头 (可改用「框选屏幕扫码」或「图片扫码」)";
        }
        PostMessageW(st->hwnd, WM_WEBCAM_FRAME, 0, 0);
    } else {
        hr = devices[0]->ActivateObject(IID_PPV_ARGS(&source));
        if (SUCCEEDED(hr) && source) {
            IMFAttributes* rattrs = nullptr;
            MFCreateAttributes(&rattrs, 1);
            if (rattrs) rattrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            hr = MFCreateSourceReaderFromMediaSource(source, rattrs, &reader);
            if (rattrs) rattrs->Release();
        }
        if (SUCCEEDED(hr) && reader) {
            IMFMediaType* mt = nullptr;
            MFCreateMediaType(&mt);
            if (mt) {
                mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt);
                mt->Release();
            }
        }
        if (FAILED(hr) || !reader) {
            std::lock_guard<std::mutex> lk(st->frame_mtx);
            st->status_msg = "摄像头打开失败，可能被其他应用占用";
            PostMessageW(st->hwnd, WM_WEBCAM_FRAME, 0, 0);
        } else {
            IMFMediaType* cur_mt = nullptr;
            UINT32 w = 640, h = 480;
            LONG stride = 0;
            if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur_mt)) && cur_mt) {
                MFGetAttributeSize(cur_mt, MF_MT_FRAME_SIZE, &w, &h);
                UINT32 st_u = 0;
                if (SUCCEEDED(cur_mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &st_u))) {
                    stride = static_cast<LONG>(st_u);
                }
                cur_mt->Release();
            }
            if (stride == 0) stride = static_cast<LONG>(w * 4);
            bool bottom_up = stride < 0;
            LONG abs_stride = std::abs(stride);

            {
                std::lock_guard<std::mutex> lk(st->frame_mtx);
                st->status_msg = "请将 MT 管理器二维码对准摄像头 (自动识别)";
            }

            auto last_decode = std::chrono::steady_clock::now() - std::chrono::milliseconds(500);

            while (!st->stop.load()) {
                DWORD stream_idx = 0, flags = 0;
                LONGLONG ts = 0;
                IMFSample* sample = nullptr;
                hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                        0, &stream_idx, &flags, &ts, &sample);
                if (FAILED(hr)) break;
                if (sample) {
                    IMFMediaBuffer* buf = nullptr;
                    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                        BYTE* data = nullptr;
                        DWORD max_len = 0, cur_len = 0;
                        if (SUCCEEDED(buf->Lock(&data, &max_len, &cur_len)) && data &&
                            abs_stride >= static_cast<LONG>(w * 4) &&
                            cur_len >= static_cast<DWORD>(h) * static_cast<DWORD>(abs_stride)) {
                            std::vector<uint8_t> top_down(static_cast<size_t>(w) * h * 4);
                            for (UINT32 y = 0; y < h; ++y) {
                                UINT32 src_y = bottom_up ? (h - 1 - y) : y;
                                const BYTE* src_row = data + static_cast<size_t>(src_y) * abs_stride;
                                memcpy(top_down.data() + static_cast<size_t>(y) * w * 4, src_row, w * 4);
                            }
                            buf->Unlock();

                            auto now = std::chrono::steady_clock::now();
                            bool try_qr = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_decode).count() >= 110;
                            QrDecodeResult qr;
                            if (try_qr) {
                                last_decode = now;
                                qr = decode_qr_from_bgra(top_down.data(), static_cast<int>(w), static_cast<int>(h), static_cast<int>(w * 4));
                            }

                            {
                                std::lock_guard<std::mutex> lk(st->frame_mtx);
                                st->frame_w = static_cast<int>(w);
                                st->frame_h = static_cast<int>(h);
                                st->frame_bgra = std::move(top_down);
                                if (qr.ok) {
                                    st->qr_text = qr.text;
                                    memcpy(st->corners, qr.corners, sizeof(qr.corners));
                                    st->has_corners = true;
                                    st->status_msg = "识别成功！";
                                    st->found = true;
                                }
                            }
                            PostMessageW(st->hwnd, st->found.load() ? WM_WEBCAM_FOUND : WM_WEBCAM_FRAME, 0, 0);
                            if (st->found.load()) {
                                buf->Release();
                                sample->Release();
                                break;
                            }
                        }
                        buf->Release();
                    }
                    sample->Release();
                } else {
                    Sleep(15);
                }
            }
        }
    }

    if (reader) reader->Release();
    if (source) { source->Shutdown(); source->Release(); }
    if (devices) {
        for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
        CoTaskMemFree(devices);
    }
    if (attrs) attrs->Release();
    MFShutdown();
    if (uninit_com) CoUninitialize();
}

LRESULT CALLBACK WebcamWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<WebcamState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return 0;
        }
        case WM_WEBCAM_FRAME:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_WEBCAM_FOUND:
            InvalidateRect(hwnd, nullptr, FALSE);
            MessageBeep(MB_OK);
            SetTimer(hwnd, 1, 250, nullptr);
            return 0;
        case WM_TIMER:
            KillTimer(hwnd, 1);
            DestroyWindow(hwnd);
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) { DestroyWindow(hwnd); return 0; }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                st->stop = true;
                st->done = true;
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            int cw = rc.right - rc.left;
            int ch = rc.bottom - rc.top;
            auto pal = get_current_palette();
            int dpi = get_window_dpi(hwnd);
            int bar_h = scale_dpi(46, dpi);

            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP hbuf = CreateCompatibleBitmap(hdc, cw, ch);
            HGDIOBJ oldb = SelectObject(mem, hbuf);

            HBRUSH bg = CreateSolidBrush(pal.bg);
            FillRect(mem, &rc, bg);
            DeleteObject(bg);

            std::string status;
            if (st) {
                std::lock_guard<std::mutex> lk(st->frame_mtx);
                status = st->status_msg;
                int vw = cw;
                int vh = ch - bar_h;
                if (!st->frame_bgra.empty() && st->frame_w > 0 && st->frame_h > 0 && vh > 20) {
                    double scale = std::min(static_cast<double>(vw) / st->frame_w, static_cast<double>(vh) / st->frame_h);
                    int dw = static_cast<int>(st->frame_w * scale);
                    int dh = static_cast<int>(st->frame_h * scale);
                    int dx = (vw - dw) / 2;
                    int dy = (vh - dh) / 2;

                    BITMAPINFO bmi{};
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = st->frame_w;
                    bmi.bmiHeader.biHeight = -st->frame_h;
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;

                    SetStretchBltMode(mem, HALFTONE);
                    StretchDIBits(mem, dx, dy, dw, dh, 0, 0, st->frame_w, st->frame_h,
                                  st->frame_bgra.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);

                    // Draw viewfinder reticle
                    int box = static_cast<int>(std::min(dw, dh) * 0.62);
                    int bx0 = dx + (dw - box) / 2;
                    int by0 = dy + (dh - box) / 2;
                    int bx1 = bx0 + box;
                    int by1 = by0 + box;
                    int arm = std::max(18, box / 7);
                    HPEN pen = CreatePen(PS_SOLID, 3, st->has_corners ? RGB(40, 220, 90) : RGB(0, 160, 255));
                    HGDIOBJ op = SelectObject(mem, pen);
                    MoveToEx(mem, bx0, by0 + arm, nullptr); LineTo(mem, bx0, by0); LineTo(mem, bx0 + arm, by0);
                    MoveToEx(mem, bx1 - arm, by0, nullptr); LineTo(mem, bx1, by0); LineTo(mem, bx1, by0 + arm);
                    MoveToEx(mem, bx0, by1 - arm, nullptr); LineTo(mem, bx0, by1); LineTo(mem, bx0 + arm, by1);
                    MoveToEx(mem, bx1 - arm, by1, nullptr); LineTo(mem, bx1, by1); LineTo(mem, bx1, by1 - arm);
                    SelectObject(mem, op);
                    DeleteObject(pen);
                }
            }

            // Bottom status strip
            RECT bar{ 0, ch - bar_h, cw, ch };
            HBRUSH b2 = CreateSolidBrush(pal.surface);
            FillRect(mem, &bar, b2);
            DeleteObject(b2);
            HFONT hf = create_ui_font(10, dpi, true);
            HGDIOBJ of = SelectObject(mem, hf);
            SetBkMode(mem, TRANSPARENT);
            SetTextColor(mem, pal.text_primary);
            std::wstring ws = utf8_to_wide(status);
            DrawTextW(mem, ws.c_str(), static_cast<int>(ws.size()), &bar, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(mem, of);
            DeleteObject(hf);

            BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
            SelectObject(mem, oldb);
            DeleteObject(hbuf);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// Simple Modal Win32 Dialog Runner (without .rc DLGTEMPLATE)
// ============================================================

void run_modal_loop(HWND hwnd, HWND owner, bool& done_flag) {
    if (owner && IsWindow(owner)) EnableWindow(owner, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    MSG msg{};
    while (!done_flag && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsWindow(hwnd) && IsDialogMessageW(hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
}

// ============================================================
// 5. Paste QR Text Dialog
// ============================================================

struct QrTextDlgState {
    HWND        edit = nullptr;
    HFONT       font = nullptr;
    HBRUSH      bg_brush = nullptr;
    HBRUSH      edit_brush = nullptr;
    bool        ok = false;
    bool        done = false;
    std::string text;
};

LRESULT CALLBACK QrTextDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<QrTextDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<QrTextDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();
            apply_fluent_window_style(hwnd, pal.dark);
            st->font = create_ui_font(10, dpi);
            st->bg_brush = CreateSolidBrush(pal.bg);
            st->edit_brush = CreateSolidBrush(pal.surface);
            const wchar_t* ctrl_theme = pal.dark ? L"DarkMode_Explorer" : L"Explorer";

            HWND lbl = CreateWindowExW(0, L"STATIC",
                L"请粘贴 MT 管理器 / Python 接收端二维码文本 (以 mtquick:1 开头):",
                WS_CHILD | WS_VISIBLE,
                scale_dpi(16, dpi), scale_dpi(14, dpi), scale_dpi(428, dpi), scale_dpi(22, dpi),
                hwnd, nullptr, nullptr, nullptr);
            SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);

            st->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL,
                scale_dpi(16, dpi), scale_dpi(42, dpi), scale_dpi(428, dpi), scale_dpi(110, dpi),
                hwnd, reinterpret_cast<HMENU>(101), nullptr, nullptr);
            SendMessageW(st->edit, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);

            HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"解析并连接",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                scale_dpi(256, dpi), scale_dpi(166, dpi), scale_dpi(96, dpi), scale_dpi(32, dpi),
                hwnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
            SendMessageW(btn_ok, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SetWindowTheme(btn_ok, ctrl_theme, nullptr);

            HWND btn_cancel = CreateWindowExW(0, L"BUTTON", L"取消",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(360, dpi), scale_dpi(166, dpi), scale_dpi(84, dpi), scale_dpi(32, dpi),
                hwnd, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
            SendMessageW(btn_cancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SetWindowTheme(btn_cancel, ctrl_theme, nullptr);

            SetFocus(st->edit);
            return 0;
        }
        case WM_CTLCOLOREDIT: {
            auto pal = get_current_palette();
            SetBkColor(reinterpret_cast<HDC>(wp), pal.surface);
            SetTextColor(reinterpret_cast<HDC>(wp), pal.text_primary);
            return reinterpret_cast<LRESULT>(st ? st->edit_brush : GetStockObject(WHITE_BRUSH));
        }
        case WM_CTLCOLORSTATIC: {
            auto pal = get_current_palette();
            SetBkMode(reinterpret_cast<HDC>(wp), TRANSPARENT);
            SetTextColor(reinterpret_cast<HDC>(wp), pal.text_primary);
            return reinterpret_cast<LRESULT>(st ? st->bg_brush : GetStockObject(NULL_BRUSH));
        }
        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            if (st && st->bg_brush) FillRect(reinterpret_cast<HDC>(wp), &rc, st->bg_brush);
            return 1;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK && st) {
                st->text = wide_to_utf8(get_window_text_w(st->edit));
                st->ok = !st->text.empty();
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            } else if (LOWORD(wp) == IDCANCEL && st) {
                st->ok = false;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            if (st) { st->ok = false; st->done = true; }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                if (st->font) DeleteObject(st->font);
                if (st->bg_brush) DeleteObject(st->bg_brush);
                if (st->edit_brush) DeleteObject(st->edit_brush);
                st->done = true;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// 6. Pairing Code / IP:Port Connect Dialog
// ============================================================

struct PairDlgState {
    std::shared_ptr<TransferIdentity> identity;
    std::vector<PeerEndpoint>         peers;
    std::vector<PeerEndpoint>         result;
    HWND        edit_code = nullptr;
    HWND        edit_ip = nullptr;
    HWND        edit_fp = nullptr;
    HWND        lbl_match = nullptr;
    HFONT       font = nullptr;
    HFONT       font_bold = nullptr;
    HBRUSH      bg_brush = nullptr;
    HBRUSH      edit_brush = nullptr;
    bool        ok = false;
    bool        done = false;
};

constexpr int IDC_PAIR_CODE   = 201;
constexpr int IDC_PAIR_IP     = 202;
constexpr int IDC_PAIR_FP     = 203;
constexpr int IDC_PAIR_RESCAN = 204;

void update_pair_match_hint(PairDlgState* st) {
    if (!st || !st->lbl_match) return;
    std::string raw = wide_to_utf8(get_window_text_w(st->edit_code));
    std::string digits = normalize_pairing_code_digits(raw);
    if (digits.empty()) {
        std::wstring msg = L"当前局域网在线设备: " + std::to_wstring(st->peers.size()) +
                           L" 台 (输入 6 位配对码将自动匹配，或直接填写下方 IP:端口)";
        SetWindowTextW(st->lbl_match, msg.c_str());
        return;
    }
    for (const auto& p : st->peers) {
        std::string pcode = p.pairing_code;
        if (pcode.empty() && st->identity && !p.fingerprint.empty()) {
            pcode = compute_verification_code(st->identity->fingerprint(), p.fingerprint);
        }
        if (normalize_pairing_code_digits(pcode) == digits) {
            std::wstring msg = L"✔ 已匹配在线设备: " + utf8_to_wide(p.name) +
                               L" (" + utf8_to_wide(p.host) + L":" + std::to_wstring(p.port) + L")";
            SetWindowTextW(st->lbl_match, msg.c_str());
            return;
        }
    }
    SetWindowTextW(st->lbl_match, L"暂未在缓存设备中匹配到此配对码 (可点击「立即扫描」或填写下方 IP:端口)");
}

LRESULT CALLBACK PairDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PairDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<PairDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();
            apply_fluent_window_style(hwnd, pal.dark);
            st->font = create_ui_font(10, dpi);
            st->font_bold = create_ui_font(11, dpi, true);
            st->bg_brush = CreateSolidBrush(pal.bg);
            st->edit_brush = CreateSolidBrush(pal.surface);
            const wchar_t* ctrl_theme = pal.dark ? L"DarkMode_Explorer" : L"Explorer";

            auto mk_label = [&](const wchar_t* text, int x, int y, int w, int h, bool bold = false) {
                HWND ctl = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE,
                    scale_dpi(x, dpi), scale_dpi(y, dpi), scale_dpi(w, dpi), scale_dpi(h, dpi),
                    hwnd, nullptr, nullptr, nullptr);
                SendMessageW(ctl, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? st->font_bold : st->font), TRUE);
                return ctl;
            };

            mk_label(L"方式一：输入 6 位局域网配对码 (例如 123 456)", 16, 14, 430, 22, true);
            st->edit_code = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                scale_dpi(16, dpi), scale_dpi(40, dpi), scale_dpi(310, dpi), scale_dpi(30, dpi),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PAIR_CODE)), nullptr, nullptr);
            SendMessageW(st->edit_code, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_bold), TRUE);

            HWND btn_scan = CreateWindowExW(0, L"BUTTON", L"立即扫描",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(336, dpi), scale_dpi(40, dpi), scale_dpi(108, dpi), scale_dpi(30, dpi),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PAIR_RESCAN)), nullptr, nullptr);
            SendMessageW(btn_scan, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SetWindowTheme(btn_scan, ctrl_theme, nullptr);

            st->lbl_match = mk_label(L"", 16, 76, 430, 36);

            mk_label(L"方式二：直接输入接收端 IP:端口 (例如 192.168.1.88:45678)", 16, 122, 430, 22, true);
            st->edit_ip = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                scale_dpi(16, dpi), scale_dpi(148, dpi), scale_dpi(428, dpi), scale_dpi(28, dpi),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PAIR_IP)), nullptr, nullptr);
            SendMessageW(st->edit_ip, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);

            mk_label(L"可选：接收端 64 位 SHA-256 证书指纹 (留空则自动探测)", 16, 186, 430, 20);
            st->edit_fp = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                scale_dpi(16, dpi), scale_dpi(210, dpi), scale_dpi(428, dpi), scale_dpi(26, dpi),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PAIR_FP)), nullptr, nullptr);
            SendMessageW(st->edit_fp, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);

            HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"连接并发送",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                scale_dpi(246, dpi), scale_dpi(252, dpi), scale_dpi(104, dpi), scale_dpi(34, dpi),
                hwnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
            SendMessageW(btn_ok, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SetWindowTheme(btn_ok, ctrl_theme, nullptr);

            HWND btn_cancel = CreateWindowExW(0, L"BUTTON", L"取消",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(358, dpi), scale_dpi(252, dpi), scale_dpi(86, dpi), scale_dpi(34, dpi),
                hwnd, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
            SendMessageW(btn_cancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SetWindowTheme(btn_cancel, ctrl_theme, nullptr);

            update_pair_match_hint(st);
            SetFocus(st->edit_code);
            return 0;
        }
        case WM_CTLCOLOREDIT: {
            auto pal = get_current_palette();
            SetBkColor(reinterpret_cast<HDC>(wp), pal.surface);
            SetTextColor(reinterpret_cast<HDC>(wp), pal.text_primary);
            return reinterpret_cast<LRESULT>(st ? st->edit_brush : GetStockObject(WHITE_BRUSH));
        }
        case WM_CTLCOLORSTATIC: {
            auto pal = get_current_palette();
            SetBkMode(reinterpret_cast<HDC>(wp), TRANSPARENT);
            SetTextColor(reinterpret_cast<HDC>(wp), pal.text_primary);
            return reinterpret_cast<LRESULT>(st ? st->bg_brush : GetStockObject(NULL_BRUSH));
        }
        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            if (st && st->bg_brush) FillRect(reinterpret_cast<HDC>(wp), &rc, st->bg_brush);
            return 1;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            int code = HIWORD(wp);
            if (id == IDC_PAIR_CODE && code == EN_CHANGE && st) {
                update_pair_match_hint(st);
                return 0;
            }
            if (id == IDC_PAIR_RESCAN && st) {
                SetWindowTextW(st->lbl_match, L"正在扫描局域网中的 MT 管理器 / Python 接收端...");
                UpdateWindow(hwnd);
                st->peers = scan_lan_peers(st->identity, 1600, {}, true, true);
                update_pair_match_hint(st);
                return 0;
            }
            if (id == IDOK && st) {
                std::string code_str = wide_to_utf8(get_window_text_w(st->edit_code));
                std::string digits = normalize_pairing_code_digits(code_str);
                std::string ip_str = wide_to_utf8(get_window_text_w(st->edit_ip));
                std::string fp_str = wide_to_utf8(get_window_text_w(st->edit_fp));

                // Trim whitespace
                auto trim = [](std::string s) {
                    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
                    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
                    return s;
                };
                ip_str = trim(ip_str);
                fp_str = trim(fp_str);

                if (!digits.empty()) {
                    auto find_match = [&](const std::vector<PeerEndpoint>& list) -> bool {
                        for (const auto& p : list) {
                            std::string pcode = p.pairing_code;
                            if (pcode.empty() && st->identity && !p.fingerprint.empty()) {
                                pcode = compute_verification_code(st->identity->fingerprint(), p.fingerprint);
                            }
                            if (normalize_pairing_code_digits(pcode) == digits) {
                                st->result = { p };
                                return true;
                            }
                        }
                        return false;
                    };
                    if (!find_match(st->peers)) {
                        SetWindowTextW(st->lbl_match, L"正在实时扫描局域网以匹配配对码...");
                        UpdateWindow(hwnd);
                        st->peers = scan_lan_peers(st->identity, 1800, {}, true, true);
                        find_match(st->peers);
                    }
                    if (!st->result.empty()) {
                        st->ok = true;
                        st->done = true;
                        DestroyWindow(hwnd);
                        return 0;
                    }
                    MessageBoxW(hwnd, L"未找到匹配该 6 位配对码的在线接收端。\n请确认接收端已开启文件快传，或直接输入 IP:端口。",
                                L"未匹配到设备", MB_ICONWARNING);
                    return 0;
                }

                if (!ip_str.empty()) {
                    // Check if user pasted a full mtquick:1 payload into the IP field!
                    if (ip_str.rfind("mtquick:", 0) == 0) {
                        std::string err;
                        auto eps = parse_qr_payload(ip_str, &err);
                        if (!eps.empty()) {
                            st->result = std::move(eps);
                            st->ok = true;
                            st->done = true;
                            DestroyWindow(hwnd);
                            return 0;
                        }
                    }
                    size_t colon = ip_str.rfind(':');
                    if (colon == std::string::npos) {
                        MessageBoxW(hwnd, L"请按「IP:端口」格式输入，例如 192.168.1.100:45678", L"格式错误", MB_ICONWARNING);
                        return 0;
                    }
                    std::string host = ip_str.substr(0, colon);
                    int port = std::atoi(ip_str.substr(colon + 1).c_str());
                    if (host.empty() || port <= 0 || port > 65535) {
                        MessageBoxW(hwnd, L"IP 地址或端口号无效 (1~65535)", L"格式错误", MB_ICONWARNING);
                        return 0;
                    }
                    std::string fp_low = fp_str;
                    std::transform(fp_low.begin(), fp_low.end(), fp_low.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (!fp_low.empty() && !is_valid_fingerprint(fp_low)) {
                        MessageBoxW(hwnd, L"证书指纹必须是 64 位十六进制 SHA-256 字符串（或留空）", L"格式错误", MB_ICONWARNING);
                        return 0;
                    }
                    PeerEndpoint ep;
                    ep.host = host;
                    ep.port = static_cast<uint16_t>(port);
                    ep.fingerprint = fp_low;
                    ep.name = host + ":" + std::to_string(port);
                    ep.source = "manual";
                    st->result = { ep };
                    st->ok = true;
                    st->done = true;
                    DestroyWindow(hwnd);
                    return 0;
                }
                MessageBoxW(hwnd, L"请输入 6 位配对码或接收端 IP:端口", L"提示", MB_ICONINFORMATION);
                return 0;
            }
            if (id == IDCANCEL && st) {
                st->ok = false;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            if (st) { st->ok = false; st->done = true; }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                if (st->font) DeleteObject(st->font);
                if (st->font_bold) DeleteObject(st->font_bold);
                if (st->bg_brush) DeleteObject(st->bg_brush);
                if (st->edit_brush) DeleteObject(st->edit_brush);
                st->done = true;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// 7. Send Text Dialog (MTT2)
// ============================================================

struct SendTextDlgState {
    HWND        edit = nullptr;
    HFONT       font = nullptr;
    HBRUSH      bg_brush = nullptr;
    HBRUSH      edit_brush = nullptr;
    bool        ok = false;
    bool        done = false;
    std::string text;
};

LRESULT CALLBACK SendTextDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<SendTextDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<SendTextDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();
            apply_fluent_window_style(hwnd, pal.dark);
            st->font = create_ui_font(10, dpi);
            st->bg_brush = CreateSolidBrush(pal.bg);
            st->edit_brush = CreateSolidBrush(pal.surface);
            const wchar_t* ctrl_theme = pal.dark ? L"DarkMode_Explorer" : L"Explorer";

            HWND lbl = CreateWindowExW(0, L"STATIC", L"输入或粘贴要发送到接收端的文本 (支持自动读取剪贴板):",
                WS_CHILD | WS_VISIBLE,
                scale_dpi(16, dpi), scale_dpi(12, dpi), scale_dpi(440, dpi), scale_dpi(22, dpi),
                hwnd, nullptr, nullptr, nullptr);
            SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);

            st->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL,
                scale_dpi(16, dpi), scale_dpi(40, dpi), scale_dpi(448, dpi), scale_dpi(160, dpi),
                hwnd, reinterpret_cast<HMENU>(301), nullptr, nullptr);
            SendMessageW(st->edit, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);

            // Pre-fill from clipboard if text is available
            if (OpenClipboard(hwnd)) {
                HANDLE h = GetClipboardData(CF_UNICODETEXT);
                if (h) {
                    const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(h));
                    if (ptr && ptr[0]) {
                        SetWindowTextW(st->edit, ptr);
                    }
                    if (ptr) GlobalUnlock(h);
                }
                CloseClipboard();
            }

            HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"发送文本",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                scale_dpi(276, dpi), scale_dpi(212, dpi), scale_dpi(96, dpi), scale_dpi(32, dpi),
                hwnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
            SendMessageW(btn_ok, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SetWindowTheme(btn_ok, ctrl_theme, nullptr);

            HWND btn_cancel = CreateWindowExW(0, L"BUTTON", L"取消",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(380, dpi), scale_dpi(212, dpi), scale_dpi(84, dpi), scale_dpi(32, dpi),
                hwnd, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
            SendMessageW(btn_cancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            SetWindowTheme(btn_cancel, ctrl_theme, nullptr);
            SetFocus(st->edit);
            return 0;
        }
        case WM_CTLCOLOREDIT: {
            auto pal = get_current_palette();
            SetBkColor(reinterpret_cast<HDC>(wp), pal.surface);
            SetTextColor(reinterpret_cast<HDC>(wp), pal.text_primary);
            return reinterpret_cast<LRESULT>(st ? st->edit_brush : GetStockObject(WHITE_BRUSH));
        }
        case WM_CTLCOLORSTATIC: {
            auto pal = get_current_palette();
            SetBkMode(reinterpret_cast<HDC>(wp), TRANSPARENT);
            SetTextColor(reinterpret_cast<HDC>(wp), pal.text_primary);
            return reinterpret_cast<LRESULT>(st ? st->bg_brush : GetStockObject(NULL_BRUSH));
        }
        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            if (st && st->bg_brush) FillRect(reinterpret_cast<HDC>(wp), &rc, st->bg_brush);
            return 1;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK && st) {
                st->text = wide_to_utf8(get_window_text_w(st->edit));
                // Normalize CRLF -> LF for clean Android MT Manager display
                std::string norm;
                norm.reserve(st->text.size());
                for (size_t i = 0; i < st->text.size(); ++i) {
                    if (st->text[i] == '\r' && i + 1 < st->text.size() && st->text[i + 1] == '\n') continue;
                    norm.push_back(st->text[i]);
                }
                st->text = std::move(norm);
                st->ok = !st->text.empty();
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (LOWORD(wp) == IDCANCEL && st) {
                st->ok = false;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            if (st) { st->ok = false; st->done = true; }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                if (st->font) DeleteObject(st->font);
                if (st->bg_brush) DeleteObject(st->bg_brush);
                if (st->edit_brush) DeleteObject(st->edit_brush);
                st->done = true;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

// ============================================================
// Public Capture / Dialog Functions
// ============================================================

bool capture_qr_from_screen(HWND owner, std::string& out_qr_text, std::string* err) {
    // Briefly hide owner window if visible so user can snip QR codes behind it
    bool was_visible = owner && IsWindowVisible(owner);
    if (was_visible) {
        ShowWindow(owner, SW_HIDE);
        Sleep(160);
    }

    SnipState st;
    st.vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    st.vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    st.vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    st.vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    HDC scr = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(scr);
    st.hbm_screen = CreateCompatibleBitmap(scr, st.vw, st.vh);
    HGDIOBJ old = SelectObject(mem, st.hbm_screen);
    BitBlt(mem, 0, 0, st.vw, st.vh, scr, st.vx, st.vy, SRCCOPY | CAPTUREBLT);

    // Create dimmed copy for overlay background
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = st.vw;
    bmi.bmiHeader.biHeight = -st.vh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dim_bits = nullptr;
    st.hbm_dim = CreateDIBSection(scr, &bmi, DIB_RGB_COLORS, &dim_bits, nullptr, 0);
    if (st.hbm_dim && dim_bits) {
        GetDIBits(scr, st.hbm_screen, 0, st.vh, dim_bits, &bmi, DIB_RGB_COLORS);
        uint8_t* p = static_cast<uint8_t*>(dim_bits);
        size_t total = static_cast<size_t>(st.vw) * st.vh * 4;
        for (size_t i = 0; i < total; i += 4) {
            p[i + 0] = static_cast<uint8_t>(p[i + 0] * 140 / 255);
            p[i + 1] = static_cast<uint8_t>(p[i + 1] * 140 / 255);
            p[i + 2] = static_cast<uint8_t>(p[i + 2] * 140 / 255);
        }
    }
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, scr);

    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = SnipWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_ScreenSnipOverlay";
        wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
        RegisterClassExW(&wc);
        reg = true;
    }

    HWND overlay = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        L"MTQT_ScreenSnipOverlay", L"", WS_POPUP | WS_VISIBLE,
        st.vx, st.vy, st.vw, st.vh, nullptr, nullptr, GetModuleHandleW(nullptr), &st);

    SetForegroundWindow(overlay);
    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (was_visible) ShowWindow(owner, SW_SHOW);

    bool ok = false;
    if (st.confirmed && st.hbm_screen) {
        RECT r = st.sel;
        int rw = r.right - r.left;
        int rh = r.bottom - r.top;
        if (rw < 16 || rh < 16) {
            // Single click -> scan full screen
            r = { 0, 0, st.vw, st.vh };
            rw = st.vw;
            rh = st.vh;
        }
        HDC sdc = GetDC(nullptr);
        HDC src_dc = CreateCompatibleDC(sdc);
        HDC dst_dc = CreateCompatibleDC(sdc);
        HBITMAP cropped = CreateCompatibleBitmap(sdc, rw, rh);
        HGDIOBJ o1 = SelectObject(src_dc, st.hbm_screen);
        HGDIOBJ o2 = SelectObject(dst_dc, cropped);
        BitBlt(dst_dc, 0, 0, rw, rh, src_dc, r.left, r.top, SRCCOPY);
        SelectObject(src_dc, o1);
        SelectObject(dst_dc, o2);
        DeleteDC(src_dc);
        DeleteDC(dst_dc);
        ReleaseDC(nullptr, sdc);

        auto res = decode_qr_from_hbitmap(cropped);
        DeleteObject(cropped);
        if (res.ok) {
            out_qr_text = res.text;
            ok = true;
        } else if (err) {
            *err = "未在选定区域内识别到二维码，请确保二维码清晰完整";
        }
    }

    if (st.hbm_screen) DeleteObject(st.hbm_screen);
    if (st.hbm_dim) DeleteObject(st.hbm_dim);
    return ok;
}

bool capture_qr_from_webcam(HWND owner, std::string& out_qr_text, std::string* err) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = WebcamWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_WebcamScanner";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }

    WebcamState st;
    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"MTQT_WebcamScanner", L"摄像头扫码 - MT 文件快传",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(660, dpi), scale_dpi(540, dpi),
        owner, nullptr, GetModuleHandleW(nullptr), &st);
    st.hwnd = hwnd;
    apply_fluent_window_style(hwnd, is_system_dark_mode());
    center_window_on_owner(hwnd, owner);

    st.worker = std::thread(webcam_worker, &st);
    run_modal_loop(hwnd, owner, st.done);
    st.stop = true;
    if (st.worker.joinable()) st.worker.join();

    if (st.found.load() && !st.qr_text.empty()) {
        out_qr_text = st.qr_text;
        return true;
    }
    if (err && st.status_msg.find("失败") != std::string::npos) {
        *err = st.status_msg;
    }
    return false;
}

bool capture_qr_from_clipboard(HWND owner, std::string& out_qr_text, std::string* err) {
    if (!OpenClipboard(owner)) {
        if (err) *err = "无法打开剪贴板";
        return false;
    }
    bool ok = false;
    if (IsClipboardFormatAvailable(CF_BITMAP)) {
        HBITMAP hbm = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
        if (hbm) {
            auto res = decode_qr_from_hbitmap(hbm);
            if (res.ok) {
                out_qr_text = res.text;
                ok = true;
            }
        }
    }
    if (!ok && IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
            if (p) {
                std::string txt = wide_to_utf8(p);
                GlobalUnlock(h);
                if (txt.find("mtquick:1") != std::string::npos) {
                    out_qr_text = txt;
                    ok = true;
                }
            }
        }
    }
    CloseClipboard();
    if (!ok && err) {
        *err = "剪贴板中未检测到二维码图片或 mtquick:1 文本";
    }
    return ok;
}

bool capture_qr_from_image_file(HWND owner, std::string& out_qr_text, std::string* err) {
    wchar_t file_buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"图片文件 (*.png;*.jpg;*.jpeg;*.bmp;*.webp)\0*.png;*.jpg;*.jpeg;*.bmp;*.webp\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"选择包含 MT 快传二维码的图片";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;

    auto res = decode_qr_from_file(file_buf, err);
    if (res.ok) {
        out_qr_text = res.text;
        return true;
    }
    if (err && err->empty()) *err = "图片中未识别到有效二维码";
    return false;
}

bool prompt_qr_text_dialog(HWND owner, std::string& out_qr_text) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = QrTextDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_QrTextDlg";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }
    QrTextDlgState st;
    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"MTQT_QrTextDlg", L"粘贴二维码文本",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(476, dpi), scale_dpi(248, dpi),
        owner, nullptr, GetModuleHandleW(nullptr), &st);
    center_window_on_owner(hwnd, owner);
    run_modal_loop(hwnd, owner, st.done);
    if (st.ok) {
        out_qr_text = st.text;
        return true;
    }
    return false;
}

bool prompt_pairing_or_ip_dialog(HWND owner,
                                 const std::shared_ptr<TransferIdentity>& identity,
                                 std::vector<PeerEndpoint> known_peers,
                                 std::vector<PeerEndpoint>& out_endpoints) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = PairDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_PairIpDlg";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }
    PairDlgState st;
    st.identity = identity;
    st.peers = std::move(known_peers);
    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"MTQT_PairIpDlg", L"输入配对码或 IP 连接",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(476, dpi), scale_dpi(340, dpi),
        owner, nullptr, GetModuleHandleW(nullptr), &st);
    center_window_on_owner(hwnd, owner);
    run_modal_loop(hwnd, owner, st.done);
    if (st.ok && !st.result.empty()) {
        out_endpoints = std::move(st.result);
        return true;
    }
    return false;
}

bool prompt_send_text_dialog(HWND owner, std::string& out_utf8_text, std::string& out_syntax) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = SendTextDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_SendTextDlg";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }
    SendTextDlgState st;
    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"MTQT_SendTextDlg", L"发送文本 (MTT2)",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(496, dpi), scale_dpi(294, dpi),
        owner, nullptr, GetModuleHandleW(nullptr), &st);
    center_window_on_owner(hwnd, owner);
    run_modal_loop(hwnd, owner, st.done);
    if (st.ok) {
        out_utf8_text = std::move(st.text);
        out_syntax = "Text";
        return true;
    }
    return false;
}

} // namespace mtqt::ui
