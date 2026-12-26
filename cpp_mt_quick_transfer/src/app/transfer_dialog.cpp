#include "app/transfer_dialog.h"
#include "app/resource.h"
#include "app/theme.h"
#include "core/qr_codec.h"

#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>

namespace mtqt::ui {

namespace {

void center_dialog(HWND hwnd, HWND owner) {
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
    SetWindowPos(hwnd, nullptr,
                 pr.left + ((pr.right - pr.left) - w) / 2,
                 pr.top + ((pr.bottom - pr.top) - h) / 2,
                 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

void copy_text_to_clipboard(HWND hwnd, const std::wstring& text) {
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        void* p = GlobalLock(hg);
        if (p) {
            memcpy(p, text.c_str(), bytes);
            GlobalUnlock(hg);
            SetClipboardData(CF_UNICODETEXT, hg);
        } else {
            GlobalFree(hg);
        }
    }
    CloseClipboard();
}

// ============================================================
// Send Progress + 6-digit SAS Verification Window
// ============================================================

struct SendDlgState {
    HWND        hwnd = nullptr;
    HWND        btn_cancel = nullptr;
    HFONT       font_ui = nullptr;
    HFONT       font_bold = nullptr;
    HFONT       font_sas = nullptr;
    HBRUSH      bg_brush = nullptr;

    std::atomic<bool> cancel{ false };
    std::mutex  mtx;
    std::string target_label;
    std::string stage_text = "正在连接接收端...";
    std::string sas_code;
    std::string current_item;
    int64_t     bytes_done = 0;
    int64_t     total_bytes = 0;
    std::chrono::steady_clock::time_point start_time = std::chrono::steady_clock::now();
    bool        finished = false;
    SendResult  result;

    bool        done = false;
    std::thread worker;
};

LRESULT CALLBACK SendDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<SendDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<SendDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            st->hwnd = hwnd;

            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();
            apply_fluent_window_style(hwnd, pal.dark);
            st->font_ui = create_ui_font(10, dpi);
            st->font_bold = create_ui_font(11, dpi, true);
            st->font_sas = create_ui_font(22, dpi, true, true);
            st->bg_brush = CreateSolidBrush(pal.bg);

            st->btn_cancel = CreateWindowExW(0, L"BUTTON", L"取消传输",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(344, dpi), scale_dpi(224, dpi), scale_dpi(104, dpi), scale_dpi(32, dpi),
                hwnd, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
            SendMessageW(st->btn_cancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            return 0;
        }
        case WM_APP_SEND_STAGE:
        case WM_APP_SEND_WAITING:
        case WM_APP_SEND_PROGRESS:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_APP_SEND_DONE:
            if (st) {
                InvalidateRect(hwnd, nullptr, FALSE);
                SetWindowTextW(st->btn_cancel, L"关闭");
                if (st->result.ok) {
                    MessageBeep(MB_OK);
                    SetTimer(hwnd, 1, 1400, nullptr); // auto-close cleanly on success
                }
            }
            return 0;
        case WM_TIMER:
            KillTimer(hwnd, 1);
            DestroyWindow(hwnd);
            return 0;
        case WM_COMMAND:
            if (LOWORD(wp) == IDCANCEL && st) {
                if (st->finished) {
                    DestroyWindow(hwnd);
                } else {
                    st->cancel = true;
                    {
                        std::lock_guard<std::mutex> lk(st->mtx);
                        st->stage_text = "正在取消...";
                    }
                    EnableWindow(st->btn_cancel, FALSE);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            break;
        case WM_CLOSE:
            if (st) {
                st->cancel = true;
                if (st->finished) DestroyWindow(hwnd);
            }
            return 0;
        case WM_DESTROY:
            if (st) {
                st->cancel = true;
                if (st->font_ui) DeleteObject(st->font_ui);
                if (st->font_bold) DeleteObject(st->font_bold);
                if (st->font_sas) DeleteObject(st->font_sas);
                if (st->bg_brush) DeleteObject(st->bg_brush);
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
            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();

            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP hbuf = CreateCompatibleBitmap(hdc, cw, ch);
            HGDIOBJ obuf = SelectObject(mem, hbuf);

            HBRUSH bg = CreateSolidBrush(pal.bg);
            FillRect(mem, &rc, bg);
            DeleteObject(bg);

            std::string target, stage, sas, item, err;
            int64_t done_b = 0, total_b = 0;
            bool fin = false, ok = false;
            double elapsed = 0.0;
            if (st) {
                std::lock_guard<std::mutex> lk(st->mtx);
                target = st->target_label;
                stage = st->stage_text;
                sas = st->sas_code;
                item = st->current_item;
                done_b = st->bytes_done;
                total_b = st->total_bytes;
                fin = st->finished;
                ok = st->result.ok;
                err = st->result.error;
                elapsed = fin ? st->result.elapsed_seconds
                              : std::chrono::duration<double>(std::chrono::steady_clock::now() - st->start_time).count();
            }

            SetBkMode(mem, TRANSPARENT);
            int pad = scale_dpi(18, dpi);

            // Title / Target
            HGDIOBJ of = SelectObject(mem, st->font_bold);
            SetTextColor(mem, pal.text_primary);
            RECT rt{ pad, scale_dpi(14, dpi), cw - pad, scale_dpi(38, dpi) };
            std::wstring wt = L"发送到: " + utf8_to_wide(target);
            DrawTextW(mem, wt.c_str(), static_cast<int>(wt.size()), &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            // Stage text
            SelectObject(mem, st->font_ui);
            SetTextColor(mem, fin ? (ok ? pal.success : pal.danger) : pal.text_secondary);
            RECT rs{ pad, scale_dpi(40, dpi), cw - pad, scale_dpi(62, dpi) };
            std::wstring ws = utf8_to_wide(fin ? (ok ? "传输完成！" : ("传输失败: " + err)) : stage);
            DrawTextW(mem, ws.c_str(), static_cast<int>(ws.size()), &rs, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            // SAS Verification Code Card
            RECT card{ pad, scale_dpi(70, dpi), cw - pad, scale_dpi(142, dpi) };
            HBRUSH cb = CreateSolidBrush(pal.surface);
            HPEN cp = CreatePen(PS_SOLID, 1, sas.empty() ? pal.border : pal.accent);
            HGDIOBJ ob2 = SelectObject(mem, cb);
            HGDIOBJ op2 = SelectObject(mem, cp);
            RoundRect(mem, card.left, card.top, card.right, card.bottom, scale_dpi(10, dpi), scale_dpi(10, dpi));
            SelectObject(mem, ob2);
            SelectObject(mem, op2);
            DeleteObject(cb);
            DeleteObject(cp);

            RECT clbl{ card.left + scale_dpi(12, dpi), card.top + scale_dpi(6, dpi),
                       card.right - scale_dpi(12, dpi), card.top + scale_dpi(24, dpi) };
            SetTextColor(mem, pal.text_secondary);
            DrawTextW(mem, L"安全配对验证码 (请在接收端核对并点击接收)", -1, &clbl, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            SelectObject(mem, st->font_sas);
            SetTextColor(mem, sas.empty() ? pal.text_secondary : pal.accent);
            RECT csas{ card.left, card.top + scale_dpi(24, dpi), card.right, card.bottom - scale_dpi(6, dpi) };
            std::wstring wsas = sas.empty() ? L"--- ---" : utf8_to_wide(sas);
            DrawTextW(mem, wsas.c_str(), static_cast<int>(wsas.size()), &csas, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            // Progress Bar
            RECT pb{ pad, scale_dpi(156, dpi), cw - pad, scale_dpi(170, dpi) };
            HBRUSH pbg = CreateSolidBrush(pal.border);
            HPEN ppen = CreatePen(PS_NULL, 0, 0);
            HGDIOBJ ob3 = SelectObject(mem, pbg);
            HGDIOBJ op3 = SelectObject(mem, ppen);
            RoundRect(mem, pb.left, pb.top, pb.right, pb.bottom, scale_dpi(7, dpi), scale_dpi(7, dpi));
            double frac = (total_b > 0) ? std::clamp(static_cast<double>(done_b) / total_b, 0.0, 1.0)
                                        : (fin && ok ? 1.0 : 0.0);
            int fill_w = static_cast<int>((pb.right - pb.left) * frac);
            if (fill_w > 2) {
                HBRUSH pfg = CreateSolidBrush(fin && !ok ? pal.danger : (ok ? pal.success : pal.accent));
                SelectObject(mem, pfg);
                RoundRect(mem, pb.left, pb.top, pb.left + fill_w, pb.bottom, scale_dpi(7, dpi), scale_dpi(7, dpi));
                DeleteObject(pfg);
            }
            SelectObject(mem, ob3);
            SelectObject(mem, op3);
            DeleteObject(pbg);
            DeleteObject(ppen);

            // Progress stats + current file
            SelectObject(mem, st->font_ui);
            SetTextColor(mem, pal.text_secondary);
            char stat_buf[160];
            double speed = (elapsed > 0.05 && done_b > 0) ? (done_b / elapsed) : 0.0;
            snprintf(stat_buf, sizeof(stat_buf), "%s / %s (%.1f%%)  •  %s/s",
                     format_bytes(done_b).c_str(), format_bytes(total_b).c_str(),
                     frac * 100.0, format_bytes(static_cast<int64_t>(speed)).c_str());
            RECT rstat{ pad, scale_dpi(176, dpi), cw - pad, scale_dpi(196, dpi) };
            std::wstring wstat = utf8_to_wide(stat_buf);
            DrawTextW(mem, wstat.c_str(), static_cast<int>(wstat.size()), &rstat, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

            if (!item.empty()) {
                RECT ritem{ pad, scale_dpi(198, dpi), scale_dpi(332, dpi), scale_dpi(220, dpi) };
                std::wstring witem = L"当前: " + utf8_to_wide(item);
                DrawTextW(mem, witem.c_str(), static_cast<int>(witem.size()), &ritem,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
            }

            SelectObject(mem, of);
            BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
            SelectObject(mem, obuf);
            DeleteObject(hbuf);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

SendResult run_send_dialog_impl(HWND owner,
                                const std::string& target_label,
                                std::function<SendResult(WaitingCallback, ProgressCallback, StageCallback, std::atomic<bool>*)> fn) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = SendDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_SendProgressDlg";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }

    SendDlgState st;
    st.target_label = target_label;

    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"MTQT_SendProgressDlg", L"MT 文件快传 - 发送中",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(480, dpi), scale_dpi(304, dpi),
        owner, nullptr, GetModuleHandleW(nullptr), &st);
    center_dialog(hwnd, owner);

    st.worker = std::thread([&st, fn = std::move(fn)]() {
        auto on_wait = [&st](const std::string& code, const std::string&, const PeerEndpoint& ep) {
            {
                std::lock_guard<std::mutex> lk(st.mtx);
                st.sas_code = code;
                if (!ep.name.empty()) st.target_label = ep.name + " (" + ep.host + ":" + std::to_string(ep.port) + ")";
                st.stage_text = "等待接收端确认接收...";
            }
            if (IsWindow(st.hwnd)) PostMessageW(st.hwnd, WM_APP_SEND_WAITING, 0, 0);
        };
        auto on_prog = [&st](int64_t done, int64_t total, const std::string& item) {
            {
                std::lock_guard<std::mutex> lk(st.mtx);
                st.bytes_done = done;
                st.total_bytes = total;
                if (!item.empty()) st.current_item = item;
            }
            if (IsWindow(st.hwnd)) PostMessageW(st.hwnd, WM_APP_SEND_PROGRESS, 0, 0);
        };
        auto on_stage = [&st](const std::string& text) {
            {
                std::lock_guard<std::mutex> lk(st.mtx);
                st.stage_text = text;
            }
            if (IsWindow(st.hwnd)) PostMessageW(st.hwnd, WM_APP_SEND_STAGE, 0, 0);
        };
        SendResult res = fn(on_wait, on_prog, on_stage, &st.cancel);
        {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.result = res;
            if (!res.verification_code.empty()) st.sas_code = res.verification_code;
            if (res.ok) {
                st.bytes_done = res.total_bytes;
                st.total_bytes = res.total_bytes;
            }
            st.finished = true;
        }
        if (IsWindow(st.hwnd)) PostMessageW(st.hwnd, WM_APP_SEND_DONE, 0, 0);
    });

    if (owner && IsWindow(owner)) EnableWindow(owner, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    st.cancel = true;
    if (st.worker.joinable()) st.worker.join();
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    return st.result;
}

// ============================================================
// Incoming Offer Confirmation Dialog
// ============================================================

struct OfferDlgState {
    const TransferOffer* offer = nullptr;
    HFONT  font_ui = nullptr;
    HFONT  font_bold = nullptr;
    HFONT  font_sas = nullptr;
    HBRUSH bg_brush = nullptr;
    bool   accepted = false;
    bool   done = false;
};

LRESULT CALLBACK OfferDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<OfferDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<OfferDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();
            apply_fluent_window_style(hwnd, pal.dark);
            st->font_ui = create_ui_font(10, dpi);
            st->font_bold = create_ui_font(11, dpi, true);
            st->font_sas = create_ui_font(24, dpi, true, true);
            st->bg_brush = CreateSolidBrush(pal.bg);

            HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"接收",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                scale_dpi(246, dpi), scale_dpi(230, dpi), scale_dpi(100, dpi), scale_dpi(34, dpi),
                hwnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
            SendMessageW(btn_ok, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_bold), TRUE);

            HWND btn_no = CreateWindowExW(0, L"BUTTON", L"拒绝",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(354, dpi), scale_dpi(230, dpi), scale_dpi(94, dpi), scale_dpi(34, dpi),
                hwnd, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
            SendMessageW(btn_no, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK && st) {
                st->accepted = true;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (LOWORD(wp) == IDCANCEL && st) {
                st->accepted = false;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            if (st) { st->accepted = false; st->done = true; }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                if (st->font_ui) DeleteObject(st->font_ui);
                if (st->font_bold) DeleteObject(st->font_bold);
                if (st->font_sas) DeleteObject(st->font_sas);
                if (st->bg_brush) DeleteObject(st->bg_brush);
                st->done = true;
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();

            HBRUSH bg = CreateSolidBrush(pal.bg);
            FillRect(hdc, &rc, bg);
            DeleteObject(bg);

            if (st && st->offer) {
                const auto& o = *st->offer;
                SetBkMode(hdc, TRANSPARENT);
                int pad = scale_dpi(18, dpi);

                HGDIOBJ of = SelectObject(hdc, st->font_bold);
                SetTextColor(hdc, pal.text_primary);
                std::wstring hdr = L"收到来自「" + utf8_to_wide(o.sender_name) + L"」的" +
                                   (o.is_text ? L"文本传输请求" : L"文件传输请求");
                RECT r1{ pad, scale_dpi(14, dpi), rc.right - pad, scale_dpi(38, dpi) };
                DrawTextW(hdc, hdr.c_str(), static_cast<int>(hdr.size()), &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                SelectObject(hdc, st->font_ui);
                SetTextColor(hdc, pal.text_secondary);
                std::wstring info = L"来源 IP: " + utf8_to_wide(o.remote_ip) +
                                    L"   •   " + utf8_to_wide(o.is_text
                                        ? ("长度 " + std::to_string(o.text_length) + " 字符")
                                        : ("共 " + std::to_string(o.entry_count) + " 项，总计 " + format_bytes(o.total_bytes)));
                RECT r2{ pad, scale_dpi(40, dpi), rc.right - pad, scale_dpi(60, dpi) };
                DrawTextW(hdc, info.c_str(), static_cast<int>(info.size()), &r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

                std::wstring desc = L"内容: " + utf8_to_wide(o.title);
                RECT r3{ pad, scale_dpi(64, dpi), rc.right - pad, scale_dpi(104, dpi) };
                SetTextColor(hdc, pal.text_primary);
                DrawTextW(hdc, desc.c_str(), static_cast<int>(desc.size()), &r3, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);

                // SAS Card
                RECT card{ pad, scale_dpi(114, dpi), rc.right - pad, scale_dpi(210, dpi) };
                HBRUSH cb = CreateSolidBrush(pal.surface);
                HPEN cp = CreatePen(PS_SOLID, 2, pal.accent);
                HGDIOBJ ob = SelectObject(hdc, cb);
                HGDIOBJ op = SelectObject(hdc, cp);
                RoundRect(hdc, card.left, card.top, card.right, card.bottom, scale_dpi(10, dpi), scale_dpi(10, dpi));
                SelectObject(hdc, ob);
                SelectObject(hdc, op);
                DeleteObject(cb);
                DeleteObject(cp);

                RECT cl{ card.left, card.top + scale_dpi(10, dpi), card.right, card.top + scale_dpi(32, dpi) };
                SetTextColor(hdc, pal.text_secondary);
                DrawTextW(hdc, L"请核对发送端屏幕上的 6 位配对验证码", -1, &cl, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                SelectObject(hdc, st->font_sas);
                SetTextColor(hdc, pal.accent);
                RECT cv{ card.left, card.top + scale_dpi(34, dpi), card.right, card.bottom - scale_dpi(10, dpi) };
                std::wstring wsas = utf8_to_wide(o.verification_code);
                DrawTextW(hdc, wsas.c_str(), static_cast<int>(wsas.size()), &cv, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                SelectObject(hdc, of);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// Receive QR Code Dialog
// ============================================================

struct RecvQrState {
    QrMatrix     qr;
    std::string  payload;
    std::string  device_name;
    uint16_t     port = 0;
    std::string  fingerprint;
    std::wstring save_dir;
    HFONT        font_ui = nullptr;
    HFONT        font_bold = nullptr;
    bool         done = false;
};

LRESULT CALLBACK RecvQrDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<RecvQrState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<RecvQrState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();
            apply_fluent_window_style(hwnd, pal.dark);
            st->font_ui = create_ui_font(9, dpi);
            st->font_bold = create_ui_font(11, dpi, true);

            HWND b1 = CreateWindowExW(0, L"BUTTON", L"复制二维码文本",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(20, dpi), scale_dpi(404, dpi), scale_dpi(124, dpi), scale_dpi(32, dpi),
                hwnd, reinterpret_cast<HMENU>(501), nullptr, nullptr);
            SendMessageW(b1, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            HWND b2 = CreateWindowExW(0, L"BUTTON", L"打开保存目录",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(154, dpi), scale_dpi(404, dpi), scale_dpi(114, dpi), scale_dpi(32, dpi),
                hwnd, reinterpret_cast<HMENU>(502), nullptr, nullptr);
            SendMessageW(b2, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            HWND b3 = CreateWindowExW(0, L"BUTTON", L"关闭",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                scale_dpi(282, dpi), scale_dpi(404, dpi), scale_dpi(84, dpi), scale_dpi(32, dpi),
                hwnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
            SendMessageW(b3, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == 501 && st) {
                copy_text_to_clipboard(hwnd, utf8_to_wide(st->payload));
                MessageBoxW(hwnd, L"已复制 mtquick:1 二维码文本到剪贴板", L"已复制", MB_ICONINFORMATION);
                return 0;
            }
            if (LOWORD(wp) == 502 && st) {
                ShellExecuteW(hwnd, L"open", st->save_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
            if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                if (st->font_ui) DeleteObject(st->font_ui);
                if (st->font_bold) DeleteObject(st->font_bold);
                st->done = true;
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();

            HBRUSH bg = CreateSolidBrush(pal.bg);
            FillRect(hdc, &rc, bg);
            DeleteObject(bg);

            if (st) {
                SetBkMode(hdc, TRANSPARENT);
                HGDIOBJ of = SelectObject(hdc, st->font_bold);
                SetTextColor(hdc, pal.text_primary);
                std::wstring title = L"使用 MT 管理器扫码向本机发送文件";
                RECT r1{ scale_dpi(16, dpi), scale_dpi(12, dpi), rc.right - scale_dpi(16, dpi), scale_dpi(36, dpi) };
                DrawTextW(hdc, title.c_str(), static_cast<int>(title.size()), &r1, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                // Crisp white QR frame
                int qr_box = scale_dpi(264, dpi);
                int qx = (rc.right - qr_box) / 2;
                int qy = scale_dpi(46, dpi);
                RECT qr_card{ qx, qy, qx + qr_box, qy + qr_box };
                HBRUSH wb = CreateSolidBrush(RGB(255, 255, 255));
                FillRect(hdc, &qr_card, wb);
                DeleteObject(wb);

                if (st->qr.size > 0) {
                    int quiet = 4;
                    int total_mod = st->qr.size + quiet * 2;
                    int cell = std::max(2, qr_box / total_mod);
                    int actual = cell * total_mod;
                    int ox = qx + (qr_box - actual) / 2 + quiet * cell;
                    int oy = qy + (qr_box - actual) / 2 + quiet * cell;
                    HBRUSH blk = CreateSolidBrush(RGB(12, 12, 16));
                    for (int y = 0; y < st->qr.size; ++y) {
                        for (int x = 0; x < st->qr.size; ++x) {
                            if (st->qr.at(x, y)) {
                                RECT m{ ox + x * cell, oy + y * cell, ox + (x + 1) * cell, oy + (y + 1) * cell };
                                FillRect(hdc, &m, blk);
                            }
                        }
                    }
                    DeleteObject(blk);
                }

                SelectObject(hdc, st->font_ui);
                SetTextColor(hdc, pal.text_secondary);
                auto ips = get_local_ipv4_addresses();
                std::string ip_line = ips.empty() ? "127.0.0.1" : ips[0];
                std::wstring info = L"设备名: " + utf8_to_wide(st->device_name) +
                                    L"   端口: " + std::to_wstring(st->port) + L"\n" +
                                    L"局域网地址: " + utf8_to_wide(ip_line) + L":" + std::to_wstring(st->port) + L"\n" +
                                    L"指纹: " + utf8_to_wide(st->fingerprint.substr(0, 24)) + L"...";
                RECT r2{ scale_dpi(20, dpi), qy + qr_box + scale_dpi(12, dpi),
                         rc.right - scale_dpi(20, dpi), scale_dpi(394, dpi) };
                DrawTextW(hdc, info.c_str(), static_cast<int>(info.size()), &r2, DT_CENTER | DT_WORDBREAK);
                SelectObject(hdc, of);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

SendResult run_send_files_dialog(HWND owner,
                                 std::shared_ptr<TransferIdentity> identity,
                                 const std::string& device_name,
                                 const std::vector<PeerEndpoint>& endpoints,
                                 const std::vector<std::wstring>& paths) {
    std::string label = endpoints.empty()
        ? "未知设备"
        : (endpoints[0].name + " (" + endpoints[0].host + ":" + std::to_string(endpoints[0].port) + ")");
    return run_send_dialog_impl(owner, label,
        [identity, device_name, endpoints, paths](WaitingCallback on_w, ProgressCallback on_p, StageCallback on_s, std::atomic<bool>* cancel) {
            QuickTransferSender sender(identity, device_name, "unknown");
            return sender.send_files(endpoints, paths, true, on_w, on_p, on_s, cancel);
        });
}

SendResult run_send_text_dialog(HWND owner,
                                std::shared_ptr<TransferIdentity> identity,
                                const std::string& device_name,
                                const std::vector<PeerEndpoint>& endpoints,
                                const std::string& utf8_text,
                                const std::string& syntax) {
    std::string label = endpoints.empty()
        ? "未知设备"
        : (endpoints[0].name + " (" + endpoints[0].host + ":" + std::to_string(endpoints[0].port) + ")");
    return run_send_dialog_impl(owner, label,
        [identity, device_name, endpoints, utf8_text, syntax](WaitingCallback on_w, ProgressCallback on_p, StageCallback on_s, std::atomic<bool>* cancel) {
            QuickTransferSender sender(identity, device_name, "unknown");
            return sender.send_text(endpoints, utf8_text, syntax, on_w, on_p, on_s, cancel);
        });
}

bool show_incoming_offer_dialog(HWND owner, const TransferOffer& offer) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = OfferDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_OfferConfirmDlg";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }
    OfferDlgState st;
    st.offer = &offer;
    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"MTQT_OfferConfirmDlg", L"MT 文件快传 - 确认接收",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(480, dpi), scale_dpi(314, dpi),
        owner, nullptr, GetModuleHandleW(nullptr), &st);
    center_dialog(hwnd, owner);
    MessageBeep(MB_ICONASTERISK);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsWindow(hwnd) && IsDialogMessageW(hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return st.accepted;
}

void show_receive_qr_dialog(HWND owner,
                            const std::string& qr_payload,
                            const std::string& device_name,
                            uint16_t port,
                            const std::string& fingerprint,
                            const std::wstring& save_dir) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = RecvQrDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_RecvQrDlg";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }
    RecvQrState st;
    st.payload = qr_payload;
    st.qr = encode_qr_matrix(qr_payload, 1);
    st.device_name = device_name;
    st.port = port;
    st.fingerprint = fingerprint;
    st.save_dir = save_dir;

    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"MTQT_RecvQrDlg", L"本机接收二维码 - MT 文件快传",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(400, dpi), scale_dpi(486, dpi),
        owner, nullptr, GetModuleHandleW(nullptr), &st);
    center_dialog(hwnd, owner);
    if (owner && IsWindow(owner)) EnableWindow(owner, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
}

} // namespace mtqt::ui
