#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include "app/drop_window.h"
#include "app/quick_flyout.h"
#include "app/receive_ui.h"
#include "core/discovery.h"
#include "core/ipc.h"
#include "core/protocol.h"
#include "core/schannel_tls.h"
#include "core/transfer.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace mtqt::ui {

class MainWindow {
public:
    MainWindow(std::shared_ptr<TransferIdentity> identity, std::string device_name);
    ~MainWindow();

    bool create(bool start_hidden = false, bool open_drop_window = false);
    int  run_message_loop();

    // Handle initial CLI send invocation (e.g. from Explorer Shell Extension)
    void handle_external_send_request(const IpcSendRequest& req);

    HWND hwnd() const { return hwnd_; }

private:
    class DropTargetImpl;
    friend class DropTargetImpl;

    struct ButtonRect {
        int            id = 0;
        RECT           rect{};
        const wchar_t* icon = nullptr;
        std::wstring   label;
        bool           accent = false;
        bool           active = false;
        bool           dropdown = false;
        bool           dot = false;
        bool           sep_after = false;
    };

    struct PeerCardRect {
        size_t peer_index = 0;
        RECT   card_rect{};
        RECT   send_btn_rect{};
    };

    struct RecentReceiveItem {
        bool                      is_text = false;
        std::string               sender_name;
        std::string               title;
        std::wstring              save_dir;
        std::vector<std::wstring> saved_paths;
        std::string               text_content;
        std::string               text_syntax;
        int32_t                   entry_count = 0;
        int64_t                   total_bytes = 0;
        int32_t                   skipped_count = 0;
        std::wstring              time_str;
    };

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle_msg(UINT msg, WPARAM wp, LPARAM lp);

    void init_tray();
    void remove_tray();
    void show_tray_menu();
    void update_tray_tooltip();
    void show_tray_balloon(const std::wstring& title, const std::wstring& text);

    bool start_receiver(bool show_qr_after = false);
    void stop_receiver();
    void reload_whitelist_cache();
    void record_recent_receive(RecentReceiveItem item);
    void open_recent_receive(size_t index);
    void append_recent_menu_items(HMENU menu, UINT id_latest, UINT id_sub_base) const;

    void start_lan_scan(bool silent = false);
    void update_peers_list(std::vector<PeerEndpoint> peers);
    std::vector<PeerEndpoint> get_peers_snapshot();

    void layout_rects();
    void paint();
    void refresh_theme();

    // User actions
    void on_toolbar_click(int btn_id, RECT btn_rect);
    void on_qr_menu_command(int cmd);
    void on_qr_decoded(const std::string& qr_text, const std::vector<std::wstring>& override_paths);
    void on_pairing_or_ip(const std::vector<std::wstring>& override_paths);
    void on_toggle_receive_mode();
    void show_receive_menu(RECT btn_rect);
    void on_open_settings(bool from_tray = false);
    void on_toggle_shell_extension();
    void on_pick_files_to_queue();
    void on_pick_folder_to_queue();
    void on_send_to_endpoints(const std::vector<PeerEndpoint>& endpoints, const std::vector<std::wstring>& paths, HWND parent = nullptr);
    void on_send_text_to_endpoints(const std::vector<PeerEndpoint>& endpoints, HWND parent = nullptr);
    void show_drop_target_picker(HWND anchor, POINT screen_pt, const std::vector<std::wstring>* drop_paths = nullptr);
    void show_peer_context_menu(size_t index, POINT screen_pt);

    std::shared_ptr<TransferIdentity>      identity_;
    std::string                            device_name_;
    HWND                                   hwnd_ = nullptr;
    HWND                                   tray_menu_hwnd_ = nullptr;
    HICON                                  app_icon_ = nullptr;
    HICON                                  tray_icon_ = nullptr;
    NOTIFYICONDATAW                        nid_{};
    UINT                                   wm_taskbar_created_ = 0;
    bool                                   tray_added_ = false;
    bool                                   tray_menu_open_ = false;
    bool                                   shown_tray_hint_ = false;
    bool                                   settings_open_ = false;
    bool                                   recv_qr_open_ = false;
    bool                                   really_exiting_ = false;
    ULONGLONG                              last_deactivated_ms_ = 0;
    ULONGLONG                              last_tray_dblclk_ms_ = 0;

    DropTargetImpl*                        drop_target_ = nullptr;
    FloatingDropWindow                     drop_window_;
    QuickFlyoutWindow                      quick_flyout_;
    ReceiveToastManager                    toast_mgr_;
    IpcServer                              ipc_server_;
    ContinuousPeerMonitor                  peer_monitor_;
    std::unique_ptr<QuickTransferReceiver> receiver_;
    std::wstring                           save_dir_;
    std::vector<RecentReceiveItem>         recent_receives_;
    std::set<std::string>                  whitelisted_fps_;

    // Peer discovery state
    std::mutex                             peers_mtx_;
    std::vector<PeerEndpoint>              peers_;
    std::string                            pinned_fp_;
    PeerEndpoint                           pinned_peer_;
    bool                                   has_pinned_ = false;
    std::atomic<bool>                      scanning_{ false };
    std::atomic<bool>                      stop_bg_{ false };

    // UI state
    std::vector<std::wstring>              queued_paths_;
    int                                    selected_peer_ = -1;
    int                                    hover_btn_id_ = 0;
    int                                    hover_peer_idx_ = -1;
    bool                                   hover_peer_send_ = false;
    bool                                   drag_over_zone_ = false;
    int                                    drag_over_peer_ = -1;
    int                                    scroll_offset_ = 0;
    std::string                            status_text_ = "就绪 — 正在扫描局域网中的 MT 管理器与 Python 接收端...";

    // Cached layout hit-test boxes
    std::vector<ButtonRect>                toolbar_btns_;
    std::vector<ButtonRect>                addr_btns_;
    std::vector<ButtonRect>                queue_btns_;
    RECT                                   cmd_bar_rect_{};
    RECT                                   addr_bar_rect_{};
    RECT                                   drop_zone_rect_{};
    RECT                                   col_hdr_rect_{};
    RECT                                   peers_area_rect_{};
    RECT                                   status_recent_rect_{};
    std::vector<PeerCardRect>              peer_cards_;
};

} // namespace mtqt::ui
