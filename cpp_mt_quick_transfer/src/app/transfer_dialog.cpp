#include "app/transfer_dialog.h"
#include "app/resource.h"
#include "app/theme.h"
#include "core/ipc.h"
#include "core/qr_codec.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>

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
// Incoming Offer Confirmation Dialog (with Permanent Whitelist)
// ============================================================

constexpr int IDC_OFFER_TRUST_PERM = 401;

struct OfferDlgState {
    const TransferOffer* offer = nullptr;
    std::wstring         save_dir;
    HWND                 chk_trust = nullptr;
    HFONT                font_ui = nullptr;
    HFONT                font_bold = nullptr;
    HFONT                font_sas = nullptr;
    HBRUSH               bg_brush = nullptr;
    bool                 accepted = false;
    bool                 trust_permanently = false;
    bool                 done = false;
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

            st->chk_trust = CreateWindowExW(0, L"BUTTON",
                L"永久信任此设备（加入白名单，以后免确认自动接收）",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                scale_dpi(18, dpi), scale_dpi(240, dpi), scale_dpi(430, dpi), scale_dpi(24, dpi),
                hwnd, reinterpret_cast<HMENU>(IDC_OFFER_TRUST_PERM), nullptr, nullptr);
            SendMessageW(st->chk_trust, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            if (pal.dark) SetWindowTheme(st->chk_trust, L"", L"");

            HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"接收",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                scale_dpi(246, dpi), scale_dpi(276, dpi), scale_dpi(100, dpi), scale_dpi(34, dpi),
                hwnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
            SendMessageW(btn_ok, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_bold), TRUE);

            HWND btn_no = CreateWindowExW(0, L"BUTTON", L"拒绝",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                scale_dpi(354, dpi), scale_dpi(276, dpi), scale_dpi(94, dpi), scale_dpi(34, dpi),
                hwnd, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
            SendMessageW(btn_no, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            if (st) {
                auto pal = get_current_palette();
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, pal.text_primary);
                SetBkColor(hdc, pal.bg);
                return reinterpret_cast<LRESULT>(st->bg_brush);
            }
            break;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK && st) {
                st->trust_permanently = (st->chk_trust && SendMessageW(st->chk_trust, BM_GETCHECK, 0, 0) == BST_CHECKED);
                st->accepted = true;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (LOWORD(wp) == IDCANCEL && st) {
                st->accepted = false;
                st->trust_permanently = false;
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
                RECT r3{ pad, scale_dpi(62, dpi), rc.right - pad, scale_dpi(96, dpi) };
                SetTextColor(hdc, pal.text_primary);
                DrawTextW(hdc, desc.c_str(), static_cast<int>(desc.size()), &r3, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);

                if (!o.is_text && !st->save_dir.empty()) {
                    std::wstring sdir = L"保存目录: " + st->save_dir;
                    RECT rdir{ pad, scale_dpi(98, dpi), rc.right - pad, scale_dpi(118, dpi) };
                    SetTextColor(hdc, pal.text_secondary);
                    DrawTextW(hdc, sdir.c_str(), static_cast<int>(sdir.size()), &rdir, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
                }

                // SAS Card
                RECT card{ pad, scale_dpi(126, dpi), rc.right - pad, scale_dpi(224, dpi) };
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
                auto ips = get_preferred_lan_ipv4_addresses();
                std::string ip_line = ips.empty() ? "127.0.0.1" : ips[0];
                std::wstring info = L"设备名: " + utf8_to_wide(st->device_name) +
                                    L"   端口: " + std::to_wstring(st->port) + L"\n" +
                                    L"局域网地址: " + utf8_to_wide(ip_line) + L":" + std::to_wstring(st->port) + L"\n" +
                                    L"保存目录: " + st->save_dir;
                RECT r2{ scale_dpi(20, dpi), qy + qr_box + scale_dpi(10, dpi),
                         rc.right - scale_dpi(20, dpi), scale_dpi(396, dpi) };
                DrawTextW(hdc, info.c_str(), static_cast<int>(info.size()), &r2, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS);
                SelectObject(hdc, of);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// Settings & Permanent Whitelist Dialog
// ============================================================

constexpr int IDC_SET_DIR_EDIT     = 601;
constexpr int IDC_SET_DIR_BROWSE   = 602;
constexpr int IDC_SET_DIR_OPEN     = 603;
constexpr int IDC_SET_AUTO_RECV    = 604;
constexpr int IDC_SET_TAKEOVER     = 605;
constexpr int IDC_SET_AUTOSTART    = 610;
constexpr int IDC_SET_WL_LIST      = 606;
constexpr int IDC_SET_WL_ADD_PEER  = 607;
constexpr int IDC_SET_WL_DELETE    = 608;
constexpr int IDC_SET_WL_CLEAR     = 609;

struct SettingsDlgState {
    SettingsDialogCallbacks        cb;
    std::wstring                   save_dir;
    std::vector<WhitelistedDevice> whitelist;
    HWND                           edit_dir = nullptr;
    HWND                           chk_auto_recv = nullptr;
    HWND                           chk_takeover = nullptr;
    HWND                           chk_autostart = nullptr;
    HWND                           list_wl = nullptr;
    HWND                           btn_del = nullptr;
    HWND                           btn_clear = nullptr;
    HFONT                          font_ui = nullptr;
    HFONT                          font_bold = nullptr;
    HBRUSH                         bg_brush = nullptr;
    HBRUSH                         edit_brush = nullptr;
    bool                           done = false;
};

bool browse_folder_modern(HWND owner, const std::wstring& initial_dir, std::wstring& out_dir) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) {
        return false;
    }
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"选择接收文件保存目录");
    if (!initial_dir.empty()) {
        IShellItem* init_item = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial_dir.c_str(), nullptr, IID_PPV_ARGS(&init_item))) && init_item) {
            dlg->SetFolder(init_item);
            init_item->Release();
        }
    }
    bool ok = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* res = nullptr;
        if (SUCCEEDED(dlg->GetResult(&res)) && res) {
            PWSTR psz = nullptr;
            if (SUCCEEDED(res->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                out_dir = psz;
                CoTaskMemFree(psz);
                ok = !out_dir.empty();
            }
            res->Release();
        }
    }
    dlg->Release();
    return ok;
}

std::wstring device_type_label(const std::string& dt) {
    if (dt == "phone") return L"手机";
    if (dt == "tablet") return L"平板";
    return L"设备";
}

void reload_settings_whitelist_view(SettingsDlgState* st) {
    if (!st || !st->list_wl) return;
    st->whitelist = load_whitelist();
    ListView_DeleteAllItems(st->list_wl);

    for (size_t i = 0; i < st->whitelist.size(); ++i) {
        const auto& d = st->whitelist[i];
        std::wstring wname = utf8_to_wide(d.name);
        LVITEMW it{};
        it.mask = LVIF_TEXT;
        it.iItem = static_cast<int>(i);
        it.pszText = wname.data();
        int row = ListView_InsertItem(st->list_wl, &it);
        if (row >= 0) {
            std::wstring wtype = device_type_label(d.device_type);
            std::wstring wfp = utf8_to_wide(d.fingerprint.size() > 16 ? (d.fingerprint.substr(0, 16) + "...") : d.fingerprint);
            std::wstring wtime = utf8_to_wide(d.added_at);
            ListView_SetItemText(st->list_wl, row, 1, wtype.data());
            ListView_SetItemText(st->list_wl, row, 2, wfp.data());
            ListView_SetItemText(st->list_wl, row, 3, wtime.data());
        }
    }
    EnableWindow(st->btn_clear, !st->whitelist.empty());
    EnableWindow(st->btn_del, ListView_GetSelectedCount(st->list_wl) > 0);
    if (HWND parent = GetParent(st->list_wl)) InvalidateRect(parent, nullptr, FALSE);
}

void delete_selected_whitelist_rows(HWND hwnd, SettingsDlgState* st) {
    if (!st || !st->list_wl) return;
    std::vector<std::string> fps_to_remove;
    int idx = -1;
    while ((idx = ListView_GetNextItem(st->list_wl, idx, LVNI_SELECTED)) != -1) {
        if (idx >= 0 && static_cast<size_t>(idx) < st->whitelist.size()) {
            fps_to_remove.push_back(st->whitelist[idx].fingerprint);
        }
    }
    if (fps_to_remove.empty()) {
        MessageBoxW(hwnd, L"请先在白名单列表中选中要删除的设备。", L"提示", MB_ICONINFORMATION);
        return;
    }
    for (const auto& fp : fps_to_remove) {
        remove_device_from_whitelist(fp);
    }
    reload_settings_whitelist_view(st);
    if (st->cb.on_whitelist_changed) st->cb.on_whitelist_changed();
}

LRESULT CALLBACK SettingsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<SettingsDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<SettingsDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            int dpi = get_window_dpi(hwnd);
            auto pal = get_current_palette();
            apply_fluent_window_style(hwnd, pal.dark);
            st->font_ui = create_ui_font(9, dpi);
            st->font_bold = create_ui_font(10, dpi, true);
            st->bg_brush = CreateSolidBrush(pal.bg);
            st->edit_brush = CreateSolidBrush(pal.surface);

            int pad = scale_dpi(18, dpi);
            int cw = scale_dpi(564, dpi);

            // Section 1: Save Directory
            st->edit_dir = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", st->save_dir.c_str(),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_READONLY | ES_AUTOHSCROLL,
                pad, scale_dpi(38, dpi), cw - scale_dpi(208, dpi), scale_dpi(28, dpi),
                hwnd, reinterpret_cast<HMENU>(IDC_SET_DIR_EDIT), nullptr, nullptr);
            SendMessageW(st->edit_dir, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            HWND btn_browse = CreateWindowExW(0, L"BUTTON", L"更改目录...",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                pad + cw - scale_dpi(200, dpi), scale_dpi(37, dpi), scale_dpi(96, dpi), scale_dpi(30, dpi),
                hwnd, reinterpret_cast<HMENU>(IDC_SET_DIR_BROWSE), nullptr, nullptr);
            SendMessageW(btn_browse, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            HWND btn_open = CreateWindowExW(0, L"BUTTON", L"打开目录",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                pad + cw - scale_dpi(96, dpi), scale_dpi(37, dpi), scale_dpi(96, dpi), scale_dpi(30, dpi),
                hwnd, reinterpret_cast<HMENU>(IDC_SET_DIR_OPEN), nullptr, nullptr);
            SendMessageW(btn_open, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            // Section 2: Toggles
            st->chk_auto_recv = CreateWindowExW(0, L"BUTTON",
                L"启动时自动开启本机接收（允许手机 MT 管理器随时扫描发现本机）",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                pad, scale_dpi(82, dpi), cw, scale_dpi(24, dpi),
                hwnd, reinterpret_cast<HMENU>(IDC_SET_AUTO_RECV), nullptr, nullptr);
            SendMessageW(st->chk_auto_recv, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            SendMessageW(st->chk_auto_recv, BM_SETCHECK, get_auto_receive_enabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            if (pal.dark) SetWindowTheme(st->chk_auto_recv, L"", L"");

            st->chk_takeover = CreateWindowExW(0, L"BUTTON",
                L"资源管理器右键由程序直接动态接管（弹出实时扫描快传浮窗）",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                pad, scale_dpi(110, dpi), cw, scale_dpi(24, dpi),
                hwnd, reinterpret_cast<HMENU>(IDC_SET_TAKEOVER), nullptr, nullptr);
            SendMessageW(st->chk_takeover, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            SendMessageW(st->chk_takeover, BM_SETCHECK, get_direct_takeover_mode() ? BST_CHECKED : BST_UNCHECKED, 0);
            if (pal.dark) SetWindowTheme(st->chk_takeover, L"", L"");

            st->chk_autostart = CreateWindowExW(0, L"BUTTON",
                L"开机自动启动并静默驻留系统托盘（随时接收与右键快传）",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                pad, scale_dpi(138, dpi), cw, scale_dpi(24, dpi),
                hwnd, reinterpret_cast<HMENU>(IDC_SET_AUTOSTART), nullptr, nullptr);
            SendMessageW(st->chk_autostart, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            SendMessageW(st->chk_autostart, BM_SETCHECK, get_autostart_enabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            if (pal.dark) SetWindowTheme(st->chk_autostart, L"", L"");

            // Section 3: Permanent Whitelist ListView
            st->list_wl = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS,
                pad, scale_dpi(204, dpi), cw, scale_dpi(216, dpi),
                hwnd, reinterpret_cast<HMENU>(IDC_SET_WL_LIST), nullptr, nullptr);
            SendMessageW(st->list_wl, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            ListView_SetExtendedListViewStyle(st->list_wl, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);
            SetWindowTheme(st->list_wl, pal.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
            ListView_SetBkColor(st->list_wl, pal.surface);
            ListView_SetTextBkColor(st->list_wl, pal.surface);
            ListView_SetTextColor(st->list_wl, pal.text_primary);

            struct ColDef { const wchar_t* title; int width; };
            ColDef cols[] = {
                { L"设备名称", 172 },
                { L"类型",     64  },
                { L"设备指纹", 160 },
                { L"加入时间", 148 },
            };
            for (int c = 0; c < 4; ++c) {
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
                col.pszText = const_cast<wchar_t*>(cols[c].title);
                col.cx = scale_dpi(cols[c].width, dpi);
                col.iSubItem = c;
                ListView_InsertColumn(st->list_wl, c, &col);
            }

            int btn_y = scale_dpi(432, dpi);
            int btn_h = scale_dpi(32, dpi);

            HWND btn_add = CreateWindowExW(0, L"BUTTON", L"+ 添加在线设备",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                pad, btn_y, scale_dpi(124, dpi), btn_h,
                hwnd, reinterpret_cast<HMENU>(IDC_SET_WL_ADD_PEER), nullptr, nullptr);
            SendMessageW(btn_add, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            st->btn_del = CreateWindowExW(0, L"BUTTON", L"删除选中",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                pad + scale_dpi(132, dpi), btn_y, scale_dpi(96, dpi), btn_h,
                hwnd, reinterpret_cast<HMENU>(IDC_SET_WL_DELETE), nullptr, nullptr);
            SendMessageW(st->btn_del, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            st->btn_clear = CreateWindowExW(0, L"BUTTON", L"清空全部",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                pad + scale_dpi(236, dpi), btn_y, scale_dpi(96, dpi), btn_h,
                hwnd, reinterpret_cast<HMENU>(IDC_SET_WL_CLEAR), nullptr, nullptr);
            SendMessageW(st->btn_clear, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"完成",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                pad + cw - scale_dpi(96, dpi), btn_y, scale_dpi(96, dpi), btn_h,
                hwnd, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
            SendMessageW(btn_ok, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_bold), TRUE);

            reload_settings_whitelist_view(st);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            if (st) {
                auto pal = get_current_palette();
                HDC hdc = reinterpret_cast<HDC>(wp);
                HWND ctrl = reinterpret_cast<HWND>(lp);
                SetTextColor(hdc, pal.text_primary);
                if (ctrl == st->edit_dir) {
                    SetBkColor(hdc, pal.surface);
                    return reinterpret_cast<LRESULT>(st->edit_brush);
                }
                SetBkColor(hdc, pal.bg);
                return reinterpret_cast<LRESULT>(st->bg_brush);
            }
            break;
        }
        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lp);
            if (st && nm && nm->hwndFrom == st->list_wl) {
                if (nm->code == LVN_ITEMCHANGED) {
                    EnableWindow(st->btn_del, ListView_GetSelectedCount(st->list_wl) > 0);
                } else if (nm->code == LVN_KEYDOWN) {
                    auto* kd = reinterpret_cast<NMLVKEYDOWN*>(lp);
                    if (kd->wVKey == VK_DELETE) {
                        delete_selected_whitelist_rows(hwnd, st);
                    }
                }
            }
            return 0;
        }
        case WM_COMMAND: {
            if (!st) break;
            switch (LOWORD(wp)) {
                case IDC_SET_DIR_BROWSE: {
                    std::wstring chosen;
                    if (browse_folder_modern(hwnd, st->save_dir, chosen)) {
                        st->save_dir = chosen;
                        set_save_dir(chosen);
                        SetWindowTextW(st->edit_dir, chosen.c_str());
                        if (st->cb.on_save_dir_changed) st->cb.on_save_dir_changed(chosen);
                    }
                    return 0;
                }
                case IDC_SET_DIR_OPEN:
                    SHCreateDirectoryExW(nullptr, st->save_dir.c_str(), nullptr);
                    ShellExecuteW(hwnd, L"open", st->save_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    return 0;
                case IDC_SET_AUTO_RECV: {
                    bool en = SendMessageW(st->chk_auto_recv, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    set_auto_receive_enabled(en);
                    if (st->cb.on_auto_receive_changed) st->cb.on_auto_receive_changed(en);
                    return 0;
                }
                case IDC_SET_TAKEOVER: {
                    bool en = SendMessageW(st->chk_takeover, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    set_direct_takeover_mode(en);
                    if (st->cb.on_direct_takeover_changed) st->cb.on_direct_takeover_changed(en);
                    return 0;
                }
                case IDC_SET_AUTOSTART: {
                    bool en = SendMessageW(st->chk_autostart, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    set_autostart_enabled(en);
                    return 0;
                }
                case IDC_SET_WL_ADD_PEER: {
                    std::vector<PeerEndpoint> peers = st->cb.get_online_peers ? st->cb.get_online_peers() : std::vector<PeerEndpoint>{};
                    std::vector<PeerEndpoint> candidates;
                    for (const auto& p : peers) {
                        if (is_valid_fingerprint(p.fingerprint) && !is_device_whitelisted(p.fingerprint)) {
                            candidates.push_back(p);
                        }
                    }
                    if (candidates.empty()) {
                        MessageBoxW(hwnd,
                            L"当前没有可添加的新在线设备。\n\n提示：\n"
                            L"• 可在手机向电脑发送文件时，勾选确认弹窗中的「永久信任此设备」自动加入白名单；\n"
                            L"• 或先扫描发现局域网在线设备后，在此添加或右键设备卡片加入白名单。",
                            L"添加白名单设备", MB_ICONINFORMATION);
                        return 0;
                    }
                    HMENU m = CreatePopupMenu();
                    for (size_t i = 0; i < candidates.size() && i < 20; ++i) {
                        std::wstring lbl = utf8_to_wide(candidates[i].name + "  [" + candidates[i].host + "]");
                        AppendMenuW(m, MF_STRING, 700 + i, lbl.c_str());
                    }
                    RECT br{};
                    GetWindowRect(GetDlgItem(hwnd, IDC_SET_WL_ADD_PEER), &br);
                    int cmd = TrackPopupMenu(m, TPM_LEFTALIGN | TPM_RETURNCMD, br.left, br.bottom + 2, 0, hwnd, nullptr);
                    DestroyMenu(m);
                    if (cmd >= 700 && cmd < 700 + static_cast<int>(candidates.size())) {
                        const auto& c = candidates[cmd - 700];
                        add_device_to_whitelist(c.fingerprint, c.name, c.device_type);
                        reload_settings_whitelist_view(st);
                        if (st->cb.on_whitelist_changed) st->cb.on_whitelist_changed();
                    }
                    return 0;
                }
                case IDC_SET_WL_DELETE:
                    delete_selected_whitelist_rows(hwnd, st);
                    return 0;
                case IDC_SET_WL_CLEAR:
                    if (!st->whitelist.empty()) {
                        int ans = MessageBoxW(hwnd,
                            L"确定要清空全部永久接收白名单设备吗？\n清空后，这些设备再次向本机发送文件时需要重新确认。",
                            L"确认清空", MB_YESNO | MB_ICONWARNING);
                        if (ans == IDYES) {
                            clear_whitelist();
                            reload_settings_whitelist_view(st);
                            if (st->cb.on_whitelist_changed) st->cb.on_whitelist_changed();
                        }
                    }
                    return 0;
                case IDOK:
                case IDCANCEL:
                    DestroyWindow(hwnd);
                    return 0;
            }
            break;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                if (st->font_ui) DeleteObject(st->font_ui);
                if (st->font_bold) DeleteObject(st->font_bold);
                if (st->bg_brush) DeleteObject(st->bg_brush);
                if (st->edit_brush) DeleteObject(st->edit_brush);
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
                int pad = scale_dpi(18, dpi);
                HGDIOBJ of = SelectObject(hdc, st->font_bold);
                SetTextColor(hdc, pal.text_primary);

                RECT r1{ pad, scale_dpi(12, dpi), rc.right - pad, scale_dpi(34, dpi) };
                DrawTextW(hdc, L"接收文件保存目录", -1, &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

                RECT r2{ pad, scale_dpi(176, dpi), rc.right - pad, scale_dpi(200, dpi) };
                std::wstring wl_hdr = L"永久接收白名单（" + std::to_wstring(st->whitelist.size()) +
                                      L" 台设备 — 自动接收，免弹窗确认）";
                DrawTextW(hdc, wl_hdr.c_str(), static_cast<int>(wl_hdr.size()), &r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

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

bool show_incoming_offer_dialog(HWND owner,
                                const TransferOffer& offer,
                                const std::wstring& save_dir,
                                bool* out_trust_permanently) {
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
    st.save_dir = save_dir;
    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"MTQT_OfferConfirmDlg", L"MT 文件快传 - 确认接收",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(480, dpi), scale_dpi(362, dpi),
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
    if (out_trust_permanently) *out_trust_permanently = st.trust_permanently;
    return st.accepted;
}

void show_settings_dialog(HWND owner, const SettingsDialogCallbacks& callbacks) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = SettingsDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"MTQT_SettingsDlg";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
        reg = true;
    }
    SettingsDlgState st;
    st.cb = callbacks;
    st.save_dir = get_save_dir();

    int dpi = get_window_dpi(owner);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"MTQT_SettingsDlg", L"设置与白名单管理 - MT 文件快传",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, scale_dpi(616, dpi), scale_dpi(520, dpi),
        owner, nullptr, GetModuleHandleW(nullptr), &st);
    center_dialog(hwnd, owner);
    if (owner && IsWindow(owner)) EnableWindow(owner, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsWindow(hwnd) && IsDialogMessageW(hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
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
