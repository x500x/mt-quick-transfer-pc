#include "app/receive_ui.h"
#include "app/theme.h"
#include "core/protocol.h"

#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <vector>

namespace mtqt::ui {

namespace {

std::wstring to_abs_path(const std::wstring& p) {
    if (p.empty()) return {};
    DWORD need = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (need == 0) return p;
    std::wstring buf(need, L'\0');
    DWORD got = GetFullPathNameW(p.c_str(), need, buf.data(), nullptr);
    if (got == 0 || got >= need) return p;
    buf.resize(got);
    return buf;
}

void copy_wide_to_clipboard(HWND hwnd, const std::wstring& text) {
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

std::wstring get_control_text_w(HWND ctrl) {
    if (!ctrl || !IsWindow(ctrl)) return {};
    int len = GetWindowTextLengthW(ctrl);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len) + 1, L'\0');
    int got = GetWindowTextW(ctrl, out.data(), len + 1);
    if (got < 0) got = 0;
    out.resize(static_cast<size_t>(got));
    return out;
}

// Convert UTF-8 received text to CRLF wide string suitable for Win32 EDIT control,
// replacing any embedded NUL characters so SetWindowTextW never truncates early.
std::wstring normalize_to_crlf_wide(const std::string& utf8) {
    std::wstring w = utf8_to_wide(utf8);
    std::wstring out;
    out.reserve(w.size() + w.size() / 16 + 8);
    for (size_t i = 0; i < w.size(); ++i) {
        wchar_t c = w[i];
        if (c == L'\0') {
            out.push_back(L' ');
        } else if (c == L'\r') {
            out.push_back(L'\r');
            out.push_back(L'\n');
            if (i + 1 < w.size() && w[i + 1] == L'\n') ++i;
        } else if (c == L'\n') {
            out.push_back(L'\r');
            out.push_back(L'\n');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

void count_chars_and_lines(const std::wstring& crlf_text, size_t& out_chars, size_t& out_lines) {
    if (crlf_text.empty()) {
        out_chars = 0;
        out_lines = 0;
        return;
    }
    size_t chars = 0;
    size_t lines = 1;
    for (size_t i = 0; i < crlf_text.size(); ++i) {
        if (crlf_text[i] == L'\r' && i + 1 < crlf_text.size() && crlf_text[i + 1] == L'\n') {
            ++chars; // count CRLF as one logical newline char
            ++lines;
            ++i;
        } else {
            ++chars;
            if (crlf_text[i] == L'\n') ++lines;
        }
    }
    out_chars = chars;
    out_lines = lines;
}

bool is_directory_path(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

std::wstring format_timestamp_for_filename() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32]{};
    swprintf_s(buf, L"%04u%02u%02u_%02u%02u%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

// ============================================================
// Modeless Resizable Received Text Editor Window
// ============================================================

constexpr int IDC_RTXT_EDIT      = 701;
constexpr int IDC_RTXT_COPY      = 702;
constexpr int IDC_RTXT_SAVE      = 703;
constexpr int IDC_RTXT_REVEAL    = 704;
constexpr int IDC_RTXT_CLOSE     = 705;

constexpr UINT_PTR TIMER_RTXT_STATUS_RESET = 710;
constexpr UINT_PTR SUBCLASS_RTXT_EDIT      = 711;

std::vector<HWND> g_open_text_windows;
int               g_text_cascade_idx = 0;

struct ReceivedTextState {
    HWND         hwnd = nullptr;
    HWND         edit = nullptr;
    HWND         btn_copy = nullptr;
    HWND         btn_save = nullptr;
    HWND         btn_reveal = nullptr;
    HWND         btn_close = nullptr;
    HFONT        font_ui = nullptr;
    HFONT        font_bold = nullptr;
    HFONT        font_edit = nullptr;
    HBRUSH       bg_brush = nullptr;
    HBRUSH       edit_brush = nullptr;

    std::string  sender_name;
    std::string  syntax;
    std::wstring save_dir;
    std::wstring time_str;
    std::wstring last_saved_file;
    std::wstring status_msg;
    bool         status_highlight = false;
    size_t       char_count = 0;
    size_t       line_count = 0;
    RECT         edit_frame_rect{};
};

LRESULT CALLBACK RecvTextEditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                          UINT_PTR uid, DWORD_PTR) {
    if (msg == WM_KEYDOWN) {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (ctrl && (wp == 'A' || wp == 'a')) {
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
        if (ctrl && (wp == 'S' || wp == 's')) {
            if (HWND parent = GetParent(hwnd)) {
                PostMessageW(parent, WM_COMMAND, MAKEWPARAM(IDC_RTXT_SAVE, BN_CLICKED), 0);
            }
            return 0;
        }
    } else if (msg == WM_CHAR) {
        if (wp == 1 || wp == 19) { // Suppress Ctrl+A / Ctrl+S bell
            return 0;
        }
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, RecvTextEditSubclassProc, uid);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void layout_received_text_window(HWND hwnd, ReceivedTextState* st) {
    if (!st || !IsWindow(hwnd)) return;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    int dpi = get_window_dpi(hwnd);

    int hdr_h  = scale_dpi(54, dpi);
    int foot_h = scale_dpi(54, dpi);
    int pad    = scale_dpi(14, dpi);

    st->edit_frame_rect = {
        pad,
        hdr_h + scale_dpi(10, dpi),
        std::max<int>(pad + 80, cw - pad),
        std::max<int>(hdr_h + 80, ch - foot_h - scale_dpi(10, dpi))
    };

    int inset = scale_dpi(3, dpi);
    if (st->edit && IsWindow(st->edit)) {
        MoveWindow(st->edit,
                   st->edit_frame_rect.left + inset,
                   st->edit_frame_rect.top + inset,
                   std::max<int>(40, (st->edit_frame_rect.right - st->edit_frame_rect.left) - inset * 2),
                   std::max<int>(40, (st->edit_frame_rect.bottom - st->edit_frame_rect.top) - inset * 2),
                   TRUE);
    }

    int bh   = scale_dpi(32, dpi);
    int by   = ch - foot_h + (foot_h - bh) / 2;
    int gap  = scale_dpi(8, dpi);
    int w_close  = scale_dpi(76, dpi);
    int w_save   = scale_dpi(108, dpi);
    int w_copy   = scale_dpi(96, dpi);
    int w_reveal = scale_dpi(92, dpi);

    int rx = cw - pad;
    if (st->btn_close && IsWindow(st->btn_close)) {
        rx -= w_close;
        MoveWindow(st->btn_close, rx, by, w_close, bh, TRUE);
        rx -= gap;
    }
    if (st->btn_save && IsWindow(st->btn_save)) {
        rx -= w_save;
        MoveWindow(st->btn_save, rx, by, w_save, bh, TRUE);
        rx -= gap;
    }
    if (st->btn_copy && IsWindow(st->btn_copy)) {
        rx -= w_copy;
        MoveWindow(st->btn_copy, rx, by, w_copy, bh, TRUE);
        rx -= gap;
    }
    if (st->btn_reveal && IsWindow(st->btn_reveal)) {
        rx -= w_reveal;
        MoveWindow(st->btn_reveal, rx, by, w_reveal, bh, TRUE);
        ShowWindow(st->btn_reveal, st->last_saved_file.empty() ? SW_HIDE : SW_SHOW);
    }
}

void apply_received_text_theme(HWND hwnd, ReceivedTextState* st) {
    if (!st || !IsWindow(hwnd)) return;
    auto pal = get_current_palette();
    apply_fluent_window_style(hwnd, pal.dark, false, pal.command_bar);
    if (st->bg_brush) DeleteObject(st->bg_brush);
    if (st->edit_brush) DeleteObject(st->edit_brush);
    st->bg_brush = CreateSolidBrush(pal.bg);
    st->edit_brush = CreateSolidBrush(pal.surface);

    const wchar_t* ctrl_theme = pal.dark ? L"DarkMode_Explorer" : L"Explorer";
    if (st->edit)       SetWindowTheme(st->edit, ctrl_theme, nullptr);
    if (st->btn_copy)   SetWindowTheme(st->btn_copy, ctrl_theme, nullptr);
    if (st->btn_save)   SetWindowTheme(st->btn_save, ctrl_theme, nullptr);
    if (st->btn_reveal) SetWindowTheme(st->btn_reveal, ctrl_theme, nullptr);
    if (st->btn_close)  SetWindowTheme(st->btn_close, ctrl_theme, nullptr);
    InvalidateRect(hwnd, nullptr, TRUE);
}

void save_received_text_to_file(HWND hwnd, ReceivedTextState* st) {
    if (!st || !st->edit) return;
    SHCreateDirectoryExW(nullptr, st->save_dir.c_str(), nullptr);

    std::wstring default_name = L"MT文本_" + format_timestamp_for_filename() + L".txt";
    wchar_t file_buf[MAX_PATH]{};
    wcsncpy_s(file_buf, default_name.c_str(), _TRUNCATE);

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"文本文件 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = st->save_dir.empty() ? nullptr : st->save_dir.c_str();
    ofn.lpstrDefExt = L"txt";
    ofn.lpstrTitle = L"保存接收的文本";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;

    if (!GetSaveFileNameW(&ofn)) return;

    std::wstring wtext = get_control_text_w(st->edit);
    std::string utf8 = wide_to_utf8(wtext);

    HANDLE hf = CreateFileW(file_buf, GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        MessageBoxW(hwnd, L"无法写入目标文件，请检查路径权限。", L"保存失败", MB_ICONERROR);
        return;
    }
    DWORD written = 0;
    BOOL ok = TRUE;
    if (!utf8.empty()) {
        ok = WriteFile(hf, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
    CloseHandle(hf);
    if (!ok || written != utf8.size()) {
        MessageBoxW(hwnd, L"保存文件时写入不完整。", L"保存失败", MB_ICONERROR);
        return;
    }

    st->last_saved_file = file_buf;
    st->status_msg = L"已保存: " + get_path_basename(st->last_saved_file);
    st->status_highlight = true;
    KillTimer(hwnd, TIMER_RTXT_STATUS_RESET);
    layout_received_text_window(hwnd, st);
    InvalidateRect(hwnd, nullptr, FALSE);
}

LRESULT CALLBACK RecvTextWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<ReceivedTextState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<ReceivedTextState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            if (st) st->hwnd = hwnd;
            break;
        }
        case WM_CREATE: {
            if (!st) return -1;
            int dpi = get_window_dpi(hwnd);
            st->font_ui   = create_ui_font(9, dpi);
            st->font_bold = create_ui_font(9, dpi, true);
            st->font_edit = create_ui_font(10, dpi);

            st->edit = CreateWindowExW(
                0, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL |
                ES_WANTRETURN | WS_VSCROLL | ES_NOHIDESEL,
                0, 0, 100, 100,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_RTXT_EDIT)), nullptr, nullptr);
            SendMessageW(st->edit, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_edit), TRUE);
            SendMessageW(st->edit, EM_SETLIMITTEXT, 0, 0); // Unlock full multiline text limit
            SendMessageW(st->edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                         MAKELPARAM(scale_dpi(8, dpi), scale_dpi(8, dpi)));
            SetWindowSubclass(st->edit, RecvTextEditSubclassProc, SUBCLASS_RTXT_EDIT, 0);

            st->btn_reveal = CreateWindowExW(
                0, L"BUTTON", L"打开位置",
                WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 90, 32,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_RTXT_REVEAL)), nullptr, nullptr);
            SendMessageW(st->btn_reveal, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            st->btn_copy = CreateWindowExW(
                0, L"BUTTON", L"复制全部",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                0, 0, 96, 32,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_RTXT_COPY)), nullptr, nullptr);
            SendMessageW(st->btn_copy, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_bold), TRUE);

            st->btn_save = CreateWindowExW(
                0, L"BUTTON", L"保存为文件...",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 108, 32,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_RTXT_SAVE)), nullptr, nullptr);
            SendMessageW(st->btn_save, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            st->btn_close = CreateWindowExW(
                0, L"BUTTON", L"关闭",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 76, 32,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_RTXT_CLOSE)), nullptr, nullptr);
            SendMessageW(st->btn_close, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);

            apply_received_text_theme(hwnd, st);
            layout_received_text_window(hwnd, st);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
            int dpi = get_window_dpi(hwnd);
            mm->ptMinTrackSize.x = scale_dpi(440, dpi);
            mm->ptMinTrackSize.y = scale_dpi(300, dpi);
            return 0;
        }
        case WM_SIZE:
            layout_received_text_window(hwnd, st);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_CTLCOLOREDIT: {
            if (st) {
                auto pal = get_current_palette();
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, pal.text_primary);
                SetBkColor(hdc, pal.surface);
                return reinterpret_cast<LRESULT>(st->edit_brush);
            }
            break;
        }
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
        case WM_TIMER:
            if (wp == TIMER_RTXT_STATUS_RESET && st) {
                KillTimer(hwnd, TIMER_RTXT_STATUS_RESET);
                st->status_msg.clear();
                st->status_highlight = false;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            break;
        case WM_COMMAND: {
            if (!st) break;
            int id = LOWORD(wp);
            int code = HIWORD(wp);
            if (id == IDC_RTXT_EDIT && code == EN_CHANGE) {
                std::wstring cur = get_control_text_w(st->edit);
                count_chars_and_lines(cur, st->char_count, st->line_count);
                RECT hdr{ 0, 0, 4096, scale_dpi(54, get_window_dpi(hwnd)) };
                InvalidateRect(hwnd, &hdr, FALSE);
                return 0;
            }
            if (id == IDC_RTXT_COPY) {
                std::wstring cur = get_control_text_w(st->edit);
                if (cur.empty()) {
                    st->status_msg = L"当前没有可复制的文本";
                    st->status_highlight = false;
                } else {
                    copy_wide_to_clipboard(hwnd, cur);
                    st->status_msg = L"已复制全部内容到剪贴板";
                    st->status_highlight = true;
                }
                SetTimer(hwnd, TIMER_RTXT_STATUS_RESET, 3000, nullptr);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (id == IDC_RTXT_SAVE) {
                save_received_text_to_file(hwnd, st);
                return 0;
            }
            if (id == IDC_RTXT_REVEAL) {
                if (!st->last_saved_file.empty()) {
                    reveal_paths_in_explorer({ st->last_saved_file }, st->save_dir);
                }
                return 0;
            }
            if (id == IDC_RTXT_CLOSE || id == IDCANCEL) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }
        case WM_SETTINGCHANGE:
            apply_received_text_theme(hwnd, st);
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY: {
            KillTimer(hwnd, TIMER_RTXT_STATUS_RESET);
            g_open_text_windows.erase(
                std::remove(g_open_text_windows.begin(), g_open_text_windows.end(), hwnd),
                g_open_text_windows.end());
            if (st) {
                if (st->font_ui)   { DeleteObject(st->font_ui);   st->font_ui = nullptr; }
                if (st->font_bold) { DeleteObject(st->font_bold); st->font_bold = nullptr; }
                if (st->font_edit) { DeleteObject(st->font_edit); st->font_edit = nullptr; }
                if (st->bg_brush)  { DeleteObject(st->bg_brush);  st->bg_brush = nullptr; }
                if (st->edit_brush){ DeleteObject(st->edit_brush);st->edit_brush = nullptr; }
            }
            return 0;
        }
        case WM_NCDESTROY:
            if (st) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                delete st;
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

            D2DCanvas cv;
            if (!cv.begin(hdc, cw, ch)) {
                EndPaint(hwnd, &ps);
                return 0;
            }

            int hdr_h  = scale_dpi(54, dpi);
            int foot_h = scale_dpi(54, dpi);
            int pad    = scale_dpi(14, dpi);
            float r6   = scale_dpi_f(6.0f, dpi);

            cv.clear(pal.bg);

            // 1. Header bar
            RECT hdr_rect{ 0, 0, cw, hdr_h };
            cv.fill_rect(hdr_rect, pal.command_bar);
            cv.draw_line(0, (float)hdr_h - 1, (float)cw, (float)hdr_h - 1, pal.border, 1.0f);

            if (st) {
                int isz = scale_dpi(32, dpi);
                RECT ri{ pad, (hdr_h - isz) / 2, pad + isz, (hdr_h - isz) / 2 + isz };
                cv.fill_round_rect(ri, r6, pal.drop_bg, 1.0f, pal.border, 1.0f);
                cv.draw_icon(icons::Edit, ri, scale_dpi_f(15.0f, dpi), pal.accent);

                int tx = ri.right + scale_dpi(10, dpi);
                std::wstring title = L"来自 " + utf8_to_wide(st->sender_name) + L" 的文本";
                RECT rt{ tx, scale_dpi(7, dpi), cw - pad, scale_dpi(29, dpi) };
                cv.draw_text(title, rt, scale_dpi_f(13.5f, dpi), pal.text_primary, true);

                std::wstring meta = std::to_wstring(st->char_count) + L" 字符 · " +
                                    std::to_wstring(st->line_count) + L" 行";
                if (!st->syntax.empty() && st->syntax != "Text" && st->syntax != "text") {
                    meta += L" · " + utf8_to_wide(st->syntax);
                }
                if (!st->time_str.empty()) {
                    meta += L" · " + st->time_str;
                }
                RECT rm{ tx, scale_dpi(29, dpi), cw - pad, hdr_h - scale_dpi(5, dpi) };
                cv.draw_text(meta, rm, scale_dpi_f(11.5f, dpi), pal.text_secondary);

                // 2. Rounded Fluent frame around the EDIT control
                cv.fill_round_rect(st->edit_frame_rect, r6, pal.surface, 1.0f, pal.control_border, 1.0f);

                // 3. Bottom action bar hairline & status hint
                int fy = ch - foot_h;
                cv.draw_line(0, (float)fy, (float)cw, (float)fy, pal.border, 1.0f);

                int right_limit = cw - pad - scale_dpi(76 + 108 + 96 + 24, dpi);
                if (!st->last_saved_file.empty()) right_limit -= scale_dpi(92 + 8, dpi);
                if (right_limit > pad + scale_dpi(60, dpi)) {
                    std::wstring hint = st->status_msg.empty()
                        ? L"可直接编辑 · Ctrl+A 全选 · Ctrl+S 保存"
                        : st->status_msg;
                    RECT rs{ pad, fy, right_limit, ch };
                    cv.draw_text(hint, rs, scale_dpi_f(11.5f, dpi),
                                 st->status_highlight ? pal.success : pal.text_tertiary,
                                 st->status_highlight);
                }
            }

            cv.end_and_blit();
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// Non-Blocking Fluent Desktop Toast for Received Files
// ============================================================

constexpr int TOAST_HIT_BODY   = 1;
constexpr int TOAST_HIT_CLOSE  = 2;
constexpr int TOAST_HIT_REVEAL = 3;
constexpr int TOAST_HIT_OPEN   = 4;

constexpr UINT_PTR TIMER_TOAST_TICK = 801;
constexpr int      TOAST_TICK_MS    = 50;

} // namespace

struct ReceiveToastManager::ToastState {
    ReceiveToastManager* mgr = nullptr;
    HWND                 hwnd = nullptr;
    HICON                mt_icon = nullptr;
    FileToastInfo        info;

    int                  total_ms = 10000;
    int                  remain_ms = 10000;
    bool                 hovered = false;
    int                  hover_hit = 0;

    RECT                 r_close{};
    RECT                 r_reveal{};
    RECT                 r_open{};
    bool                 single_is_file = false;
    bool                 single_is_dir = false;
    std::wstring         primary_label;
    std::wstring         secondary_label;
};

// ============================================================
// Public Utility Helpers
// ============================================================

std::wstring format_local_time_hms() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16]{};
    swprintf_s(buf, L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::wstring get_path_basename(const std::wstring& path) {
    if (path.empty()) return {};
    size_t end = path.size();
    while (end > 1 && (path[end - 1] == L'\\' || path[end - 1] == L'/')) --end;
    size_t pos = path.find_last_of(L"\\/", end - 1);
    return (pos == std::wstring::npos) ? path.substr(0, end) : path.substr(pos + 1, end - pos - 1);
}

std::wstring get_parent_dir_of(const std::wstring& path) {
    if (path.empty()) return {};
    std::wstring p = to_abs_path(path);
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    if (pos == 2 && p.size() >= 3 && p[1] == L':') return p.substr(0, 3); // Drive root e.g. C:\ .
    if (pos == 0) return p.substr(0, 1);
    return p.substr(0, pos);
}

bool reveal_paths_in_explorer(const std::vector<std::wstring>& paths,
                              const std::wstring& fallback_dir) {
    AllowSetForegroundWindow(ASFW_ANY);

    std::vector<std::wstring> existing;
    existing.reserve(paths.size());
    for (const auto& raw_p : paths) {
        if (raw_p.empty()) continue;
        std::wstring abs_p = to_abs_path(raw_p);
        if (GetFileAttributesW(abs_p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            existing.push_back(std::move(abs_p));
        }
    }

    if (!existing.empty()) {
        std::wstring parent = get_parent_dir_of(existing[0]);
        if (!parent.empty()) {
            PIDLIST_ABSOLUTE folder_pidl = nullptr;
            if (SUCCEEDED(SHParseDisplayName(parent.c_str(), nullptr, &folder_pidl, 0, nullptr)) && folder_pidl) {
                std::vector<PIDLIST_ABSOLUTE> full_pidls;
                std::vector<PCUITEMID_CHILD>  child_pidls;
                full_pidls.reserve(existing.size());
                child_pidls.reserve(existing.size());

                std::wstring parent_lower = parent;
                for (auto& ch : parent_lower) ch = static_cast<wchar_t>(std::towlower(ch));

                for (const auto& p : existing) {
                    std::wstring pp = get_parent_dir_of(p);
                    for (auto& ch : pp) ch = static_cast<wchar_t>(std::towlower(ch));
                    if (pp != parent_lower) continue;

                    PIDLIST_ABSOLUTE full = nullptr;
                    if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &full, 0, nullptr)) && full) {
                        PCUITEMID_CHILD child = ILFindLastID(full);
                        if (child) {
                            full_pidls.push_back(full);
                            child_pidls.push_back(child);
                        } else {
                            CoTaskMemFree(full);
                        }
                    }
                }

                HRESULT hr = E_FAIL;
                if (!child_pidls.empty()) {
                    hr = SHOpenFolderAndSelectItems(
                        folder_pidl,
                        static_cast<UINT>(child_pidls.size()),
                        child_pidls.data(),
                        0);
                }

                for (auto* fp : full_pidls) CoTaskMemFree(fp);
                CoTaskMemFree(folder_pidl);

                if (SUCCEEDED(hr)) return true;
            }
        }

        // Fallback: explorer.exe /select,"path"
        std::wstring arg = L"/select,\"" + existing[0] + L"\"";
        HINSTANCE hi = ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(hi) > 32) return true;
    }

    if (!fallback_dir.empty()) {
        std::wstring abs_dir = to_abs_path(fallback_dir);
        SHCreateDirectoryExW(nullptr, abs_dir.c_str(), nullptr);
        HINSTANCE hi = ShellExecuteW(nullptr, L"open", abs_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(hi) > 32;
    }
    return false;
}

bool open_path_default(const std::wstring& path) {
    if (path.empty()) return false;
    AllowSetForegroundWindow(ASFW_ANY);
    std::wstring abs_p = to_abs_path(path);
    HINSTANCE hi = ShellExecuteW(nullptr, L"open", abs_p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(hi) > 32;
}

// ============================================================
// Public Received Text Editor Window API
// ============================================================

HWND show_received_text_window(const ReceivedTextPayload& payload) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = RecvTextWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hIcon = create_app_icon(32);
        wc.hIconSm = create_app_icon(16);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"MTQT_ReceivedTextWnd";
        RegisterClassExW(&wc);
        reg = true;
    }

    auto* st = new ReceivedTextState();
    st->sender_name = payload.sender_name.empty() ? "未知设备" : payload.sender_name;
    st->syntax = payload.syntax;
    st->save_dir = payload.save_dir;
    st->time_str = payload.time_str.empty() ? format_local_time_hms() : payload.time_str;

    std::wstring crlf = normalize_to_crlf_wide(payload.text_utf8);
    count_chars_and_lines(crlf, st->char_count, st->line_count);

    int dpi = get_window_dpi(nullptr);
    int w = scale_dpi(600, dpi);
    int h = scale_dpi(460, dpi);

    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int step = scale_dpi(28, dpi);
    int off = (g_text_cascade_idx++ % 6) * step;
    int x = wa.left + ((wa.right - wa.left) - w) / 2 + off;
    int y = wa.top + ((wa.bottom - wa.top) - h) / 2 + off;
    if (x + w > wa.right - 12) x = wa.left + 24;
    if (y + h > wa.bottom - 12) y = wa.top + 24;

    std::wstring title = L"来自 " + utf8_to_wide(st->sender_name) + L" 的文本";
    if (!st->syntax.empty() && st->syntax != "Text" && st->syntax != "text") {
        title += L" [" + utf8_to_wide(st->syntax) + L"]";
    }
    title += L" - MT 文件快传";

    HWND hwnd = CreateWindowExW(
        0,
        L"MTQT_ReceivedTextWnd",
        title.c_str(),
        WS_OVERLAPPEDWINDOW,
        x, y, w, h,
        nullptr, nullptr, GetModuleHandleW(nullptr), st);
    if (!hwnd) {
        delete st;
        return nullptr;
    }

    g_open_text_windows.push_back(hwnd);

    if (st->edit && IsWindow(st->edit)) {
        SetWindowTextW(st->edit, crlf.c_str());
        SendMessageW(st->edit, EM_SETSEL, 0, 0);
        SendMessageW(st->edit, EM_SCROLLCARET, 0, 0);
    }

    // Bring visibly to front without locking permanently topmost
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    if (st->edit && IsWindow(st->edit)) SetFocus(st->edit);

    if (GetForegroundWindow() != hwnd) {
        FLASHWINFO fi{ sizeof(fi), hwnd, FLASHW_ALL | FLASHW_TIMERNOFG, 3, 0 };
        FlashWindowEx(&fi);
    }
    MessageBeep(MB_ICONASTERISK);
    return hwnd;
}

void close_all_received_text_windows() {
    auto copy = g_open_text_windows;
    for (HWND h : copy) {
        if (h && IsWindow(h)) DestroyWindow(h);
    }
    g_open_text_windows.clear();
}

void refresh_received_text_windows_theme() {
    for (HWND h : g_open_text_windows) {
        if (h && IsWindow(h)) {
            SendMessageW(h, WM_SETTINGCHANGE, 0, 0);
        }
    }
}

// ============================================================
// ReceiveToastManager Implementation
// ============================================================

ReceiveToastManager::~ReceiveToastManager() {
    close_all();
}

void ReceiveToastManager::close_all() {
    closing_all_ = true;
    auto copy = toasts_;
    toasts_.clear();
    for (HWND h : copy) {
        if (h && IsWindow(h)) DestroyWindow(h);
    }
    closing_all_ = false;
}

void ReceiveToastManager::refresh_theme() {
    for (HWND h : toasts_) {
        if (h && IsWindow(h)) {
            apply_fluent_window_style(h, is_system_dark_mode(), true);
            InvalidateRect(h, nullptr, FALSE);
        }
    }
}

void ReceiveToastManager::on_toast_destroyed(HWND hwnd) {
    if (closing_all_) return;
    toasts_.erase(std::remove(toasts_.begin(), toasts_.end(), hwnd), toasts_.end());
    relayout_toasts();
}

void ReceiveToastManager::relayout_toasts() {
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int dpi = get_window_dpi(nullptr);
    int margin = scale_dpi(16, dpi);
    int gap    = scale_dpi(10, dpi);

    int cur_bottom = wa.bottom - margin;
    // Stack newest at bottom, older upward
    for (auto it = toasts_.rbegin(); it != toasts_.rend(); ++it) {
        HWND h = *it;
        if (!h || !IsWindow(h)) continue;
        RECT wr{};
        GetWindowRect(h, &wr);
        int w = wr.right - wr.left;
        int hh = wr.bottom - wr.top;
        int x = wa.right - margin - w;
        int y = cur_bottom - hh;
        if (y < wa.top + margin) y = wa.top + margin;
        SetWindowPos(h, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        cur_bottom = y - gap;
    }
}

void ReceiveToastManager::show_file_toast(const FileToastInfo& info) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
        wc.lpfnWndProc = &ReceiveToastManager::toast_wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"MTQT_ReceiveToastWnd";
        RegisterClassExW(&wc);
        reg = true;
    }

    // Keep at most 3 simultaneous visible toasts; dismiss oldest if exceeded
    while (toasts_.size() >= 3) {
        HWND oldest = toasts_.front();
        toasts_.erase(toasts_.begin());
        if (oldest && IsWindow(oldest)) DestroyWindow(oldest);
    }

    auto* st = new ToastState();
    st->mgr = this;
    st->info = info;
    if (st->info.time_str.empty()) st->info.time_str = format_local_time_hms();
    st->total_ms  = info.ok ? 10000 : 8000;
    st->remain_ms = st->total_ms;

    if (info.ok) {
        if (info.saved_paths.size() == 1) {
            st->single_is_dir = is_directory_path(info.saved_paths[0]);
            st->single_is_file = !st->single_is_dir &&
                                 (GetFileAttributesW(info.saved_paths[0].c_str()) != INVALID_FILE_ATTRIBUTES);
            st->primary_label = get_path_basename(info.saved_paths[0]);
        } else if (!info.saved_paths.empty()) {
            st->primary_label = get_path_basename(info.saved_paths[0]) + L" 等 " +
                                std::to_wstring(info.saved_paths.size()) + L" 项";
        } else {
            st->primary_label = L"共 " + std::to_wstring(info.entry_count) + L" 项";
        }

        std::wstring meta;
        if (info.entry_count > static_cast<int32_t>(info.saved_paths.size()) && info.entry_count > 1) {
            meta += L"共 " + std::to_wstring(info.entry_count) + L" 项 · ";
        }
        meta += utf8_to_wide(format_bytes(info.total_bytes));
        if (info.skipped_count > 0) {
            meta += L" · 跳过 " + std::to_wstring(info.skipped_count) + L" 个";
        }
        if (!info.save_dir.empty()) {
            meta += L" · " + info.save_dir;
        }
        st->secondary_label = std::move(meta);
    } else {
        st->primary_label = L"接收失败";
        st->secondary_label = utf8_to_wide(info.error_text.empty() ? "传输中断" : info.error_text);
    }

    int dpi = get_window_dpi(nullptr);
    st->mt_icon = create_app_icon(scale_dpi(18, dpi));
    int w = scale_dpi(384, dpi);
    int h = scale_dpi(info.ok ? 138 : 96, dpi);

    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int margin = scale_dpi(16, dpi);
    int x = wa.right - margin - w;
    int y = wa.bottom - margin - h;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"MTQT_ReceiveToastWnd",
        L"MT 文件快传通知",
        WS_POPUP | WS_CLIPSIBLINGS,
        x, y, w, h,
        nullptr, nullptr, GetModuleHandleW(nullptr), st);
    if (!hwnd) {
        if (st->mt_icon) DestroyIcon(st->mt_icon);
        delete st;
        return;
    }

    apply_fluent_window_style(hwnd, is_system_dark_mode(), true);
    toasts_.push_back(hwnd);
    relayout_toasts();
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetTimer(hwnd, TIMER_TOAST_TICK, TOAST_TICK_MS, nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
    MessageBeep(info.ok ? MB_ICONASTERISK : MB_ICONHAND);
}

LRESULT CALLBACK ReceiveToastManager::toast_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<ToastState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<ToastState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            if (st) st->hwnd = hwnd;
            break;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            if (wp == TIMER_TOAST_TICK && st) {
                if (!st->hovered) {
                    st->remain_ms -= TOAST_TICK_MS;
                    if (st->remain_ms <= 0) {
                        DestroyWindow(hwnd);
                        return 0;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            break;
        case WM_MOUSEMOVE: {
            if (!st) return 0;
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            bool was_hov = st->hovered;
            st->hovered = true;
            int hit = TOAST_HIT_BODY;
            if (PtInRect(&st->r_close, pt)) {
                hit = TOAST_HIT_CLOSE;
            } else if (st->info.ok && PtInRect(&st->r_reveal, pt)) {
                hit = TOAST_HIT_REVEAL;
            } else if (st->info.ok && PtInRect(&st->r_open, pt)) {
                hit = TOAST_HIT_OPEN;
            }
            if (!was_hov || hit != st->hover_hit) {
                st->hover_hit = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (st) {
                st->hovered = false;
                st->hover_hit = 0;
                if (st->remain_ms < 2500) st->remain_ms = 2500;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP: {
            if (!st) return 0;
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (PtInRect(&st->r_close, pt)) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (!st->info.ok) {
                DestroyWindow(hwnd);
                return 0;
            }
            bool click_open = PtInRect(&st->r_open, pt) != FALSE;
            auto paths = st->info.saved_paths;
            auto dir   = st->info.save_dir;
            bool is_single_file = st->single_is_file;
            bool is_single_dir  = st->single_is_dir;

            DestroyWindow(hwnd);

            if (click_open) {
                if ((is_single_file || is_single_dir) && !paths.empty()) {
                    open_path_default(paths[0]);
                } else {
                    open_path_default(dir);
                }
            } else {
                // Clicking "打开文件位置" OR clicking anywhere on the notification body
                // jumps straight to File Explorer with the received file(s) selected!
                reveal_paths_in_explorer(paths, dir);
            }
            return 0;
        }
        case WM_RBUTTONUP:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, TIMER_TOAST_TICK);
            if (st && st->mgr) {
                st->mgr->on_toast_destroyed(hwnd);
            }
            if (st && st->mt_icon) {
                DestroyIcon(st->mt_icon);
                st->mt_icon = nullptr;
            }
            return 0;
        case WM_NCDESTROY:
            if (st) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                delete st;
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

            D2DCanvas cv;
            if (!cv.begin(hdc, cw, ch)) {
                EndPaint(hwnd, &ps);
                return 0;
            }

            float r4 = scale_dpi_f(4.0f, dpi);
            float r6 = scale_dpi_f(6.0f, dpi);
            int pad  = scale_dpi(12, dpi);

            // Base Fluent card surface + border
            cv.clear(pal.command_bar);
            cv.fill_round_rect_f(D2D1::RectF(0.0f, 0.0f, (float)cw, (float)ch), 0.0f,
                                 CLR_INVALID, 0.0f,
                                 (st && st->hovered) ? pal.border_accent : pal.control_border, 1.0f);

            if (st) {
                // Left 3px vertical status accent bar
                cv.fill_rect({ 0, 0, scale_dpi(3, dpi), ch },
                             st->info.ok ? pal.accent : pal.danger);

                // 1. Header Row: MT icon + title + timestamp + Close button
                int ico_sz = scale_dpi(18, dpi);
                if (st->mt_icon) {
                    cv.draw_hicon(st->mt_icon, pad + scale_dpi(2, dpi), scale_dpi(10, dpi), ico_sz);
                }

                st->r_close = { cw - scale_dpi(32, dpi), scale_dpi(6, dpi), cw - scale_dpi(6, dpi), scale_dpi(30, dpi) };
                if (st->hover_hit == TOAST_HIT_CLOSE) {
                    cv.fill_round_rect(st->r_close, r4, pal.danger);
                    cv.draw_icon(icons::Cancel, st->r_close, scale_dpi_f(10.5f, dpi), RGB(255, 255, 255));
                } else {
                    cv.draw_icon(icons::Cancel, st->r_close, scale_dpi_f(10.5f, dpi), pal.text_secondary);
                }

                int time_w = scale_dpi(54, dpi);
                RECT r_time{ st->r_close.left - time_w - scale_dpi(4, dpi), scale_dpi(8, dpi),
                             st->r_close.left - scale_dpi(4, dpi), scale_dpi(28, dpi) };
                cv.draw_text(st->info.time_str, r_time, scale_dpi_f(11.0f, dpi),
                             pal.text_tertiary, false, D2DCanvas::Align::Right);

                std::wstring hdr = (st->info.ok ? L"已接收文件 · " : L"接收失败 · ") +
                                   utf8_to_wide(st->info.sender_name);
                RECT r_hdr{ pad + ico_sz + scale_dpi(8, dpi), scale_dpi(7, dpi),
                            r_time.left - scale_dpi(4, dpi), scale_dpi(29, dpi) };
                cv.draw_text(hdr, r_hdr, scale_dpi_f(12.0f, dpi),
                             st->info.ok ? pal.text_secondary : pal.danger, true);

                // 2. Content Row: Icon badge + File name + Metadata
                int bsz = scale_dpi(36, dpi);
                int by = scale_dpi(38, dpi);
                RECT r_badge{ pad + scale_dpi(2, dpi), by, pad + scale_dpi(2, dpi) + bsz, by + bsz };
                cv.fill_round_rect(r_badge, r6, st->info.ok ? pal.drop_bg : pal.surface, 1.0f, pal.border, 1.0f);
                const wchar_t* badge_ico = !st->info.ok ? icons::Cancel
                                           : (st->single_is_dir ? icons::Folder : icons::Document);
                cv.draw_icon(badge_ico, r_badge, scale_dpi_f(16.0f, dpi),
                             st->info.ok ? pal.accent : pal.danger);

                int tx = r_badge.right + scale_dpi(10, dpi);
                RECT r_p{ tx, by - scale_dpi(1, dpi), cw - pad, by + scale_dpi(20, dpi) };
                cv.draw_text(st->primary_label, r_p, scale_dpi_f(13.0f, dpi), pal.text_primary, true);

                RECT r_s{ tx, by + scale_dpi(20, dpi), cw - pad, by + scale_dpi(38, dpi) };
                cv.draw_text(st->secondary_label, r_s, scale_dpi_f(11.0f, dpi), pal.text_secondary);

                // 3. Action Buttons Row (on success)
                if (st->info.ok) {
                    int btn_y = scale_dpi(88, dpi);
                    int btn_h = scale_dpi(32, dpi);
                    int gap   = scale_dpi(8, dpi);
                    int left  = pad + scale_dpi(2, dpi);
                    int right = cw - pad;
                    int bw    = (right - left - gap) / 2;

                    st->r_reveal = { left, btn_y, left + bw, btn_y + btn_h };
                    st->r_open   = { left + bw + gap, btn_y, right, btn_y + btn_h };

                    auto draw_centered_btn_content = [&](const RECT& br, const wchar_t* ico,
                                                         const std::wstring& lbl, bool bold,
                                                         COLORREF ico_col, COLORREF txt_col) {
                        float f_btn = scale_dpi_f(12.0f, dpi);
                        int ico_w = scale_dpi(14, dpi);
                        int igap  = scale_dpi(6, dpi);
                        int txt_w = static_cast<int>(cv.measure_text_width(lbl, f_btn, bold)) + scale_dpi(2, dpi);
                        int total = ico_w + igap + txt_w;
                        int bw_inner = br.right - br.left;
                        int sx = br.left + std::max<int>(scale_dpi(8, dpi), (bw_inner - total) / 2);
                        RECT ri{ sx, br.top, sx + ico_w, br.bottom };
                        cv.draw_icon(ico, ri, scale_dpi_f(12.5f, dpi), ico_col);
                        RECT rt{ ri.right + igap, br.top, br.right - scale_dpi(6, dpi), br.bottom };
                        cv.draw_text(lbl, rt, f_btn, txt_col, bold);
                    };

                    // Primary Accent Button: "打开文件位置" (Reveals & selects in Explorer!)
                    bool hov_rev = (st->hover_hit == TOAST_HIT_REVEAL);
                    cv.fill_round_rect(st->r_reveal, r4,
                                       hov_rev ? pal.accent_hover : pal.accent, 1.0f,
                                       hov_rev ? pal.accent_hover : pal.accent, 1.0f);
                    draw_centered_btn_content(st->r_reveal, icons::FolderOpen, L"打开文件位置", true,
                                              pal.accent_text, pal.accent_text);

                    // Secondary Button: "打开文件" / "打开文件夹" / "打开保存目录"
                    bool hov_open = (st->hover_hit == TOAST_HIT_OPEN);
                    cv.fill_round_rect(st->r_open, r4,
                                       hov_open ? pal.surface_hover : pal.surface, 1.0f,
                                       hov_open ? pal.border_accent : pal.control_border, 1.0f);
                    std::wstring open_lbl = st->single_is_file ? L"打开文件"
                                            : (st->single_is_dir ? L"打开文件夹" : L"打开保存目录");
                    const wchar_t* open_ico = st->single_is_file ? icons::OpenNewWin : icons::Folder;
                    draw_centered_btn_content(st->r_open, open_ico, open_lbl, false,
                                              hov_open ? pal.accent : pal.text_secondary, pal.text_primary);
                } else {
                    st->r_reveal = {};
                    st->r_open = {};
                }

                // 4. Bottom 3px auto-dismiss progress bar (pauses on hover)
                int bar_h = scale_dpi(3, dpi);
                double frac = (st->total_ms > 0)
                    ? std::clamp(static_cast<double>(st->remain_ms) / st->total_ms, 0.0, 1.0)
                    : 0.0;
                int fill_w = static_cast<int>(cw * frac);
                if (fill_w > 0) {
                    COLORREF bar_col = !st->info.ok ? pal.danger : (st->hovered ? pal.success : pal.accent);
                    cv.fill_rect({ 0, ch - bar_h, fill_w, ch }, bar_col, 0.85f);
                }
            }

            cv.end_and_blit();
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace mtqt::ui
