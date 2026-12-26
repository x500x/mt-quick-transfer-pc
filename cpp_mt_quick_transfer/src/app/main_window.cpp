#include "app/main_window.h"
#include "app/qr_capture.h"
#include "app/resource.h"
#include "app/theme.h"
#include "app/transfer_dialog.h"
#include "core/discovery.h"

#include <commdlg.h>
#include <ole2.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <condition_variable>

namespace mtqt::ui {

namespace {

constexpr int BTN_SCAN       = 1001;
constexpr int BTN_QR         = 1002;
constexpr int BTN_PAIR       = 1003;
constexpr int BTN_DROPWIN    = 1004;
constexpr int BTN_RECV       = 1005;
constexpr int BTN_SETTINGS   = 1007;
constexpr int BTN_SHELL      = 1006;

constexpr int BTN_ADD_FILES  = 1101;
constexpr int BTN_ADD_FOLDER = 1102;
constexpr int BTN_SEND_TEXT  = 1103;
constexpr int BTN_CLEAR_Q    = 1104;

constexpr UINT_PTR TIMER_BG_SCAN      = 101;
constexpr UINT_PTR TIMER_PROMOTE_TRAY = 102;

struct OfferPromptSync {
    TransferOffer            offer;
    bool                     accepted = false;
    bool                     trust_permanently = false;
    bool                     answered = false;
    std::mutex               mtx;
    std::condition_variable  cv;
};

std::vector<std::wstring> extract_hdrop(HDROP hdrop) {
    std::vector<std::wstring> out;
    if (!hdrop) return out;
    UINT n = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
    out.reserve(n);
    for (UINT i = 0; i < n; ++i) {
        UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
        if (len > 0) {
            std::wstring s(len + 1, L'\0');
            DragQueryFileW(hdrop, i, s.data(), len + 1);
            s.resize(len);
            out.push_back(std::move(s));
        }
    }
    return out;
}

std::wstring path_basename(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

} // namespace

// COM IDropTarget for MainWindow (drop into dropzone OR directly onto any online device card!)
class MainWindow::DropTargetImpl : public IDropTarget {
public:
    explicit DropTargetImpl(MainWindow* owner) : owner_(owner) {}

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

    void update_hover(POINTL pt) {
        if (!owner_ || !owner_->hwnd_) return;
        POINT cpt{ pt.x, pt.y };
        ScreenToClient(owner_->hwnd_, &cpt);
        int hit_peer = -1;
        for (const auto& c : owner_->peer_cards_) {
            if (PtInRect(&c.card_rect, cpt)) {
                hit_peer = static_cast<int>(c.peer_index);
                break;
            }
        }
        bool over_zone = (hit_peer < 0);
        if (owner_->drag_over_zone_ != over_zone || owner_->drag_over_peer_ != hit_peer) {
            owner_->drag_over_zone_ = over_zone;
            owner_->drag_over_peer_ = hit_peer;
            InvalidateRect(owner_->hwnd_, nullptr, FALSE);
        }
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override {
        FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        can_accept_ = pDataObj && (pDataObj->QueryGetData(&fmt) == S_OK);
        if (pdwEffect) *pdwEffect = can_accept_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        if (can_accept_) update_hover(pt);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL pt, DWORD* pdwEffect) override {
        if (pdwEffect) *pdwEffect = can_accept_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        if (can_accept_) update_hover(pt);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        can_accept_ = false;
        if (owner_) {
            owner_->drag_over_zone_ = false;
            owner_->drag_over_peer_ = -1;
            InvalidateRect(owner_->hwnd_, nullptr, FALSE);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) override {
        int target_peer = owner_ ? owner_->drag_over_peer_ : -1;
        if (owner_) {
            owner_->drag_over_zone_ = false;
            owner_->drag_over_peer_ = -1;
            InvalidateRect(owner_->hwnd_, nullptr, FALSE);
        }
        if (!can_accept_ || !pDataObj || !owner_) {
            if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM stg{};
        if (SUCCEEDED(pDataObj->GetData(&fmt, &stg))) {
            HDROP hdrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
            std::vector<std::wstring> paths;
            if (hdrop) {
                paths = extract_hdrop(hdrop);
                GlobalUnlock(stg.hGlobal);
            }
            ReleaseStgMedium(&stg);
            if (pdwEffect) *pdwEffect = DROPEFFECT_COPY;
            if (!paths.empty()) {
                auto peers = owner_->get_peers_snapshot();
                if (target_peer >= 0 && static_cast<size_t>(target_peer) < peers.size()) {
                    owner_->on_send_to_endpoints({ peers[target_peer] }, paths, owner_->hwnd_);
                } else {
                    for (auto& p : paths) {
                        if (std::find(owner_->queued_paths_.begin(), owner_->queued_paths_.end(), p) == owner_->queued_paths_.end()) {
                            owner_->queued_paths_.push_back(std::move(p));
                        }
                    }
                    owner_->status_text_ = "已拖入 " + std::to_string(owner_->queued_paths_.size()) +
                                           " 项文件/文件夹 — 点击下方设备卡片的「发送」按钮即可传输";
                    InvalidateRect(owner_->hwnd_, nullptr, FALSE);
                }
            }
        }
        return S_OK;
    }

    void detach() { owner_ = nullptr; }

private:
    std::atomic<ULONG> ref_{ 1 };
    MainWindow*        owner_ = nullptr;
    bool               can_accept_ = false;
};

MainWindow::MainWindow(std::shared_ptr<TransferIdentity> identity, std::string device_name)
    : identity_(std::move(identity)),
      device_name_(device_name.empty() ? get_default_device_name() : std::move(device_name)),
      peer_monitor_(identity_),
      save_dir_(get_save_dir()) {
    reload_whitelist_cache();
}

MainWindow::~MainWindow() {
    stop_bg_ = true;
    ipc_server_.stop();
    peer_monitor_.stop();
    if (receiver_) receiver_->stop();
    quick_flyout_.hide();
    drop_window_.destroy();
    remove_tray();
    if (hwnd_ && IsWindow(hwnd_)) {
        if (drop_target_) {
            RevokeDragDrop(hwnd_);
            drop_target_->detach();
            drop_target_->Release();
            drop_target_ = nullptr;
        }
        DestroyWindow(hwnd_);
    }
    if (tray_icon_) DestroyIcon(tray_icon_);
    if (app_icon_) DestroyIcon(app_icon_);
}

bool MainWindow::create(bool start_hidden, bool open_drop_window) {
    app_icon_ = create_app_icon(32);
    wm_taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = &MainWindow::wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hIcon = app_icon_;
    wc.hIconSm = create_app_icon(16);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"MTQT_MainWindow";
    RegisterClassExW(&wc);

    int dpi = get_window_dpi(nullptr);
    int w = scale_dpi(800, dpi);
    int h = scale_dpi(600, dpi);
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int x = wa.left + ((wa.right - wa.left) - w) / 2;
    int y = wa.top + ((wa.bottom - wa.top) - h) / 2;

    hwnd_ = CreateWindowExW(
        WS_EX_ACCEPTFILES,
        L"MTQT_MainWindow",
        L"MT 文件快传 — Windows 资源管理器集成版",
        WS_OVERLAPPEDWINDOW,
        x, y, w, h,
        nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (!hwnd_) return false;

    apply_fluent_window_style(hwnd_, is_system_dark_mode(), false);

    drop_target_ = new DropTargetImpl(this);
    if (FAILED(RegisterDragDrop(hwnd_, drop_target_))) {
        drop_target_->Release();
        drop_target_ = nullptr;
        DragAcceptFiles(hwnd_, TRUE);
    }

    init_tray();

    // Configure Floating Drop Window
    drop_window_.set_on_drop([this](const std::vector<std::wstring>& paths, HWND drop_hwnd) {
        if (has_pinned_) {
            on_send_to_endpoints({ pinned_peer_ }, paths, drop_hwnd);
        } else {
            POINT pt{};
            GetCursorPos(&pt);
            show_drop_target_picker(drop_hwnd, pt, &paths);
        }
    });
    drop_window_.set_on_pick_target([this](HWND drop_hwnd, POINT spt) {
        show_drop_target_picker(drop_hwnd, spt, nullptr);
    });
    drop_window_.set_on_open_main([this]() {
        ShowWindow(hwnd_, SW_RESTORE);
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
    });
    drop_window_.create(hwnd_);
    if (open_drop_window) drop_window_.show(true);

    // Configure Cursor-Anchored Dynamic Quick-Send Flyout (Program Dynamic Takeover!)
    quick_flyout_.set_on_send_peer([this](const PeerEndpoint& ep, const std::vector<std::wstring>& paths) {
        on_send_to_endpoints({ ep }, paths, IsWindowVisible(hwnd_) ? hwnd_ : nullptr);
    });
    quick_flyout_.set_on_qr([this](const std::vector<std::wstring>& paths) {
        std::string qr_text, err;
        if (capture_qr_from_screen(IsWindowVisible(hwnd_) ? hwnd_ : nullptr, qr_text, &err)) {
            on_qr_decoded(qr_text, paths);
        } else if (!err.empty()) {
            MessageBoxW(hwnd_, utf8_to_wide(err).c_str(), L"扫码提示", MB_ICONWARNING);
        }
    });
    quick_flyout_.set_on_pair([this](const std::vector<std::wstring>& paths) {
        on_pairing_or_ip(paths);
    });
    quick_flyout_.set_on_open_main([this](const std::vector<std::wstring>& paths) {
        queued_paths_ = paths;
        status_text_ = "已加载 " + std::to_string(queued_paths_.size()) + " 项文件/文件夹 — 请选择接收端";
        ShowWindow(hwnd_, SW_RESTORE);
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
        peer_monitor_.trigger_burst();
        InvalidateRect(hwnd_, nullptr, FALSE);
    });
    quick_flyout_.set_on_rescan([this]() {
        peer_monitor_.trigger_burst();
    });
    quick_flyout_.set_on_visibility_changed([this](bool vis) {
        peer_monitor_.set_fast_mode(vis);
    });

    // Continuous 24/7 passive mDNS (incl. Goodbye TTL=0 instant offline) + fast per-NIC UDP/ARP/loopback peer monitor
    peer_monitor_.set_on_updated([this](const std::vector<PeerEndpoint>& live_peers) {
        if (!stop_bg_.load() && hwnd_ && IsWindow(hwnd_)) {
            auto* heap_peers = new std::vector<PeerEndpoint>(live_peers);
            PostMessageW(hwnd_, WM_APP_PEERS_UPDATED, 1, reinterpret_cast<LPARAM>(heap_peers));
        }
    });
    peer_monitor_.start();

    // Start Named Pipe IPC server for Explorer Shell Extension live peer list & dynamic takeover
    ipc_server_.set_on_get_peers([this]() {
        // Fast parallel TCP liveness check (<= 160ms; ~2ms for TCP RST on closed receiver!)
        return peer_monitor_.verify_and_get_fast(160);
    });
    ipc_server_.set_on_get_peers_live([this]() {
        return peer_monitor_.refresh_and_get(480, 1200);
    });
    ipc_server_.set_on_send_files([this](const IpcSendRequest& req) {
        auto* heap_req = new IpcSendRequest(req);
        PostMessageW(hwnd_, WM_APP_IPC_SEND, 0, reinterpret_cast<LPARAM>(heap_req));
    });
    ipc_server_.set_on_show_main([this]() {
        PostMessageW(hwnd_, WM_APP_IPC_SHOW_MAIN, 0, 0);
    });
    ipc_server_.set_on_show_drop([this]() {
        PostMessageW(hwnd_, WM_APP_IPC_SHOW_DROP, 0, 0);
    });
    ipc_server_.set_on_rescan([this]() {
        PostMessageW(hwnd_, WM_APP_IPC_RESCAN, 0, 0);
    });
    ipc_server_.start();

    // Auto-start PC receiver if enabled (default ON so mobile MT Manager can discover this PC immediately!)
    if (get_auto_receive_enabled()) {
        start_receiver(false);
    }

    // Start clean (never seed stale offline ghosts from old cache); peer_monitor_ populates live devices in <400ms
    start_lan_scan(false);

    if (!start_hidden) {
        peer_monitor_.set_fast_mode(true);
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
    }
    return true;
}

int MainWindow::run_message_loop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void MainWindow::init_tray() {
    int dpi = get_window_dpi(hwnd_);
    int sm_icon = GetSystemMetricsForDpi(SM_CXSMICON, static_cast<UINT>(dpi));
    if (sm_icon < 16) sm_icon = 16;
    if (tray_icon_) {
        DestroyIcon(tray_icon_);
        tray_icon_ = nullptr;
    }
    tray_icon_ = create_app_icon(sm_icon);

    nid_ = {};
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd_;
    nid_.uID = 1;
    nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid_.uCallbackMessage = WM_APP_TRAY;
    nid_.hIcon = tray_icon_ ? tray_icon_ : app_icon_;
    wcsncpy_s(nid_.szTip, L"MT 文件快传 (后台接收与局域网发现运行中)", _TRUNCATE);
    tray_added_ = Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE;
    if (tray_added_) {
        promote_windows11_tray_icon();
        // Windows 11 creates the NotifyIconSettings entry shortly after NIM_ADD; promote again after 800ms
        SetTimer(hwnd_, TIMER_PROMOTE_TRAY, 800, nullptr);
    }
}

void MainWindow::remove_tray() {
    if (tray_added_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        tray_added_ = false;
    }
}

void MainWindow::update_tray_tooltip() {
    if (!tray_added_) return;
    size_t n = get_peers_snapshot().size();
    std::wstring tip = L"MT 文件快传 • 在线设备: " + std::to_wstring(n) +
                       (receiver_ && receiver_->is_running() ? L" • 本机接收中" : L" • 接收已暂停");
    NOTIFYICONDATAW d = nid_;
    d.uFlags = NIF_TIP;
    wcsncpy_s(d.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &d);
}

void MainWindow::show_tray_balloon(const std::wstring& title, const std::wstring& text) {
    if (!tray_added_) return;
    NOTIFYICONDATAW b = nid_;
    b.uFlags = NIF_INFO;
    b.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
    b.hBalloonIcon = app_icon_;
    wcsncpy_s(b.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(b.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &b);
}

void MainWindow::reload_whitelist_cache() {
    whitelisted_fps_.clear();
    for (const auto& d : load_whitelist()) {
        whitelisted_fps_.insert(d.fingerprint);
    }
}

void MainWindow::show_tray_menu() {
    auto peers = get_peers_snapshot();
    bool recv_on = receiver_ && receiver_->is_running();

    HMENU m = CreatePopupMenu();

    // Status header
    std::wstring hdr;
    if (recv_on) {
        auto ips = get_preferred_lan_ipv4_addresses();
        std::wstring ip_w = utf8_to_wide(ips.empty() ? "127.0.0.1" : ips[0]);
        hdr = L"● 本机接收中 (" + ip_w + L":" + std::to_wstring(receiver_->listen_port()) +
              L") • 在线 " + std::to_wstring(peers.size()) + L" 台";
    } else {
        hdr = L"○ 本机接收已暂停 • 在线 " + std::to_wstring(peers.size()) + L" 台";
    }
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, hdr.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    // Quick settings & receive tools right at the top!
    AppendMenuW(m, MF_STRING, IDM_TRAY_SETTINGS, L"⚙ 保存目录与白名单设置...");
    AppendMenuW(m, MF_STRING, IDM_TRAY_OPEN_SAVEDIR, L"📂 打开接收文件保存目录");
    if (recv_on) {
        AppendMenuW(m, MF_STRING, IDM_TRAY_SHOW_QR, L"📱 查看本机接收二维码");
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    // Online peers submenu (click any device to toggle permanent whitelist!)
    HMENU sub_peers = CreatePopupMenu();
    if (peers.empty()) {
        AppendMenuW(sub_peers, MF_STRING | MF_GRAYED, 0, L"(暂无局域网在线设备)");
    } else {
        for (size_t i = 0; i < peers.size() && i < 20; ++i) {
            const auto& p = peers[i];
            bool wl = is_valid_fingerprint(p.fingerprint) && whitelisted_fps_.count(p.fingerprint) > 0;
            std::wstring lbl = utf8_to_wide(p.name) + L"  [" + utf8_to_wide(p.host) + L"]" +
                               (wl ? L"  ★白名单(点击移出)" : L"  (点击加入白名单)");
            AppendMenuW(sub_peers, MF_STRING | (wl ? MF_CHECKED : 0),
                        IDM_TRAY_PEER_BASE + static_cast<UINT>(i), lbl.c_str());
        }
    }
    std::wstring peers_lbl = L"📡 在线设备 (" + std::to_wstring(peers.size()) + L") / 白名单快捷管理";
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(sub_peers), peers_lbl.c_str());
    AppendMenuW(m, MF_STRING, IDM_TRAY_RESCAN, L"🔄 立即扫描局域网设备");
    AppendMenuW(m, MF_STRING | (drop_window_.is_visible() ? MF_CHECKED : 0),
                IDM_TRAY_DROPWIN, L"🪟 显示悬浮拖放快传窗");
    AppendMenuW(m, MF_STRING | (recv_on ? MF_CHECKED : 0),
                IDM_TRAY_RECV, L"📥 本机接收模式（允许手机 MT 扫描）");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(m, MF_STRING | (is_shell_extension_registered() ? MF_CHECKED : 0),
                IDM_TRAY_SHELL, L"🧩 集成到资源管理器右键菜单");
    AppendMenuW(m, MF_STRING | (get_direct_takeover_mode() ? MF_CHECKED : 0),
                IDM_TRAY_TAKEOVER, L"⚡ 右键直接动态接管 (实时浮窗)");
    AppendMenuW(m, MF_STRING | (get_autostart_enabled() ? MF_CHECKED : 0),
                IDM_TRAY_AUTOSTART, L"🚀 开机自启动（静默托盘常驻）");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(m, MF_STRING, IDM_TRAY_OPEN, L"打开 MT 文件快传主窗口");
    SetMenuDefaultItem(m, IDM_TRAY_OPEN, FALSE);
    AppendMenuW(m, MF_STRING, IDM_TRAY_EXIT, L"退出程序");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    int cmd = TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd_, nullptr);
    PostMessageW(hwnd_, WM_NULL, 0, 0); // KB135788: ensure reliable menu dismissal
    DestroyMenu(m);

    if (cmd >= IDM_TRAY_PEER_BASE && cmd < IDM_TRAY_PEER_BASE + static_cast<int>(peers.size())) {
        const auto& p = peers[cmd - IDM_TRAY_PEER_BASE];
        if (is_valid_fingerprint(p.fingerprint)) {
            bool wl = whitelisted_fps_.count(p.fingerprint) > 0;
            if (wl) {
                remove_device_from_whitelist(p.fingerprint);
                status_text_ = "已将「" + p.name + "」移出永久接收白名单";
                show_tray_balloon(L"MT 文件快传 - 白名单更新",
                                  L"已将「" + utf8_to_wide(p.name) + L"」移出永久接收白名单");
            } else {
                add_device_to_whitelist(p.fingerprint, p.name, p.device_type);
                status_text_ = "✔ 已将「" + p.name + "」加入永久接收白名单（以后自动接收）";
                show_tray_balloon(L"MT 文件快传 - 白名单更新",
                                  L"已将「" + utf8_to_wide(p.name) + L"」加入永久接收白名单（以后免确认自动接收）");
            }
            reload_whitelist_cache();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    switch (cmd) {
        case IDM_TRAY_OPEN:
            ShowWindow(hwnd_, SW_RESTORE);
            ShowWindow(hwnd_, SW_SHOW);
            SetForegroundWindow(hwnd_);
            break;
        case IDM_TRAY_DROPWIN:
            drop_window_.show(!drop_window_.is_visible());
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case IDM_TRAY_RESCAN:
            start_lan_scan(false);
            break;
        case IDM_TRAY_SHOW_QR:
            if (receiver_ && receiver_->is_running()) {
                show_receive_qr_dialog(IsWindowVisible(hwnd_) ? hwnd_ : nullptr,
                                       receiver_->get_qr_payload(), device_name_,
                                       receiver_->listen_port(), identity_->fingerprint(), save_dir_);
            }
            break;
        case IDM_TRAY_RECV:
            if (receiver_ && receiver_->is_running()) {
                stop_receiver();
                set_auto_receive_enabled(false);
            } else {
                set_auto_receive_enabled(true);
                start_receiver(false);
            }
            break;
        case IDM_TRAY_OPEN_SAVEDIR:
            SHCreateDirectoryExW(nullptr, save_dir_.c_str(), nullptr);
            ShellExecuteW(hwnd_, L"open", save_dir_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case IDM_TRAY_SETTINGS:
            on_open_settings();
            break;
        case IDM_TRAY_SHELL:
            on_toggle_shell_extension();
            break;
        case IDM_TRAY_TAKEOVER: {
            bool next = !get_direct_takeover_mode();
            set_direct_takeover_mode(next);
            status_text_ = next
                ? "已切换为「右键直接动态接管浮窗」模式（点击右键即弹出实时扫描浮窗）"
                : "已切换为「右键级联子菜单」模式（在右键二级菜单中实时列出在线设备）";
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        }
        case IDM_TRAY_AUTOSTART: {
            bool next = !get_autostart_enabled();
            set_autostart_enabled(next);
            status_text_ = next ? "✔ 已开启开机自启动（静默托盘常驻）" : "已关闭开机自启动";
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        }
        case IDM_TRAY_EXIT:
            really_exiting_ = true;
            PostQuitMessage(0);
            break;
    }
}

void MainWindow::start_lan_scan(bool silent) {
    if (!silent) {
        scanning_ = true;
        status_text_ = "正在绕过 VPN 虚拟网卡并在物理局域网/本机实时扫描 MT 管理器与 Python 接收端...";
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    }
    peer_monitor_.trigger_burst();
    if (!silent) {
        // Trigger a short background check to clear scanning indicator once burst completes
        std::thread([this]() {
            auto live = peer_monitor_.refresh_and_get(1200, 0);
            scanning_ = false;
            if (!stop_bg_.load() && hwnd_ && IsWindow(hwnd_)) {
                auto* heap_peers = new std::vector<PeerEndpoint>(std::move(live));
                PostMessageW(hwnd_, WM_APP_PEERS_UPDATED, 0, reinterpret_cast<LPARAM>(heap_peers));
            }
        }).detach();
    }
}

void MainWindow::update_peers_list(std::vector<PeerEndpoint> peers) {
    {
        std::lock_guard<std::mutex> lk(peers_mtx_);
        peers_ = peers;
        if (has_pinned_ && !pinned_fp_.empty()) {
            for (const auto& p : peers_) {
                if (p.fingerprint == pinned_fp_) {
                    pinned_peer_ = p;
                    break;
                }
            }
        }
    }
    drop_window_.set_online_count(peers.size());
    quick_flyout_.update_peers(peers);
    update_tray_tooltip();
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

std::vector<PeerEndpoint> MainWindow::get_peers_snapshot() {
    std::lock_guard<std::mutex> lk(peers_mtx_);
    return peers_;
}

void MainWindow::handle_external_send_request(const IpcSendRequest& req) {
    if (req.paths.empty()) return;

    if (req.mode == "flyout") {
        // Dynamic cursor-anchored takeover:
        // First fast-prune any offline peers (~2ms TCP RST), then show live flyout & trigger fresh burst!
        auto live = peer_monitor_.verify_and_get_fast(120);
        quick_flyout_.show_at(req.cursor_x, req.cursor_y, req.paths, live);
        peer_monitor_.trigger_burst();
        return;
    }

    if (req.mode == "qr") {
        std::string qr_text, err;
        if (capture_qr_from_screen(hwnd_, qr_text, &err)) {
            on_qr_decoded(qr_text, req.paths);
        } else if (!err.empty()) {
            MessageBoxW(hwnd_, utf8_to_wide(err).c_str(), L"扫码提示", MB_ICONWARNING);
        }
        return;
    }

    if (req.mode == "pair") {
        on_pairing_or_ip(req.paths);
        return;
    }

    if (req.mode == "direct" && !req.target_spec.empty()) {
        // target_spec can be "ip:port|fp", "fp", or "ip:port"
        auto peers = get_peers_snapshot();
        std::vector<PeerEndpoint> targets;

        size_t bar = req.target_spec.find('|');
        if (bar != std::string::npos) {
            std::string hostport = req.target_spec.substr(0, bar);
            std::string fp = req.target_spec.substr(bar + 1);
            for (const auto& p : peers) {
                if (!fp.empty() && p.fingerprint == fp) { targets.push_back(p); break; }
            }
            if (targets.empty()) {
                size_t colon = hostport.rfind(':');
                if (colon != std::string::npos) {
                    PeerEndpoint ep;
                    ep.host = hostport.substr(0, colon);
                    ep.port = static_cast<uint16_t>(std::atoi(hostport.substr(colon + 1).c_str()));
                    ep.fingerprint = fp;
                    ep.name = ep.host + ":" + std::to_string(ep.port);
                    targets.push_back(ep);
                }
            }
        } else {
            for (const auto& p : peers) {
                if (p.fingerprint == req.target_spec ||
                    (p.host + ":" + std::to_string(p.port)) == req.target_spec) {
                    targets.push_back(p);
                    break;
                }
            }
        }

        if (!targets.empty()) {
            on_send_to_endpoints(targets, req.paths, IsWindowVisible(hwnd_) ? hwnd_ : nullptr);
            return;
        }
    }

    // Fallback: populate main window queue and bring window to front
    queued_paths_ = req.paths;
    status_text_ = "已从资源管理器加载 " + std::to_string(queued_paths_.size()) + " 项 — 请选择下方接收端或扫码发送";
    ShowWindow(hwnd_, SW_RESTORE);
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    start_lan_scan(true);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::on_qr_menu_command(int cmd) {
    std::string qr_text, err;
    bool ok = false;
    switch (cmd) {
        case IDM_QR_SCREEN:    ok = capture_qr_from_screen(hwnd_, qr_text, &err); break;
        case IDM_QR_WEBCAM:    ok = capture_qr_from_webcam(hwnd_, qr_text, &err); break;
        case IDM_QR_CLIPBOARD: ok = capture_qr_from_clipboard(hwnd_, qr_text, &err); break;
        case IDM_QR_FILE:      ok = capture_qr_from_image_file(hwnd_, qr_text, &err); break;
        case IDM_QR_TEXT:      ok = prompt_qr_text_dialog(hwnd_, qr_text); break;
    }
    if (ok) {
        on_qr_decoded(qr_text, {});
    } else if (!err.empty()) {
        MessageBoxW(hwnd_, utf8_to_wide(err).c_str(), L"扫码失败", MB_ICONWARNING);
    }
}

void MainWindow::on_qr_decoded(const std::string& qr_text, const std::vector<std::wstring>& override_paths) {
    std::string err;
    auto eps = parse_qr_payload(qr_text, &err);
    if (eps.empty()) {
        std::wstring msg = L"二维码内容不是有效的 MT 文件快传码:\n" + utf8_to_wide(err) +
                           L"\n\n识别内容: " + utf8_to_wide(qr_text.substr(0, 120));
        MessageBoxW(hwnd_, msg.c_str(), L"二维码格式错误", MB_ICONWARNING);
        return;
    }
    for (auto& e : eps) {
        if (!e.fingerprint.empty()) {
            e.pairing_code = compute_verification_code(identity_->fingerprint(), e.fingerprint);
        }
    }
    // Add primary QR peer into our live monitor so it also shows in right-click flyout / menu
    peer_monitor_.upsert_peer(eps[0], 180);
    status_text_ = "扫码成功: " + eps[0].name + " (" + eps[0].host + ":" + std::to_string(eps[0].port) +
                   ")  配对码: " + eps[0].pairing_code;
    InvalidateRect(hwnd_, nullptr, FALSE);

    const auto& paths = !override_paths.empty() ? override_paths : queued_paths_;
    if (!paths.empty()) {
        on_send_to_endpoints(eps, paths, IsWindowVisible(hwnd_) ? hwnd_ : nullptr);
    } else {
        int ans = MessageBoxW(hwnd_,
            (L"已识别接收端: " + utf8_to_wide(eps[0].name) +
             L"\n地址: " + utf8_to_wide(eps[0].host) + L":" + std::to_wstring(eps[0].port) +
             L"\n配对码: " + utf8_to_wide(eps[0].pairing_code) +
             L"\n\n是否立即选择文件发送？(点击「否」可拖入文件后再发)").c_str(),
            L"扫码成功", MB_YESNO | MB_ICONQUESTION);
        if (ans == IDYES) {
            on_pick_files_to_queue();
            if (!queued_paths_.empty()) on_send_to_endpoints(eps, queued_paths_, hwnd_);
        }
    }
}

void MainWindow::on_pairing_or_ip(const std::vector<std::wstring>& override_paths) {
    std::vector<PeerEndpoint> eps;
    if (!prompt_pairing_or_ip_dialog(hwnd_, identity_, get_peers_snapshot(), eps) || eps.empty()) {
        return;
    }
    const auto& paths = !override_paths.empty() ? override_paths : queued_paths_;
    if (!paths.empty()) {
        on_send_to_endpoints(eps, paths, IsWindowVisible(hwnd_) ? hwnd_ : nullptr);
    } else {
        // Add to list and ask whether to pick files
        {
            std::lock_guard<std::mutex> lk(peers_mtx_);
            peers_.insert(peers_.begin(), eps[0]);
        }
        status_text_ = "已添加目标设备: " + eps[0].name;
        InvalidateRect(hwnd_, nullptr, FALSE);
        on_pick_files_to_queue();
        if (!queued_paths_.empty()) on_send_to_endpoints(eps, queued_paths_, hwnd_);
    }
}

bool MainWindow::start_receiver(bool show_qr_after) {
    if (receiver_ && receiver_->is_running()) {
        if (show_qr_after) {
            show_receive_qr_dialog(hwnd_, receiver_->get_qr_payload(), device_name_,
                                   receiver_->listen_port(), identity_->fingerprint(), save_dir_);
        }
        return true;
    }

    receiver_ = std::make_unique<QuickTransferReceiver>(
        identity_, save_dir_, device_name_, "unknown", 0, true, true);

    receiver_->set_on_offer([this](const TransferOffer& offer) -> bool {
        // Permanent Whitelist: auto-accept immediately without blocking dialog!
        if (is_device_whitelisted(offer.sender_fingerprint)) {
            add_device_to_whitelist(offer.sender_fingerprint, offer.sender_name, offer.sender_device_type);
            {
                std::lock_guard<std::mutex> lk(auto_acc_mtx_);
                auto_accepted_ids_.insert(offer.transfer_id);
            }
            return true;
        }
        auto sync = std::make_shared<OfferPromptSync>();
        sync->offer = offer;
        auto* holder = new std::shared_ptr<OfferPromptSync>(sync);
        PostMessageW(hwnd_, WM_APP_RECV_OFFER, 0, reinterpret_cast<LPARAM>(holder));
        std::unique_lock<std::mutex> lk(sync->mtx);
        sync->cv.wait(lk, [&]() { return sync->answered; });
        return sync->accepted;
    });

    receiver_->set_on_complete([this](const ReceiveResult& res) {
        auto* heap_res = new ReceiveResult(res);
        PostMessageW(hwnd_, WM_APP_RECV_DONE, 0, reinterpret_cast<LPARAM>(heap_res));
    });

    std::string err;
    uint16_t port = receiver_->start(&err);
    if (port == 0) {
        receiver_.reset();
        if (show_qr_after) {
            MessageBoxW(hwnd_, utf8_to_wide("启动本机接收失败: " + err).c_str(), L"错误", MB_ICONERROR);
        }
        return false;
    }

    auto ips = get_preferred_lan_ipv4_addresses();
    std::string ip_str = ips.empty() ? "127.0.0.1" : ips[0];
    status_text_ = "本机接收已开启 (" + ip_str + ":" + std::to_string(port) + ", UDP " +
                   std::to_string(receiver_->udp_port()) + ") — MT 管理器可直接扫描发现本机";
    update_tray_tooltip();
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);

    if (show_qr_after) {
        show_receive_qr_dialog(hwnd_, receiver_->get_qr_payload(), device_name_,
                               port, identity_->fingerprint(), save_dir_);
    }
    return true;
}

void MainWindow::stop_receiver() {
    if (receiver_) {
        receiver_->stop();
        receiver_.reset();
    }
    status_text_ = "已关闭本机接收模式（手机 MT 管理器将无法扫描到本机）";
    update_tray_tooltip();
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::show_receive_menu(RECT btn_rect) {
    bool running = receiver_ && receiver_->is_running();
    HMENU m = CreatePopupMenu();
    if (running) {
        AppendMenuW(m, MF_STRING, IDM_RECV_SHOW_QR, L"📱 查看本机接收二维码");
    }
    AppendMenuW(m, MF_STRING, IDM_RECV_OPEN_DIR, L"📂 打开接收保存目录");
    AppendMenuW(m, MF_STRING, IDM_RECV_SETTINGS, L"⚙ 设置保存目录与永久白名单...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_RECV_TOGGLE, running ? L"⏹ 暂停本机接收" : L"▶ 开启本机接收");

    POINT pt{ btn_rect.left, btn_rect.bottom + 2 };
    ClientToScreen(hwnd_, &pt);
    int cmd = TrackPopupMenu(m, TPM_LEFTALIGN | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(m);

    if (cmd == IDM_RECV_SHOW_QR && running) {
        show_receive_qr_dialog(hwnd_, receiver_->get_qr_payload(), device_name_,
                               receiver_->listen_port(), identity_->fingerprint(), save_dir_);
    } else if (cmd == IDM_RECV_OPEN_DIR) {
        SHCreateDirectoryExW(nullptr, save_dir_.c_str(), nullptr);
        ShellExecuteW(hwnd_, L"open", save_dir_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == IDM_RECV_SETTINGS) {
        on_open_settings();
    } else if (cmd == IDM_RECV_TOGGLE) {
        if (running) {
            stop_receiver();
            set_auto_receive_enabled(false);
        } else {
            set_auto_receive_enabled(true);
            start_receiver(false);
        }
    }
}

void MainWindow::on_toggle_receive_mode() {
    if (receiver_ && receiver_->is_running()) {
        show_receive_qr_dialog(hwnd_, receiver_->get_qr_payload(), device_name_,
                               receiver_->listen_port(), identity_->fingerprint(), save_dir_);
    } else {
        set_auto_receive_enabled(true);
        start_receiver(false);
    }
}

void MainWindow::on_open_settings() {
    SettingsDialogCallbacks cb;
    cb.on_save_dir_changed = [this](const std::wstring& new_dir) {
        save_dir_ = new_dir;
        if (receiver_) receiver_->set_save_dir(new_dir);
        status_text_ = "已更改接收保存目录: " + wide_to_utf8(new_dir);
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    };
    cb.on_auto_receive_changed = [this](bool en) {
        if (en && (!receiver_ || !receiver_->is_running())) {
            start_receiver(false);
        }
    };
    cb.on_direct_takeover_changed = [this](bool en) {
        status_text_ = en
            ? "已启用「右键直接动态接管浮窗」模式"
            : "已切换为「右键级联子菜单」模式";
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    };
    cb.on_whitelist_changed = [this]() {
        reload_whitelist_cache();
        status_text_ = "已更新永久接收白名单（当前 " + std::to_string(whitelisted_fps_.size()) + " 台设备）";
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    };
    cb.get_online_peers = [this]() {
        return get_peers_snapshot();
    };
    show_settings_dialog(IsWindowVisible(hwnd_) ? hwnd_ : nullptr, cb);
    reload_whitelist_cache();
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::on_toggle_shell_extension() {
    bool installed = is_shell_extension_registered();
    if (installed) {
        int ans = MessageBoxW(hwnd_,
            L"当前已安装 Windows 文件资源管理器右键菜单「MT 文件快传」。\n是否卸载右键菜单集成？",
            L"资源管理器右键菜单", MB_YESNO | MB_ICONQUESTION);
        if (ans == IDYES) {
            unregister_shell_extension();
            status_text_ = "已卸载文件资源管理器右键菜单";
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    } else {
        std::wstring dir = get_executable_dir();
        std::wstring dll = dir + L"\\MTQuickTransferShellExt.dll";
        std::wstring exe = dir + L"\\MTQuickTransfer.exe";
        std::string err;
        if (register_shell_extension(dll, exe, &err)) {
            status_text_ = "✔ 已集成到资源管理器右键菜单！(无需管理员权限；Win11 请在右键或「显示更多选项」中查看)";
            MessageBoxW(hwnd_,
                L"✔ 成功集成到 Windows 文件资源管理器右键菜单！\n\n"
                L"现在您可以在任意单文件、多文件或文件夹上右键：\n"
                L"选择「MT 文件快传 ▶」即可直接选择局域网在线的 MT 管理器 / Python 接收端发送！\n\n"
                L"(Windows 11 默认折叠菜单请点击「显示更多选项」或按 Shift+F10 查看动态设备子菜单)",
                L"安装成功", MB_ICONINFORMATION);
        } else {
            MessageBoxW(hwnd_, utf8_to_wide("安装右键菜单失败:\n" + err).c_str(), L"安装失败", MB_ICONERROR);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::on_pick_files_to_queue() {
    std::vector<wchar_t> buf(65536, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = L"选择要发送的文件 (支持多选)";
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return;

    const wchar_t* p = buf.data();
    std::wstring dir = p;
    p += dir.size() + 1;
    if (*p == L'\0') {
        if (std::find(queued_paths_.begin(), queued_paths_.end(), dir) == queued_paths_.end())
            queued_paths_.push_back(dir);
    } else {
        while (*p != L'\0') {
            std::wstring full = dir + L"\\" + p;
            if (std::find(queued_paths_.begin(), queued_paths_.end(), full) == queued_paths_.end())
                queued_paths_.push_back(std::move(full));
            p += wcslen(p) + 1;
        }
    }
    status_text_ = "待发送队列: " + std::to_string(queued_paths_.size()) + " 项";
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::on_pick_folder_to_queue() {
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) && dlg) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(L"选择要发送的文件夹 (支持多选)");
        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItemArray* items = nullptr;
            if (SUCCEEDED(dlg->GetResults(&items)) && items) {
                DWORD count = 0;
                items->GetCount(&count);
                for (DWORD i = 0; i < count; ++i) {
                    IShellItem* it = nullptr;
                    if (SUCCEEDED(items->GetItemAt(i, &it)) && it) {
                        PWSTR psz = nullptr;
                        if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                            std::wstring full = psz;
                            CoTaskMemFree(psz);
                            if (std::find(queued_paths_.begin(), queued_paths_.end(), full) == queued_paths_.end())
                                queued_paths_.push_back(std::move(full));
                        }
                        it->Release();
                    }
                }
                items->Release();
            }
        }
        dlg->Release();
    }
    status_text_ = "待发送队列: " + std::to_string(queued_paths_.size()) + " 项";
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::on_send_to_endpoints(const std::vector<PeerEndpoint>& endpoints,
                                      const std::vector<std::wstring>& paths,
                                      HWND parent) {
    if (endpoints.empty() || paths.empty()) return;
    SendResult res = run_send_files_dialog(parent, identity_, device_name_, endpoints, paths);
    if (res.ok) {
        status_text_ = "✔ 发送成功 -> " + res.peer_name + " (" + std::to_string(res.entry_count) +
                       " 项, " + format_bytes(res.total_bytes) + ", 配对码 " + res.verification_code + ")";
    } else {
        status_text_ = "✖ 发送未完成: " + res.error;
    }
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::on_send_text_to_endpoints(const std::vector<PeerEndpoint>& endpoints, HWND parent) {
    if (endpoints.empty()) return;
    std::string text, syntax;
    if (!prompt_send_text_dialog(parent ? parent : hwnd_, text, syntax)) return;
    SendResult res = run_send_text_dialog(parent, identity_, device_name_, endpoints, text, syntax);
    if (res.ok) {
        status_text_ = "✔ 文本发送成功 -> " + res.peer_name + " (配对码 " + res.verification_code + ")";
    } else {
        status_text_ = "✖ 文本发送失败: " + res.error;
    }
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::show_drop_target_picker(HWND anchor, POINT screen_pt, const std::vector<std::wstring>* drop_paths) {
    auto peers = get_peers_snapshot();
    HMENU m = CreatePopupMenu();

    if (!drop_paths) {
        AppendMenuW(m, MF_STRING | (!has_pinned_ ? MF_CHECKED : 0), 9001, L"拖放时弹窗选择接收端");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }

    if (peers.empty()) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"(暂无在线接收端 — 点击下方重新扫描)");
    } else {
        for (size_t i = 0; i < peers.size() && i < 20; ++i) {
            const auto& p = peers[i];
            std::wstring label = utf8_to_wide(p.name) + L"  [" + utf8_to_wide(p.host) + L":" +
                                 std::to_wstring(p.port) + L"]";
            if (!p.pairing_code.empty()) label += L"  (" + utf8_to_wide(p.pairing_code) + L")";
            UINT flags = MF_STRING;
            if (!drop_paths && has_pinned_ && p.fingerprint == pinned_fp_) flags |= MF_CHECKED;
            AppendMenuW(m, flags, 100 + i, label.c_str());
        }
    }

    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 9002, L"📷 框选屏幕扫码发送...");
    AppendMenuW(m, MF_STRING, 9003, L"🔢 输入配对码 / IP 发送...");
    AppendMenuW(m, MF_STRING, 9004, L"🔄 立即刷新在线设备");

    SetForegroundWindow(anchor);
    int cmd = TrackPopupMenu(m, TPM_LEFTALIGN | TPM_RETURNCMD, screen_pt.x, screen_pt.y, 0, anchor, nullptr);
    DestroyMenu(m);

    if (cmd >= 100 && cmd < 100 + static_cast<int>(peers.size())) {
        const auto& chosen = peers[cmd - 100];
        if (drop_paths) {
            on_send_to_endpoints({ chosen }, *drop_paths, anchor);
        } else {
            has_pinned_ = true;
            pinned_fp_ = chosen.fingerprint;
            pinned_peer_ = chosen;
            drop_window_.set_target_label(chosen.name + " (" + chosen.host + ")", true);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    } else if (cmd == 9001) {
        has_pinned_ = false;
        pinned_fp_.clear();
        drop_window_.set_target_label("拖放时自动选择接收端", false);
        InvalidateRect(hwnd_, nullptr, FALSE);
    } else if (cmd == 9002) {
        std::string qr, err;
        if (capture_qr_from_screen(anchor, qr, &err)) {
            on_qr_decoded(qr, drop_paths ? *drop_paths : std::vector<std::wstring>{});
        } else if (!err.empty()) {
            MessageBoxW(anchor, utf8_to_wide(err).c_str(), L"扫码失败", MB_ICONWARNING);
        }
    } else if (cmd == 9003) {
        on_pairing_or_ip(drop_paths ? *drop_paths : std::vector<std::wstring>{});
    } else if (cmd == 9004) {
        start_lan_scan(false);
    }
}

void MainWindow::show_peer_context_menu(size_t index, POINT screen_pt) {
    auto peers = get_peers_snapshot();
    if (index >= peers.size()) return;
    const auto& p = peers[index];

    HMENU m = CreatePopupMenu();
    if (!queued_paths_.empty()) {
        std::wstring lbl = L"立即发送已选的 " + std::to_wstring(queued_paths_.size()) + L" 项";
        AppendMenuW(m, MF_STRING, IDM_PEER_SEND_QUEUED, lbl.c_str());
    }
    AppendMenuW(m, MF_STRING, IDM_PEER_SEND_FILES, L"选择文件发送...");
    AppendMenuW(m, MF_STRING, IDM_PEER_SEND_FOLDER, L"选择文件夹发送...");
    AppendMenuW(m, MF_STRING, IDM_PEER_SEND_TEXT, L"发送文本 / 剪贴板...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    bool is_pin = has_pinned_ && p.fingerprint == pinned_fp_;
    AppendMenuW(m, MF_STRING | (is_pin ? MF_CHECKED : 0), IDM_PEER_SET_DEFAULT, L"设为悬浮拖放窗默认目标");
    bool is_wl = is_valid_fingerprint(p.fingerprint) && whitelisted_fps_.count(p.fingerprint) > 0;
    if (is_valid_fingerprint(p.fingerprint)) {
        AppendMenuW(m, MF_STRING | (is_wl ? MF_CHECKED : 0), IDM_PEER_WHITELIST,
                    is_wl ? L"已加入永久接收白名单 (点击移出)" : L"⭐ 加入永久接收白名单 (自动接收)");
    }
    AppendMenuW(m, MF_STRING, IDM_PEER_COPY_ADDR, L"复制 IP:端口");

    int cmd = TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD, screen_pt.x, screen_pt.y, 0, hwnd_, nullptr);
    DestroyMenu(m);

    if (cmd == IDM_PEER_SEND_QUEUED) {
        on_send_to_endpoints({ p }, queued_paths_, hwnd_);
    } else if (cmd == IDM_PEER_SEND_FILES) {
        size_t before = queued_paths_.size();
        on_pick_files_to_queue();
        if (queued_paths_.size() > before || !queued_paths_.empty()) {
            on_send_to_endpoints({ p }, queued_paths_, hwnd_);
        }
    } else if (cmd == IDM_PEER_SEND_FOLDER) {
        size_t before = queued_paths_.size();
        on_pick_folder_to_queue();
        if (queued_paths_.size() > before || !queued_paths_.empty()) {
            on_send_to_endpoints({ p }, queued_paths_, hwnd_);
        }
    } else if (cmd == IDM_PEER_SEND_TEXT) {
        on_send_text_to_endpoints({ p }, hwnd_);
    } else if (cmd == IDM_PEER_SET_DEFAULT) {
        if (is_pin) {
            has_pinned_ = false;
            pinned_fp_.clear();
            drop_window_.set_target_label("拖放时自动选择接收端", false);
        } else {
            has_pinned_ = true;
            pinned_fp_ = p.fingerprint;
            pinned_peer_ = p;
            drop_window_.set_target_label(p.name + " (" + p.host + ")", true);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    } else if (cmd == IDM_PEER_WHITELIST) {
        if (is_wl) {
            remove_device_from_whitelist(p.fingerprint);
            status_text_ = "已将「" + p.name + "」移出永久接收白名单";
        } else {
            add_device_to_whitelist(p.fingerprint, p.name, p.device_type);
            status_text_ = "✔ 已将「" + p.name + "」加入永久接收白名单（以后自动接收）";
        }
        reload_whitelist_cache();
        InvalidateRect(hwnd_, nullptr, FALSE);
    } else if (cmd == IDM_PEER_COPY_ADDR) {
        std::wstring addr = utf8_to_wide(p.host + ":" + std::to_string(p.port));
        if (OpenClipboard(hwnd_)) {
            EmptyClipboard();
            HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (addr.size() + 1) * sizeof(wchar_t));
            if (hg) {
                memcpy(GlobalLock(hg), addr.c_str(), (addr.size() + 1) * sizeof(wchar_t));
                GlobalUnlock(hg);
                SetClipboardData(CF_UNICODETEXT, hg);
            }
            CloseClipboard();
        }
    }
}

void MainWindow::on_toolbar_click(int btn_id, RECT btn_rect) {
    switch (btn_id) {
        case BTN_SCAN:
            start_lan_scan(false);
            break;
        case BTN_QR: {
            HMENU m = CreatePopupMenu();
            AppendMenuW(m, MF_STRING, IDM_QR_SCREEN, L"✂ 框选屏幕二维码 (推荐)");
            AppendMenuW(m, MF_STRING, IDM_QR_WEBCAM, L"📷 摄像头实时扫码");
            AppendMenuW(m, MF_STRING, IDM_QR_CLIPBOARD, L"📋 识别剪贴板图片 / 文本");
            AppendMenuW(m, MF_STRING, IDM_QR_FILE, L"🖼 从图片文件识别二维码...");
            AppendMenuW(m, MF_STRING, IDM_QR_TEXT, L"📝 粘贴 mtquick:1 二维码文本...");
            POINT pt{ btn_rect.left, btn_rect.bottom + 2 };
            ClientToScreen(hwnd_, &pt);
            int cmd = TrackPopupMenu(m, TPM_LEFTALIGN | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd_, nullptr);
            DestroyMenu(m);
            if (cmd) on_qr_menu_command(cmd);
            break;
        }
        case BTN_PAIR:
            on_pairing_or_ip({});
            break;
        case BTN_DROPWIN:
            drop_window_.show(!drop_window_.is_visible());
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case BTN_RECV:
            show_receive_menu(btn_rect);
            break;
        case BTN_SETTINGS:
            on_open_settings();
            break;
        case BTN_SHELL:
            on_toggle_shell_extension();
            break;
        case BTN_ADD_FILES:
            on_pick_files_to_queue();
            break;
        case BTN_ADD_FOLDER:
            on_pick_folder_to_queue();
            break;
        case BTN_SEND_TEXT: {
            auto peers = get_peers_snapshot();
            if (selected_peer_ >= 0 && static_cast<size_t>(selected_peer_) < peers.size()) {
                on_send_text_to_endpoints({ peers[selected_peer_] }, hwnd_);
            } else if (peers.size() == 1) {
                on_send_text_to_endpoints({ peers[0] }, hwnd_);
            } else {
                std::vector<PeerEndpoint> eps;
                if (prompt_pairing_or_ip_dialog(hwnd_, identity_, peers, eps) && !eps.empty()) {
                    on_send_text_to_endpoints(eps, hwnd_);
                }
            }
            break;
        }
        case BTN_CLEAR_Q:
            queued_paths_.clear();
            status_text_ = "已清空待发送队列";
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
    }
}

void MainWindow::layout_rects() {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    int dpi = get_window_dpi(hwnd_);

    int pad = scale_dpi(16, dpi);
    int top = scale_dpi(12, dpi);
    int bh = scale_dpi(34, dpi);
    int gap = scale_dpi(8, dpi);

    // Top Fluent command bar
    toolbar_btns_.clear();
    struct Def { int id; std::wstring lbl; int w; bool accent; bool active; };
    bool shell_on = is_shell_extension_registered();
    bool recv_on = receiver_ && receiver_->is_running();
    bool drop_on = drop_window_.is_visible();

    std::vector<Def> defs = {
        { BTN_SCAN,     scanning_.load() ? L"扫描中..." : L"🔄 扫描局域网", 104, true,  false },
        { BTN_QR,       L"📷 扫码发送 ▾",                                   106, false, false },
        { BTN_PAIR,     L"🔢 配对码/IP",                                    98,  false, false },
        { BTN_DROPWIN,  drop_on ? L"🪟 悬浮窗 ●" : L"🪟 悬浮窗",            86,  false, drop_on },
        { BTN_RECV,     recv_on ? L"📥 接收中 ● ▾" : L"📥 本机接收 ▾",      106, false, recv_on },
        { BTN_SETTINGS, L"⚙ 设置与白名单",                                 114, false, false },
        { BTN_SHELL,    shell_on ? L"🧩 右键 ✓" : L"🧩 安装右键",           86,  false, shell_on },
    };
    int bx = pad;
    int by = top;
    for (const auto& d : defs) {
        int bw = scale_dpi(d.w, dpi);
        if (bx + bw > cw - pad && bx > pad) {
            bx = pad;
            by += bh + scale_dpi(6, dpi);
        }
        toolbar_btns_.push_back({ d.id, { bx, by, bx + bw, by + bh }, d.lbl, d.accent, d.active });
        bx += bw + gap;
    }

    int after_bar = by + bh + scale_dpi(14, dpi);

    // Drag & Drop Zone
    int dz_h = scale_dpi(126, dpi);
    drop_zone_rect_ = { pad, after_bar, cw - pad, after_bar + dz_h };

    // Inline buttons at bottom of drop zone
    queue_btns_.clear();
    int qbh = scale_dpi(28, dpi);
    int qby = drop_zone_rect_.bottom - qbh - scale_dpi(10, dpi);
    int qbx = drop_zone_rect_.left + scale_dpi(14, dpi);
    struct QDef { int id; std::wstring lbl; int w; };
    std::vector<QDef> qdefs = {
        { BTN_ADD_FILES,  L"+ 选择文件",   92 },
        { BTN_ADD_FOLDER, L"+ 选择文件夹", 104 },
        { BTN_SEND_TEXT,  L"📝 发送文本",  96 },
    };
    if (!queued_paths_.empty()) {
        qdefs.push_back({ BTN_CLEAR_Q, L"清空队列", 80 });
    }
    for (const auto& q : qdefs) {
        int qw = scale_dpi(q.w, dpi);
        queue_btns_.push_back({ q.id, { qbx, qby, qbx + qw, qby + qbh }, q.lbl, false, false });
        qbx += qw + scale_dpi(8, dpi);
    }

    // Online Peers List Area
    int status_h = scale_dpi(30, dpi);
    int list_top = drop_zone_rect_.bottom + scale_dpi(38, dpi);
    peers_area_rect_ = { pad, list_top, cw - pad, std::max(list_top + 40, ch - status_h - scale_dpi(10, dpi)) };

    peer_cards_.clear();
    auto peers = get_peers_snapshot();
    int card_h = scale_dpi(66, dpi);
    int card_gap = scale_dpi(8, dpi);
    int cy = peers_area_rect_.top - scroll_offset_;
    for (size_t i = 0; i < peers.size(); ++i) {
        RECT cr{ peers_area_rect_.left, cy, peers_area_rect_.right, cy + card_h };
        RECT sbtn{ cr.right - scale_dpi(96, dpi), cr.top + scale_dpi(16, dpi),
                   cr.right - scale_dpi(14, dpi), cr.bottom - scale_dpi(16, dpi) };
        peer_cards_.push_back({ i, cr, sbtn });
        cy += card_h + card_gap;
    }
}

void MainWindow::paint() {
    layout_rects();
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

    HBRUSH bg = CreateSolidBrush(pal.bg);
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    SetBkMode(mem, TRANSPARENT);
    HFONT f_ui    = create_ui_font(9, dpi, false);
    HFONT f_bold  = create_ui_font(10, dpi, true);
    HFONT f_title = create_ui_font(11, dpi, true);
    HFONT f_small = create_ui_font(8, dpi, false);
    HFONT f_mono  = create_ui_font(11, dpi, true, true);

    auto draw_pill_btn = [&](const ButtonRect& b, HFONT font) {
        bool hov = (hover_btn_id_ == b.id);
        COLORREF fill = b.accent ? (hov ? pal.accent_hover : pal.accent)
                                 : (hov ? pal.surface_selected : (b.active ? pal.drop_bg : pal.surface));
        COLORREF stroke = b.accent ? pal.accent : (b.active || hov ? pal.border_accent : pal.border);
        COLORREF fg = b.accent ? pal.accent_text : (b.active ? pal.accent : pal.text_primary);

        HBRUSH br = CreateSolidBrush(fill);
        HPEN pen = CreatePen(PS_SOLID, 1, stroke);
        HGDIOBJ ob = SelectObject(mem, br);
        HGDIOBJ op = SelectObject(mem, pen);
        RoundRect(mem, b.rect.left, b.rect.top, b.rect.right, b.rect.bottom, scale_dpi(8, dpi), scale_dpi(8, dpi));
        SelectObject(mem, ob);
        SelectObject(mem, op);
        DeleteObject(br);
        DeleteObject(pen);

        SelectObject(mem, font);
        SetTextColor(mem, fg);
        RECT tr = b.rect;
        DrawTextW(mem, b.label.c_str(), static_cast<int>(b.label.size()), &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    };

    HGDIOBJ of0 = SelectObject(mem, f_ui);

    // 1. Toolbar buttons
    for (const auto& b : toolbar_btns_) draw_pill_btn(b, f_ui);

    // 2. Drag & Drop Zone Card
    {
        HBRUSH br = CreateSolidBrush(drag_over_zone_ ? pal.drop_active : pal.drop_bg);
        HPEN pen = CreatePen(drag_over_zone_ ? PS_SOLID : PS_DASH, drag_over_zone_ ? 2 : 1,
                             drag_over_zone_ ? pal.accent : pal.border_accent);
        HGDIOBJ ob = SelectObject(mem, br);
        HGDIOBJ op = SelectObject(mem, pen);
        RoundRect(mem, drop_zone_rect_.left, drop_zone_rect_.top, drop_zone_rect_.right, drop_zone_rect_.bottom,
                  scale_dpi(12, dpi), scale_dpi(12, dpi));
        SelectObject(mem, ob);
        SelectObject(mem, op);
        DeleteObject(br);
        DeleteObject(pen);

        SelectObject(mem, f_title);
        SetTextColor(mem, drag_over_zone_ ? pal.accent : pal.text_primary);
        RECT rt1{ drop_zone_rect_.left + scale_dpi(16, dpi), drop_zone_rect_.top + scale_dpi(14, dpi),
                  drop_zone_rect_.right - scale_dpi(16, dpi), drop_zone_rect_.top + scale_dpi(42, dpi) };
        std::wstring main_txt;
        if (drag_over_zone_) {
            main_txt = L"松开即可添加到发送队列（也可直接拖到下方设备卡片上立即发送）";
        } else if (queued_paths_.empty()) {
            main_txt = L"将文件或文件夹拖放到此处（支持多选，或直接拖到下方在线设备）";
        } else {
            main_txt = L"已准备发送 " + std::to_wstring(queued_paths_.size()) + L" 项：";
            for (size_t i = 0; i < std::min<size_t>(queued_paths_.size(), 3); ++i) {
                if (i > 0) main_txt += L"、";
                main_txt += path_basename(queued_paths_[i]);
            }
            if (queued_paths_.size() > 3) main_txt += L" 等";
        }
        DrawTextW(mem, main_txt.c_str(), static_cast<int>(main_txt.size()), &rt1,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        SelectObject(mem, f_small);
        SetTextColor(mem, pal.text_secondary);
        RECT rt2{ drop_zone_rect_.left + scale_dpi(16, dpi), drop_zone_rect_.top + scale_dpi(44, dpi),
                  drop_zone_rect_.right - scale_dpi(16, dpi), drop_zone_rect_.top + scale_dpi(66, dpi) };
        std::wstring recv_info;
        if (receiver_ && receiver_->is_running()) {
            auto ips = get_preferred_lan_ipv4_addresses();
            std::wstring ip_w = utf8_to_wide(ips.empty() ? "127.0.0.1" : ips[0]);
            recv_info = L"● 本机接收已开启 (" + ip_w + L":" + std::to_wstring(receiver_->listen_port()) +
                        L")  •  保存目录: " + save_dir_ +
                        L"  •  永久白名单: " + std::to_wstring(whitelisted_fps_.size()) + L" 台";
        } else {
            recv_info = L"○ 本机接收已暂停（点击上方「本机接收」开启后手机 MT 管理器可扫描本机）  •  保存目录: " + save_dir_;
        }
        DrawTextW(mem, recv_info.c_str(), static_cast<int>(recv_info.size()),
                  &rt2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        for (const auto& qb : queue_btns_) draw_pill_btn(qb, f_small);
    }

    // 3. Section Header for Online LAN Devices
    auto peers = get_peers_snapshot();
    {
        SelectObject(mem, f_bold);
        SetTextColor(mem, pal.text_primary);
        RECT rh{ drop_zone_rect_.left, drop_zone_rect_.bottom + scale_dpi(12, dpi),
                 drop_zone_rect_.right, drop_zone_rect_.bottom + scale_dpi(34, dpi) };
        std::wstring title = L"局域网在线接收端 (" + std::to_wstring(peers.size()) +
                             L")   —   MT 管理器 / Python 接收端";
        DrawTextW(mem, title.c_str(), static_cast<int>(title.size()), &rh, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }

    // 4. Online Devices List (clipped to peers_area_rect_)
    SaveDC(mem);
    IntersectClipRect(mem, peers_area_rect_.left, peers_area_rect_.top, peers_area_rect_.right, peers_area_rect_.bottom);

    if (peers.empty()) {
        HBRUSH eb = CreateSolidBrush(pal.surface);
        HPEN ep = CreatePen(PS_SOLID, 1, pal.border);
        HGDIOBJ ob = SelectObject(mem, eb);
        HGDIOBJ op = SelectObject(mem, ep);
        RoundRect(mem, peers_area_rect_.left, peers_area_rect_.top,
                  peers_area_rect_.right, peers_area_rect_.top + scale_dpi(96, dpi),
                  scale_dpi(10, dpi), scale_dpi(10, dpi));
        SelectObject(mem, ob);
        SelectObject(mem, op);
        DeleteObject(eb);
        DeleteObject(ep);

        SelectObject(mem, f_ui);
        SetTextColor(mem, pal.text_secondary);
        RECT er{ peers_area_rect_.left + 16, peers_area_rect_.top + 16,
                 peers_area_rect_.right - 16, peers_area_rect_.top + scale_dpi(84, dpi) };
        DrawTextW(mem,
            scanning_.load()
                ? L"正在扫描局域网在线的 MT 管理器与 Python 接收端，请稍候..."
                : L"暂未发现局域网在线接收端。\n请确认手机 MT 管理器已打开「文件快传 -> 接收」且在同一 Wi-Fi 下，\n或点击上方「📷 扫码发送」/「🔢 配对码 / IP」直接连接。",
            -1, &er, DT_CENTER | DT_WORDBREAK);
    } else {
        for (const auto& card : peer_cards_) {
            if (card.card_rect.bottom < peers_area_rect_.top || card.card_rect.top > peers_area_rect_.bottom) continue;
            const auto& p = peers[card.peer_index];
            int idx = static_cast<int>(card.peer_index);
            bool sel = (idx == selected_peer_);
            bool hov = (idx == hover_peer_idx_);
            bool ddrop = (idx == drag_over_peer_);
            bool is_pin = has_pinned_ && !pinned_fp_.empty() && p.fingerprint == pinned_fp_;

            COLORREF fill = ddrop ? pal.drop_active : (sel ? pal.surface_selected : (hov ? pal.surface_hover : pal.surface));
            COLORREF stroke = (ddrop || sel) ? pal.accent : pal.border;
            HBRUSH cb = CreateSolidBrush(fill);
            HPEN cp = CreatePen(PS_SOLID, ddrop ? 2 : 1, stroke);
            HGDIOBJ ob = SelectObject(mem, cb);
            HGDIOBJ op = SelectObject(mem, cp);
            RoundRect(mem, card.card_rect.left, card.card_rect.top, card.card_rect.right, card.card_rect.bottom,
                      scale_dpi(10, dpi), scale_dpi(10, dpi));
            SelectObject(mem, ob);
            SelectObject(mem, op);
            DeleteObject(cb);
            DeleteObject(cp);

            // Device badge icon circle
            int icon_sz = scale_dpi(40, dpi);
            int ix = card.card_rect.left + scale_dpi(14, dpi);
            int iy = card.card_rect.top + (card.card_rect.bottom - card.card_rect.top - icon_sz) / 2;
            RECT ir{ ix, iy, ix + icon_sz, iy + icon_sz };
            HBRUSH ib = CreateSolidBrush(pal.drop_bg);
            HPEN ip = CreatePen(PS_SOLID, 1, pal.border);
            HGDIOBJ oib = SelectObject(mem, ib);
            HGDIOBJ oip = SelectObject(mem, ip);
            Ellipse(mem, ir.left, ir.top, ir.right, ir.bottom);
            SelectObject(mem, oib);
            SelectObject(mem, oip);
            DeleteObject(ib);
            DeleteObject(ip);

            SelectObject(mem, f_title);
            SetTextColor(mem, pal.accent);
            const wchar_t* glyph = (p.device_type == "phone") ? L"📱" : (p.device_type == "tablet" ? L"📲" : L"💻");
            DrawTextW(mem, glyph, -1, &ir, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            // Device Name + Address
            int tx = ir.right + scale_dpi(12, dpi);
            int sas_w = scale_dpi(116, dpi);
            int sas_x = card.send_btn_rect.left - sas_w - scale_dpi(12, dpi);

            SelectObject(mem, f_bold);
            SetTextColor(mem, pal.text_primary);
            bool is_wl = !p.fingerprint.empty() && whitelisted_fps_.count(p.fingerprint) > 0;
            std::wstring wname = utf8_to_wide(p.name) +
                                 (is_wl ? L"  [白名单]" : L"") +
                                 (is_pin ? L"  [悬浮默认]" : L"");
            RECT rname{ tx, card.card_rect.top + scale_dpi(10, dpi), sas_x - 8, card.card_rect.top + scale_dpi(34, dpi) };
            DrawTextW(mem, wname.c_str(), static_cast<int>(wname.size()), &rname,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            SelectObject(mem, f_small);
            SetTextColor(mem, pal.text_secondary);
            std::wstring wsub = utf8_to_wide(p.host + ":" + std::to_string(p.port) + "   •   发现方式: " + p.source);
            RECT rsub{ tx, card.card_rect.top + scale_dpi(36, dpi), sas_x - 8, card.card_rect.bottom - scale_dpi(8, dpi) };
            DrawTextW(mem, wsub.c_str(), static_cast<int>(wsub.size()), &rsub,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            // 6-digit SAS Pairing Code Badge
            if (!p.pairing_code.empty()) {
                RECT rsas{ sas_x, card.card_rect.top + scale_dpi(14, dpi), sas_x + sas_w, card.card_rect.bottom - scale_dpi(14, dpi) };
                HBRUSH sb = CreateSolidBrush(pal.drop_bg);
                HPEN sp = CreatePen(PS_SOLID, 1, pal.border);
                HGDIOBJ osb = SelectObject(mem, sb);
                HGDIOBJ osp = SelectObject(mem, sp);
                RoundRect(mem, rsas.left, rsas.top, rsas.right, rsas.bottom, scale_dpi(6, dpi), scale_dpi(6, dpi));
                SelectObject(mem, osb);
                SelectObject(mem, osp);
                DeleteObject(sb);
                DeleteObject(sp);

                SelectObject(mem, f_small);
                SetTextColor(mem, pal.text_secondary);
                RECT rsl{ rsas.left, rsas.top + 1, rsas.right, rsas.top + scale_dpi(14, dpi) };
                DrawTextW(mem, L"配对码", -1, &rsl, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                SelectObject(mem, f_mono);
                SetTextColor(mem, pal.accent);
                RECT rsv{ rsas.left, rsas.top + scale_dpi(13, dpi), rsas.right, rsas.bottom - 1 };
                std::wstring wc = utf8_to_wide(p.pairing_code);
                DrawTextW(mem, wc.c_str(), static_cast<int>(wc.size()), &rsv, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }

            // Right-side Fluent Send Button
            bool btn_hov = hov && hover_peer_send_;
            HBRUSH sb2 = CreateSolidBrush(btn_hov ? pal.accent_hover : pal.accent);
            HPEN sp2 = CreatePen(PS_SOLID, 1, pal.accent);
            HGDIOBJ osb2 = SelectObject(mem, sb2);
            HGDIOBJ osp2 = SelectObject(mem, sp2);
            RoundRect(mem, card.send_btn_rect.left, card.send_btn_rect.top,
                      card.send_btn_rect.right, card.send_btn_rect.bottom,
                      scale_dpi(7, dpi), scale_dpi(7, dpi));
            SelectObject(mem, osb2);
            SelectObject(mem, osp2);
            DeleteObject(sb2);
            DeleteObject(sp2);

            SelectObject(mem, f_ui);
            SetTextColor(mem, pal.accent_text);
            RECT rbt = card.send_btn_rect;
            DrawTextW(mem, ddrop ? L"松开发送" : L"发送", -1, &rbt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }
    RestoreDC(mem, -1);

    // 5. Bottom Status Bar
    int status_h = scale_dpi(30, dpi);
    RECT sbar{ 0, ch - status_h, cw, ch };
    HBRUSH sbg = CreateSolidBrush(pal.surface);
    FillRect(mem, &sbar, sbg);
    DeleteObject(sbg);
    HPEN top_line = CreatePen(PS_SOLID, 1, pal.border);
    HGDIOBJ opl = SelectObject(mem, top_line);
    MoveToEx(mem, 0, sbar.top, nullptr);
    LineTo(mem, cw, sbar.top);
    SelectObject(mem, opl);
    DeleteObject(top_line);

    SelectObject(mem, f_small);
    SetTextColor(mem, pal.text_secondary);
    RECT stxt{ scale_dpi(14, dpi), sbar.top, cw - scale_dpi(14, dpi), sbar.bottom };
    std::wstring wstatus = utf8_to_wide(status_text_);
    DrawTextW(mem, wstatus.c_str(), static_cast<int>(wstatus.size()), &stxt,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    SelectObject(mem, of0);
    DeleteObject(f_ui);
    DeleteObject(f_bold);
    DeleteObject(f_title);
    DeleteObject(f_small);
    DeleteObject(f_mono);

    BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, obuf);
    DeleteObject(hbuf);
    DeleteDC(mem);
    EndPaint(hwnd_, &ps);
}

void MainWindow::refresh_theme() {
    apply_fluent_window_style(hwnd_, is_system_dark_mode(), false);
    drop_window_.refresh_theme();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

LRESULT CALLBACK MainWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handle_msg(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT MainWindow::handle_msg(UINT msg, WPARAM wp, LPARAM lp) {
    if (wm_taskbar_created_ != 0 && msg == wm_taskbar_created_) {
        init_tray();
        update_tray_tooltip();
        return 0;
    }
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paint();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
            int dpi = get_window_dpi(hwnd_);
            mm->ptMinTrackSize.x = scale_dpi(640, dpi);
            mm->ptMinTrackSize.y = scale_dpi(460, dpi);
            return 0;
        }
        case WM_TIMER:
            if (wp == TIMER_BG_SCAN) {
                start_lan_scan(true);
            } else if (wp == TIMER_PROMOTE_TRAY) {
                KillTimer(hwnd_, TIMER_PROMOTE_TRAY);
                promote_windows11_tray_icon();
            }
            return 0;
        case WM_APP_PEERS_UPDATED: {
            auto* heap_peers = reinterpret_cast<std::vector<PeerEndpoint>*>(lp);
            bool silent = (wp != 0);
            if (heap_peers) {
                size_t n = heap_peers->size();
                update_peers_list(std::move(*heap_peers));
                delete heap_peers;
                if (!silent) {
                    status_text_ = n > 0
                        ? ("扫描完成：发现 " + std::to_string(n) + " 台局域网在线接收端")
                        : "扫描完成：暂未发现局域网在线接收端（可使用「扫码」或「配对码/IP」直连）";
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return 0;
        }
        case WM_APP_IPC_SEND: {
            auto* req = reinterpret_cast<IpcSendRequest*>(lp);
            if (req) {
                handle_external_send_request(*req);
                delete req;
            }
            return 0;
        }
        case WM_APP_IPC_SHOW_MAIN:
            ShowWindow(hwnd_, SW_RESTORE);
            ShowWindow(hwnd_, SW_SHOW);
            SetForegroundWindow(hwnd_);
            return 0;
        case WM_APP_IPC_SHOW_DROP:
            drop_window_.show(true);
            return 0;
        case WM_APP_IPC_RESCAN:
            start_lan_scan(false);
            return 0;
        case WM_APP_RECV_OFFER: {
            auto* holder = reinterpret_cast<std::shared_ptr<OfferPromptSync>*>(lp);
            if (holder && *holder) {
                auto sync = *holder;
                delete holder;
                bool trust_perm = false;
                bool ok = show_incoming_offer_dialog(hwnd_, sync->offer, save_dir_, &trust_perm);
                if (ok && trust_perm && is_valid_fingerprint(sync->offer.sender_fingerprint)) {
                    add_device_to_whitelist(sync->offer.sender_fingerprint,
                                            sync->offer.sender_name,
                                            sync->offer.sender_device_type);
                    reload_whitelist_cache();
                    status_text_ = "✔ 已将「" + sync->offer.sender_name + "」加入永久接收白名单（以后自动接收）";
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                {
                    std::lock_guard<std::mutex> lk(sync->mtx);
                    sync->accepted = ok;
                    sync->trust_permanently = trust_perm;
                    sync->answered = true;
                }
                sync->cv.notify_all();
            }
            return 0;
        }
        case WM_APP_RECV_DONE: {
            auto* res = reinterpret_cast<ReceiveResult*>(lp);
            if (res) {
                bool was_auto = false;
                {
                    std::lock_guard<std::mutex> lk(auto_acc_mtx_);
                    was_auto = auto_accepted_ids_.erase(res->offer.transfer_id) > 0;
                }
                if (res->ok) {
                    if (res->offer.is_text) {
                        status_text_ = std::string(was_auto ? "✔ [白名单自动接收] " : "✔ ") +
                                       "已接收文本 (来自 " + res->offer.sender_name + ")";
                        std::wstring wtext = utf8_to_wide(res->received_text);
                        if (was_auto) {
                            if (wtext.size() > 160) wtext = wtext.substr(0, 160) + L"...";
                            show_tray_balloon(L"MT 文件快传 - 自动接收文本",
                                              L"来自「" + utf8_to_wide(res->offer.sender_name) + L"」:\n" + wtext);
                        } else {
                            if (wtext.size() > 800) wtext = wtext.substr(0, 800) + L"...";
                            MessageBoxW(hwnd_,
                                (L"收到来自「" + utf8_to_wide(res->offer.sender_name) + L"」的文本:\n\n" + wtext).c_str(),
                                L"接收文本完成", MB_ICONINFORMATION);
                        }
                    } else {
                        status_text_ = std::string(was_auto ? "✔ [白名单自动接收] " : "✔ ") +
                                       "已接收 " + std::to_string(res->offer.entry_count) + " 项文件 -> " +
                                       wide_to_utf8(save_dir_);
                        if (was_auto) {
                            show_tray_balloon(L"MT 文件快传 - 白名单自动接收完成",
                                              L"已自动保存来自「" + utf8_to_wide(res->offer.sender_name) + L"」的 " +
                                              std::to_wstring(res->offer.entry_count) + L" 项文件到:\n" + save_dir_);
                        } else {
                            int ans = MessageBoxW(hwnd_,
                                (L"✔ 文件接收完成！\n来源: " + utf8_to_wide(res->offer.sender_name) +
                                 L"\n保存位置: " + save_dir_ + L"\n\n是否立即在文件资源管理器中打开目录？").c_str(),
                                L"接收完成", MB_YESNO | MB_ICONINFORMATION);
                            if (ans == IDYES) {
                                ShellExecuteW(hwnd_, L"open", save_dir_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                            }
                        }
                    }
                } else if (res->accepted) {
                    status_text_ = "✖ 接收失败: " + res->error;
                }
                delete res;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_APP_TRAY:
            if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
                ShowWindow(hwnd_, SW_RESTORE);
                ShowWindow(hwnd_, SW_SHOW);
                SetForegroundWindow(hwnd_);
            } else if (lp == WM_RBUTTONUP) {
                show_tray_menu();
            }
            return 0;
        case WM_DROPFILES: {
            HDROP hdrop = reinterpret_cast<HDROP>(wp);
            auto paths = extract_hdrop(hdrop);
            DragFinish(hdrop);
            for (auto& p : paths) {
                if (std::find(queued_paths_.begin(), queued_paths_.end(), p) == queued_paths_.end())
                    queued_paths_.push_back(std::move(p));
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEMOVE: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            int new_btn = 0;
            for (const auto& b : toolbar_btns_) {
                if (PtInRect(&b.rect, pt)) { new_btn = b.id; break; }
            }
            if (!new_btn) {
                for (const auto& b : queue_btns_) {
                    if (PtInRect(&b.rect, pt)) { new_btn = b.id; break; }
                }
            }
            int new_peer = -1;
            bool new_send = false;
            if (PtInRect(&peers_area_rect_, pt)) {
                for (const auto& c : peer_cards_) {
                    if (PtInRect(&c.card_rect, pt)) {
                        new_peer = static_cast<int>(c.peer_index);
                        new_send = PtInRect(&c.send_btn_rect, pt) != FALSE;
                        break;
                    }
                }
            }
            if (new_btn != hover_btn_id_ || new_peer != hover_peer_idx_ || new_send != hover_peer_send_) {
                hover_btn_id_ = new_btn;
                hover_peer_idx_ = new_peer;
                hover_peer_send_ = new_send;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            for (const auto& b : toolbar_btns_) {
                if (PtInRect(&b.rect, pt)) { on_toolbar_click(b.id, b.rect); return 0; }
            }
            for (const auto& b : queue_btns_) {
                if (PtInRect(&b.rect, pt)) { on_toolbar_click(b.id, b.rect); return 0; }
            }
            if (PtInRect(&peers_area_rect_, pt)) {
                auto peers = get_peers_snapshot();
                for (const auto& c : peer_cards_) {
                    if (PtInRect(&c.card_rect, pt)) {
                        selected_peer_ = static_cast<int>(c.peer_index);
                        InvalidateRect(hwnd_, nullptr, FALSE);
                        if (PtInRect(&c.send_btn_rect, pt) && c.peer_index < peers.size()) {
                            if (queued_paths_.empty()) on_pick_files_to_queue();
                            if (!queued_paths_.empty()) {
                                on_send_to_endpoints({ peers[c.peer_index] }, queued_paths_, hwnd_);
                            }
                        }
                        return 0;
                    }
                }
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (PtInRect(&peers_area_rect_, pt)) {
                auto peers = get_peers_snapshot();
                for (const auto& c : peer_cards_) {
                    if (PtInRect(&c.card_rect, pt) && c.peer_index < peers.size()) {
                        if (queued_paths_.empty()) on_pick_files_to_queue();
                        if (!queued_paths_.empty()) {
                            on_send_to_endpoints({ peers[c.peer_index] }, queued_paths_, hwnd_);
                        }
                        return 0;
                    }
                }
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (PtInRect(&peers_area_rect_, pt)) {
                for (const auto& c : peer_cards_) {
                    if (PtInRect(&c.card_rect, pt)) {
                        selected_peer_ = static_cast<int>(c.peer_index);
                        InvalidateRect(hwnd_, nullptr, FALSE);
                        POINT spt = pt;
                        ClientToScreen(hwnd_, &spt);
                        show_peer_context_menu(c.peer_index, spt);
                        return 0;
                    }
                }
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            scroll_offset_ = std::max(0, scroll_offset_ - delta / 2);
            int dpi = get_window_dpi(hwnd_);
            int total_h = static_cast<int>(get_peers_snapshot().size()) * scale_dpi(74, dpi);
            int view_h = peers_area_rect_.bottom - peers_area_rect_.top;
            int max_scroll = std::max(0, total_h - view_h);
            scroll_offset_ = std::min(scroll_offset_, max_scroll);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_SETTINGCHANGE:
            refresh_theme();
            return 0;
        case WM_SHOWWINDOW:
            peer_monitor_.set_fast_mode((wp != FALSE) || quick_flyout_.is_visible());
            return 0;
        case WM_CLOSE:
            if (!really_exiting_ && tray_added_) {
                ShowWindow(hwnd_, SW_HIDE);
                peer_monitor_.set_fast_mode(quick_flyout_.is_visible());
                if (!shown_tray_hint_) {
                    shown_tray_hint_ = true;
                    show_tray_balloon(L"MT 文件快传已最小化到系统托盘",
                                      L"后台持续保持本机可被手机扫描，右键托盘图标可随时设置保存目录、白名单与开机自启。");
                }
                return 0;
            }
            PostQuitMessage(0);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd_, TIMER_BG_SCAN);
            KillTimer(hwnd_, TIMER_PROMOTE_TRAY);
            if (really_exiting_) PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace mtqt::ui
