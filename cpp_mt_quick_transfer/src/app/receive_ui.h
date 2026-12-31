#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace mtqt::ui {

// Utility helpers
std::wstring format_local_time_hms();
std::wstring get_parent_dir_of(const std::wstring& path);
std::wstring get_path_basename(const std::wstring& path);

// Open Windows File Explorer and highlight/select all received top-level file(s)/folder(s).
// Falls back to opening fallback_dir if the items no longer exist on disk.
bool reveal_paths_in_explorer(const std::vector<std::wstring>& paths,
                              const std::wstring& fallback_dir);

// Open a file or directory with its default shell handler.
bool open_path_default(const std::wstring& path);

// ============================================================
// Modeless Resizable Received Text Editor Window
// ============================================================

struct ReceivedTextPayload {
    std::string  sender_name;
    std::string  text_utf8;
    std::string  syntax;
    std::wstring save_dir;
    std::wstring time_str;
};

// Opens a standalone, resizable, modeless Windows 11 Fluent text editor window
// displaying the full received text with Copy All, Save As, and live editing support.
HWND show_received_text_window(const ReceivedTextPayload& payload);

// Cleanly destroys any open received-text windows during application shutdown.
void close_all_received_text_windows();

// Refresh Dark/Light theme on any open received-text windows.
void refresh_received_text_windows_theme();

// ============================================================
// Non-Blocking Windows 11 Fluent Desktop Toast for File Receive
// ============================================================

struct FileToastInfo {
    bool                      ok = true;
    std::string               sender_name;
    std::string               error_text;
    std::wstring              save_dir;
    std::vector<std::wstring> saved_paths;
    int32_t                   entry_count = 0;
    int64_t                   total_bytes = 0;
    int32_t                   skipped_count = 0;
    std::wstring              time_str;
};

class ReceiveToastManager {
public:
    ReceiveToastManager() = default;
    ~ReceiveToastManager();

    ReceiveToastManager(const ReceiveToastManager&) = delete;
    ReceiveToastManager& operator=(const ReceiveToastManager&) = delete;

    void show_file_toast(const FileToastInfo& info);
    void refresh_theme();
    void close_all();

private:
    struct ToastState;
    static LRESULT CALLBACK toast_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void relayout_toasts();
    void on_toast_destroyed(HWND hwnd);

    std::vector<HWND> toasts_;
    bool              closing_all_ = false;
};

} // namespace mtqt::ui
