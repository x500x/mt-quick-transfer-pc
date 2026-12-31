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

constexpr int BTN_ADD_FILES    = 1101;
constexpr int BTN_ADD_FOLDER   = 1102;
constexpr int BTN_SEND_TEXT    = 1103;
constexpr int BTN_CLEAR_Q      = 1104;

constexpr int BTN_ADDR_RECV    = 1201;
constexpr int BTN_ADDR_SAVEDIR = 1202;
constexpr int BTN_ADDR_WL      = 1203;

constexpr int BTN_STATUS_RECENT = 1301;

constexpr UINT_PTR TIMER_BG_SCAN      = 101;
constexpr UINT_PTR TIMER_PROMOTE_TRAY = 102;

std::wstring truncate_menu_label(const std::wstring& raw, size_t max_chars = 28) {
    std::wstring clean;
    clean.reserve(raw.size());
    bool prev_ws = false;
    for (wchar_t c : raw) {
        if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
        if (c == L' ') {
            if (clean.empty() || prev_ws) continue;
            prev_ws = true;
            clean.push_back(L' ');
        } else {
            prev_ws = false;
            clean.push_back(c);
        }
    }
    while (!clean.empty() && clean.back() == L' ') clean.pop_back();
    if (clean.size() > max_chars) {
        clean.resize(max_chars);
        clean += L"…";
    }
    return clean;
}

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
                    owner_->status_text_ = "待发送队列: " + std::to_string(owner_->queued_paths_.size()) + " 项";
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
    toast_mgr_.close_all();
    close_all_received_text_windows();
    quick_flyout_.hide();
    drop_window_.destroy();
    remove_tray();
    if (tray_menu_hwnd_ && IsWindow(tray_menu_hwnd_)) {
        DestroyWindow(tray_menu_hwnd_);
        tray_menu_hwnd_ = nullptr;
    }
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
    int w = scale_dpi(840, dpi);
    int h = scale_dpi(580, dpi);
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int x = wa.left + ((wa.right - wa.left) - w) / 2;
    int y = wa.top + ((wa.bottom - wa.top) - h) / 2;

    hwnd_ = CreateWindowExW(
        WS_EX_ACCEPTFILES,
        L"MTQT_MainWindow",
        L"MT 文件快传",
        WS_OVERLAPPEDWINDOW,
        x, y, w, h,
        nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (!hwnd_) return false;

    // Dedicated invisible top-level host window for tray right-click menu so
    // SetForegroundWindow() + TrackPopupMenu() never pulls the main window to the front!
    tray_menu_hwnd_ = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        L"STATIC",
        L"",
        WS_POPUP,
        0, 0, 0, 0,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

    {
        auto pal = get_current_palette();
        apply_fluent_window_style(hwnd_, pal.dark, false, pal.command_bar);
    }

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
        status_text_ = "待发送队列: " + std::to_string(queued_paths_.size()) + " 项";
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
    wcsncpy_s(nid_.szTip, L"MT 文件快传", _TRUNCATE);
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
    std::wstring tip = L"MT 文件快传 - " +
                       std::wstring(receiver_ && receiver_->is_running() ? L"接收中" : L"已暂停") +
                       L" (" + std::to_wstring(n) + L" 台在线)";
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

void MainWindow::record_recent_receive(RecentReceiveItem item) {
    recent_receives_.insert(recent_receives_.begin(), std::move(item));
    if (recent_receives_.size() > 10) recent_receives_.resize(10);
}

void MainWindow::open_recent_receive(size_t index) {
    if (index >= recent_receives_.size()) return;
    const auto& item = recent_receives_[index];
    if (item.is_text) {
        ReceivedTextPayload p;
        p.sender_name = item.sender_name;
        p.text_utf8   = item.text_content;
        p.syntax      = item.text_syntax;
        p.save_dir    = item.save_dir.empty() ? save_dir_ : item.save_dir;
        p.time_str    = item.time_str;
        show_received_text_window(p);
    } else {
        reveal_paths_in_explorer(item.saved_paths, item.save_dir.empty() ? save_dir_ : item.save_dir);
    }
}

void MainWindow::append_recent_menu_items(HMENU menu, UINT id_latest, UINT id_sub_base) const {
    if (recent_receives_.empty()) return;

    const auto& latest = recent_receives_[0];
    std::wstring short_title = truncate_menu_label(utf8_to_wide(latest.title), 26);
    if (short_title.empty()) short_title = latest.is_text ? L"(空文本)" : L"文件";
    std::wstring latest_lbl = latest.is_text
        ? (L"查看上次文本: " + short_title)
        : (L"打开上次文件位置: " + short_title);
    AppendMenuW(menu, MF_STRING, id_latest, latest_lbl.c_str());

    if (recent_receives_.size() > 1) {
        HMENU sub = CreatePopupMenu();
        for (size_t i = 0; i < recent_receives_.size() && i < 10; ++i) {
            const auto& r = recent_receives_[i];
            std::wstring stitle = truncate_menu_label(utf8_to_wide(r.title), 28);
            if (stitle.empty()) stitle = r.is_text ? L"(空文本)" : L"文件";
            std::wstring row = L"[" + r.time_str + L"] " +
                               (r.is_text ? L"文本: " : L"文件: ") + stitle;
            AppendMenuW(sub, MF_STRING, id_sub_base + static_cast<UINT>(i), row.c_str());
        }
        std::wstring sub_lbl = L"最近接收 (" + std::to_wstring(recent_receives_.size()) + L")";
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), sub_lbl.c_str());
    }
}

void MainWindow::show_tray_menu() {
    if (tray_menu_open_) return;
    tray_menu_open_ = true;

    auto peers = get_peers_snapshot();
    bool recv_on = receiver_ && receiver_->is_running();

    HMENU m = CreatePopupMenu();

    // Status header
    std::wstring hdr;
    if (recv_on) {
        auto ips = get_preferred_lan_ipv4_addresses();
        std::wstring ip_w = utf8_to_wide(ips.empty() ? "127.0.0.1" : ips[0]);
        hdr = L"接收中 (" + ip_w + L":" + std::to_wstring(receiver_->listen_port()) +
              L")  " + std::to_wstring(peers.size()) + L" 台在线";
    } else {
        hdr = L"接收已暂停  " + std::to_wstring(peers.size()) + L" 台在线";
    }
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, hdr.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(m, MF_STRING, IDM_TRAY_SETTINGS, L"设置...");
    AppendMenuW(m, MF_STRING, IDM_TRAY_OPEN_SAVEDIR, L"打开保存目录");
    append_recent_menu_items(m, IDM_TRAY_LAST_RECV, IDM_TRAY_RECENT_BASE);
    if (recv_on) {
        AppendMenuW(m, MF_STRING, IDM_TRAY_SHOW_QR, L"查看接收二维码...");
    }
    ConflictPolicy cur_pol = get_conflict_policy();
    HMENU sub_conflict = CreatePopupMenu();
    AppendMenuW(sub_conflict, MF_STRING | (cur_pol == ConflictPolicy::AutoRename ? MF_CHECKED : 0),
                IDM_TRAY_CONFLICT_RENAME, L"自动重命名");
    AppendMenuW(sub_conflict, MF_STRING | (cur_pol == ConflictPolicy::Overwrite ? MF_CHECKED : 0),
                IDM_TRAY_CONFLICT_OVERWRITE, L"覆盖已有文件");
    AppendMenuW(sub_conflict, MF_STRING | (cur_pol == ConflictPolicy::Skip ? MF_CHECKED : 0),
                IDM_TRAY_CONFLICT_SKIP, L"跳过已有文件");
    std::wstring pol_name = (cur_pol == ConflictPolicy::Overwrite) ? L"覆盖" :
                            (cur_pol == ConflictPolicy::Skip)      ? L"跳过" : L"重命名";
    std::wstring pol_lbl = L"同名文件 (" + pol_name + L")";
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(sub_conflict), pol_lbl.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    HMENU sub_peers = CreatePopupMenu();
    if (peers.empty()) {
        AppendMenuW(sub_peers, MF_STRING | MF_GRAYED, 0, L"(无在线设备)");
    } else {
        for (size_t i = 0; i < peers.size() && i < 20; ++i) {
            const auto& p = peers[i];
            bool wl = is_valid_fingerprint(p.fingerprint) && whitelisted_fps_.count(p.fingerprint) > 0;
            std::wstring lbl = utf8_to_wide(p.name) + L"  [" + utf8_to_wide(p.host) + L"]" +
                               (wl ? L"  (白名单)" : L"");
            AppendMenuW(sub_peers, MF_STRING | (wl ? MF_CHECKED : 0),
                        IDM_TRAY_PEER_BASE + static_cast<UINT>(i), lbl.c_str());
        }
    }
    std::wstring peers_lbl = L"在线设备 (" + std::to_wstring(peers.size()) + L")";
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(sub_peers), peers_lbl.c_str());
    AppendMenuW(m, MF_STRING, IDM_TRAY_RESCAN, L"刷新设备");
    AppendMenuW(m, MF_STRING | (drop_window_.is_visible() ? MF_CHECKED : 0),
                IDM_TRAY_DROPWIN, L"悬浮拖放窗");
    AppendMenuW(m, MF_STRING | (recv_on ? MF_CHECKED : 0),
                IDM_TRAY_RECV, L"接收模式");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(m, MF_STRING | (is_shell_extension_registered() ? MF_CHECKED : 0),
                IDM_TRAY_SHELL, L"资源管理器右键菜单");
    AppendMenuW(m, MF_STRING | (get_direct_takeover_mode() ? MF_CHECKED : 0),
                IDM_TRAY_TAKEOVER, L"右键使用快传浮窗");
    AppendMenuW(m, MF_STRING | (get_autostart_enabled() ? MF_CHECKED : 0),
                IDM_TRAY_AUTOSTART, L"开机自启动");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(m, MF_STRING, IDM_TRAY_OPEN, L"打开主窗口");
    SetMenuDefaultItem(m, IDM_TRAY_OPEN, FALSE);
    AppendMenuW(m, MF_STRING, IDM_TRAY_EXIT, L"退出");

    POINT pt{};
    GetCursorPos(&pt);
    HWND menu_host = (tray_menu_hwnd_ && IsWindow(tray_menu_hwnd_)) ? tray_menu_hwnd_ : hwnd_;
    SetForegroundWindow(menu_host);
    int cmd = TrackPopupMenu(m, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD,
                             pt.x, pt.y, 0, menu_host, nullptr);
    PostMessageW(menu_host, WM_NULL, 0, 0); // KB135788: ensure reliable menu dismissal
    DestroyMenu(m);
    tray_menu_open_ = false;

    if (cmd == IDM_TRAY_LAST_RECV) {
        open_recent_receive(0);
        return;
    }
    if (cmd >= IDM_TRAY_RECENT_BASE && cmd < IDM_TRAY_RECENT_BASE + static_cast<int>(recent_receives_.size())) {
        open_recent_receive(static_cast<size_t>(cmd - IDM_TRAY_RECENT_BASE));
        return;
    }

    if (cmd >= IDM_TRAY_PEER_BASE && cmd < IDM_TRAY_PEER_BASE + static_cast<int>(peers.size())) {
        const auto& p = peers[cmd - IDM_TRAY_PEER_BASE];
        if (is_valid_fingerprint(p.fingerprint)) {
            bool wl = whitelisted_fps_.count(p.fingerprint) > 0;
            if (wl) {
                remove_device_from_whitelist(p.fingerprint);
                status_text_ = "已将 " + p.name + " 移出白名单";
                show_tray_balloon(L"MT 文件快传", L"已将 " + utf8_to_wide(p.name) + L" 移出白名单");
            } else {
                add_device_to_whitelist(p.fingerprint, p.name, p.device_type);
                status_text_ = "已将 " + p.name + " 加入白名单";
                show_tray_balloon(L"MT 文件快传", L"已将 " + utf8_to_wide(p.name) + L" 加入白名单");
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
            if (receiver_ && receiver_->is_running() && !recv_qr_open_) {
                recv_qr_open_ = true;
                show_receive_qr_dialog(nullptr,
                                       receiver_->get_qr_payload(), device_name_,
                                       receiver_->listen_port(), identity_->fingerprint(), save_dir_);
                recv_qr_open_ = false;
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
            on_open_settings(true);
            break;
        case IDM_TRAY_CONFLICT_RENAME:
        case IDM_TRAY_CONFLICT_OVERWRITE:
        case IDM_TRAY_CONFLICT_SKIP: {
            ConflictPolicy pol = (cmd == IDM_TRAY_CONFLICT_OVERWRITE) ? ConflictPolicy::Overwrite :
                                 (cmd == IDM_TRAY_CONFLICT_SKIP)      ? ConflictPolicy::Skip :
                                                                        ConflictPolicy::AutoRename;
            set_conflict_policy(pol);
            if (receiver_) receiver_->set_conflict_policy(pol);
            status_text_ = std::string("同名文件：") +
                           (pol == ConflictPolicy::Overwrite ? "覆盖已有文件" :
                            pol == ConflictPolicy::Skip      ? "跳过已有文件" : "自动重命名");
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        }
        case IDM_TRAY_SHELL:
            on_toggle_shell_extension();
            break;
        case IDM_TRAY_TAKEOVER: {
            bool next = !get_direct_takeover_mode();
            set_direct_takeover_mode(next);
            status_text_ = next ? "右键菜单已切换为快传浮窗" : "右键菜单已切换为子菜单";
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        }
        case IDM_TRAY_AUTOSTART: {
            bool next = !get_autostart_enabled();
            set_autostart_enabled(next);
            status_text_ = next ? "已开启开机自启动" : "已关闭开机自启动";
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
        status_text_ = "正在扫描局域网设备...";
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
    status_text_ = "待发送队列: " + std::to_string(queued_paths_.size()) + " 项";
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
            (L"设备: " + utf8_to_wide(eps[0].name) +
             L"\n地址: " + utf8_to_wide(eps[0].host) + L":" + std::to_wstring(eps[0].port) +
             L"\n配对码: " + utf8_to_wide(eps[0].pairing_code) +
             L"\n\n是否立即选择文件发送？").c_str(),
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
    receiver_->set_conflict_policy(get_conflict_policy());

    receiver_->set_on_offer([this](const TransferOffer& offer) -> bool {
        // Permanent Whitelist: auto-accept immediately without blocking dialog!
        if (is_device_whitelisted(offer.sender_fingerprint)) {
            add_device_to_whitelist(offer.sender_fingerprint, offer.sender_name, offer.sender_device_type);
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
    status_text_ = "接收中 (" + ip_str + ":" + std::to_string(port) + ")";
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
    status_text_ = "接收已暂停";
    update_tray_tooltip();
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::show_receive_menu(RECT btn_rect) {
    bool running = receiver_ && receiver_->is_running();
    HMENU m = CreatePopupMenu();
    if (running) {
        AppendMenuW(m, MF_STRING, IDM_RECV_SHOW_QR, L"查看接收二维码...");
    }
    AppendMenuW(m, MF_STRING, IDM_RECV_OPEN_DIR, L"打开保存目录");
    append_recent_menu_items(m, IDM_RECV_LAST_RECV, IDM_RECV_RECENT_BASE);
    AppendMenuW(m, MF_STRING, IDM_RECV_SETTINGS, L"设置...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_RECV_TOGGLE, running ? L"暂停接收" : L"开启接收");

    POINT pt{ btn_rect.left, btn_rect.bottom + 2 };
    ClientToScreen(hwnd_, &pt);
    int cmd = TrackPopupMenu(m, TPM_LEFTALIGN | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(m);

    if (cmd == IDM_RECV_LAST_RECV) {
        open_recent_receive(0);
    } else if (cmd >= IDM_RECV_RECENT_BASE && cmd < IDM_RECV_RECENT_BASE + static_cast<int>(recent_receives_.size())) {
        open_recent_receive(static_cast<size_t>(cmd - IDM_RECV_RECENT_BASE));
    } else if (cmd == IDM_RECV_SHOW_QR && running && !recv_qr_open_) {
        recv_qr_open_ = true;
        show_receive_qr_dialog(hwnd_, receiver_->get_qr_payload(), device_name_,
                               receiver_->listen_port(), identity_->fingerprint(), save_dir_);
        recv_qr_open_ = false;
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

void MainWindow::on_open_settings(bool from_tray) {
    if (settings_open_) {
        HWND existing = FindWindowW(L"MTQT_SettingsDlg", nullptr);
        if (existing) SetForegroundWindow(existing);
        return;
    }
    settings_open_ = true;
    SettingsDialogCallbacks cb;
    cb.on_save_dir_changed = [this](const std::wstring& new_dir) {
        save_dir_ = new_dir;
        if (receiver_) receiver_->set_save_dir(new_dir);
        status_text_ = "保存目录已更改: " + wide_to_utf8(new_dir);
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    };
    cb.on_conflict_policy_changed = [this](ConflictPolicy pol) {
        if (receiver_) receiver_->set_conflict_policy(pol);
        status_text_ = std::string("同名文件：") +
                       (pol == ConflictPolicy::Overwrite ? "覆盖已有文件" :
                        pol == ConflictPolicy::Skip      ? "跳过已有文件" : "自动重命名");
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    };
    cb.on_auto_receive_changed = [this](bool en) {
        if (en && (!receiver_ || !receiver_->is_running())) {
            start_receiver(false);
        }
    };
    cb.on_direct_takeover_changed = [this](bool en) {
        status_text_ = en ? "右键菜单已切换为快传浮窗" : "右键菜单已切换为子菜单";
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    };
    cb.on_whitelist_changed = [this]() {
        reload_whitelist_cache();
        status_text_ = "白名单已更新 (" + std::to_string(whitelisted_fps_.size()) + " 台)";
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    };
    cb.get_online_peers = [this]() {
        return get_peers_snapshot();
    };
    HWND owner = (!from_tray && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) ? hwnd_ : nullptr;
    show_settings_dialog(owner, cb);
    settings_open_ = false;
    reload_whitelist_cache();
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::on_toggle_shell_extension() {
    bool installed = is_shell_extension_registered();
    if (installed) {
        int ans = MessageBoxW(hwnd_,
            L"是否卸载资源管理器右键菜单「MT 文件快传」？",
            L"右键菜单", MB_YESNO | MB_ICONQUESTION);
        if (ans == IDYES) {
            unregister_shell_extension();
            status_text_ = "已卸载右键菜单";
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    } else {
        std::wstring dir = get_executable_dir();
        std::wstring dll = dir + L"\\MTQuickTransferShellExt.dll";
        std::wstring exe = dir + L"\\MTQuickTransfer.exe";
        std::string err;
        if (register_shell_extension(dll, exe, &err)) {
            status_text_ = "已安装资源管理器右键菜单";
            MessageBoxW(hwnd_,
                L"已添加资源管理器右键菜单「MT 文件快传」。\n\n"
                L"Windows 11 请在右键后点击「显示更多选项」或按 Shift+F10 查看。",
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
        status_text_ = "发送完成 -> " + res.peer_name + " (" + std::to_string(res.entry_count) +
                       " 项，" + format_bytes(res.total_bytes) + ")";
    } else {
        status_text_ = "发送失败: " + res.error;
    }
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::on_send_text_to_endpoints(const std::vector<PeerEndpoint>& endpoints, HWND parent) {
    if (endpoints.empty()) return;
    std::string text, syntax;
    if (!prompt_send_text_dialog(parent ? parent : hwnd_, text, syntax)) return;
    SendResult res = run_send_text_dialog(parent, identity_, device_name_, endpoints, text, syntax);
    if (res.ok) {
        status_text_ = "文本已发送 -> " + res.peer_name;
    } else {
        status_text_ = "文本发送失败: " + res.error;
    }
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::show_drop_target_picker(HWND anchor, POINT screen_pt, const std::vector<std::wstring>* drop_paths) {
    auto peers = get_peers_snapshot();
    HMENU m = CreatePopupMenu();

    if (!drop_paths) {
        AppendMenuW(m, MF_STRING | (!has_pinned_ ? MF_CHECKED : 0), 9001, L"拖放时选择设备");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }

    if (peers.empty()) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"(无在线设备)");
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
    AppendMenuW(m, MF_STRING, 9002, L"框选屏幕扫码...");
    AppendMenuW(m, MF_STRING, 9003, L"输入配对码 / IP...");
    AppendMenuW(m, MF_STRING, 9004, L"刷新设备");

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
        drop_window_.set_target_label("拖放时选择设备", false);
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
        std::wstring lbl = L"发送已选的 " + std::to_wstring(queued_paths_.size()) + L" 项";
        AppendMenuW(m, MF_STRING, IDM_PEER_SEND_QUEUED, lbl.c_str());
    }
    AppendMenuW(m, MF_STRING, IDM_PEER_SEND_FILES, L"选择文件发送...");
    AppendMenuW(m, MF_STRING, IDM_PEER_SEND_FOLDER, L"选择文件夹发送...");
    AppendMenuW(m, MF_STRING, IDM_PEER_SEND_TEXT, L"发送文本...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    bool is_pin = has_pinned_ && p.fingerprint == pinned_fp_;
    AppendMenuW(m, MF_STRING | (is_pin ? MF_CHECKED : 0), IDM_PEER_SET_DEFAULT, L"设为悬浮窗默认设备");
    bool is_wl = is_valid_fingerprint(p.fingerprint) && whitelisted_fps_.count(p.fingerprint) > 0;
    if (is_valid_fingerprint(p.fingerprint)) {
        AppendMenuW(m, MF_STRING | (is_wl ? MF_CHECKED : 0), IDM_PEER_WHITELIST,
                    is_wl ? L"移出白名单" : L"加入白名单");
    }
    AppendMenuW(m, MF_STRING, IDM_PEER_COPY_ADDR, L"复制地址");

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
            drop_window_.set_target_label("拖放时选择设备", false);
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
            status_text_ = "已将 " + p.name + " 移出白名单";
        } else {
            add_device_to_whitelist(p.fingerprint, p.name, p.device_type);
            status_text_ = "已将 " + p.name + " 加入白名单";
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
            AppendMenuW(m, MF_STRING, IDM_QR_SCREEN, L"框选屏幕扫码");
            AppendMenuW(m, MF_STRING, IDM_QR_WEBCAM, L"摄像头扫码");
            AppendMenuW(m, MF_STRING, IDM_QR_CLIPBOARD, L"识别剪贴板");
            AppendMenuW(m, MF_STRING, IDM_QR_FILE, L"从图片识别...");
            AppendMenuW(m, MF_STRING, IDM_QR_TEXT, L"粘贴二维码文本...");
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
        case BTN_ADDR_RECV:
            show_receive_menu(btn_rect);
            break;
        case BTN_ADDR_SAVEDIR:
            SHCreateDirectoryExW(nullptr, save_dir_.c_str(), nullptr);
            ShellExecuteW(hwnd_, L"open", save_dir_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case BTN_ADDR_WL:
            on_open_settings();
            break;
        case BTN_STATUS_RECENT:
            open_recent_receive(0);
            break;
    }
}

void MainWindow::layout_rects() {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    int dpi = get_window_dpi(hwnd_);

    // 1. Windows 11 File Explorer Command Bar (top 48px)
    int cmd_h = scale_dpi(48, dpi);
    cmd_bar_rect_ = { 0, 0, cw, cmd_h };

    toolbar_btns_.clear();
    bool shell_on = is_shell_extension_registered();
    bool recv_on = receiver_ && receiver_->is_running();
    bool drop_on = drop_window_.is_visible();

    int pad = scale_dpi(12, dpi);
    int bh = scale_dpi(32, dpi);
    int by = (cmd_h - bh) / 2;
    int gap = scale_dpi(4, dpi);

    // Right-pinned Settings button
    int set_w = scale_dpi(76, dpi);
    RECT r_set{ cw - pad - set_w, by, cw - pad, by + bh };

    struct CmdDef {
        int id; const wchar_t* ico; std::wstring lbl; int w;
        bool accent; bool active; bool drop; bool dot; bool sep;
    };
    std::vector<CmdDef> defs = {
        { BTN_SCAN,    icons::Refresh,    scanning_.load() ? L"扫描中..." : L"扫描",  76,  true,  false,   false, false, true  },
        { BTN_QR,      icons::QRCode,     L"扫码",                                    80,  false, false,   true,  false, false },
        { BTN_PAIR,    icons::Dialpad,    L"配对码",                                  78,  false, false,   false, false, true  },
        { BTN_DROPWIN, icons::OpenNewWin, L"悬浮窗",                                  78,  false, drop_on, false, drop_on, false },
        { BTN_RECV,    icons::Download,   recv_on ? L"接收中" : L"接收",              86,  false, recv_on, true,  recv_on, false },
        { BTN_SHELL,   shell_on ? icons::CheckMark : icons::Puzzle,
                       shell_on ? L"右键菜单" : L"安装右键",                          88,  false, shell_on, false, false, false },
    };

    int bx = pad;
    for (const auto& d : defs) {
        int bw = scale_dpi(d.w, dpi);
        if (bx + bw > r_set.left - scale_dpi(8, dpi)) break;
        toolbar_btns_.push_back({ d.id, { bx, by, bx + bw, by + bh }, d.ico, d.lbl, d.accent, d.active, d.drop, d.dot, d.sep });
        bx += bw + gap + (d.sep ? scale_dpi(9, dpi) : 0);
    }
    toolbar_btns_.push_back({ BTN_SETTINGS, r_set, icons::Settings, L"设置", false, false, false, false, false });

    // 2. Windows 11 File Explorer Address / Breadcrumb Bar (42px)
    int addr_h = scale_dpi(42, dpi);
    addr_bar_rect_ = { 0, cmd_h, cw, cmd_h + addr_h };

    addr_btns_.clear();
    int box_l = pad;
    int box_r = cw - pad;
    int box_t = cmd_h + scale_dpi(6, dpi);
    int box_b = cmd_h + addr_h - scale_dpi(6, dpi);
    int seg_t = box_t + scale_dpi(2, dpi);
    int seg_b = box_b - scale_dpi(2, dpi);

    int wl_w = scale_dpi(104, dpi);
    RECT r_wl{ box_r - wl_w - scale_dpi(4, dpi), seg_t, box_r - scale_dpi(4, dpi), seg_b };

    int recv_seg_w = scale_dpi(216, dpi);
    RECT r_recv_seg{ box_l + scale_dpi(4, dpi), seg_t, box_l + scale_dpi(4, dpi) + recv_seg_w, seg_b };

    int chev_w = scale_dpi(18, dpi);
    RECT r_dir_seg{ r_recv_seg.right + chev_w, seg_t, std::max<int>(r_recv_seg.right + chev_w + 40, r_wl.left - scale_dpi(8, dpi)), seg_b };

    addr_btns_.push_back({ BTN_ADDR_RECV,    r_recv_seg, icons::Download,   L"", false, recv_on, false, recv_on, false });
    addr_btns_.push_back({ BTN_ADDR_SAVEDIR, r_dir_seg,  icons::FolderOpen, L"", false, false,   false, false,   false });
    addr_btns_.push_back({ BTN_ADDR_WL,      r_wl,       icons::Shield,     L"", false, !whitelisted_fps_.empty(), false, false, false });

    // 3. Content Area (Explorer pure white / #191919 canvas)
    int content_top = addr_bar_rect_.bottom;
    int cpad = scale_dpi(16, dpi);

    // Compact Fluent Drop & Queue Strip
    int dz_h = scale_dpi(78, dpi);
    drop_zone_rect_ = { cpad, content_top + scale_dpi(12, dpi), cw - cpad, content_top + scale_dpi(12, dpi) + dz_h };

    // Right-aligned inline action buttons inside drop strip
    queue_btns_.clear();
    int qbh = scale_dpi(28, dpi);
    int qby = drop_zone_rect_.top + (dz_h - qbh) / 2;
    struct QDef { int id; const wchar_t* ico; std::wstring lbl; int w; };
    std::vector<QDef> qdefs = {
        { BTN_ADD_FILES,  icons::Add,     L"文件",   68 },
        { BTN_ADD_FOLDER, icons::Folder,  L"文件夹", 78 },
        { BTN_SEND_TEXT,  icons::Edit,    L"文本",   68 },
    };
    if (!queued_paths_.empty()) {
        qdefs.push_back({ BTN_CLEAR_Q, icons::Delete, L"清空", 64 });
    }
    int total_qw = 0;
    for (const auto& q : qdefs) total_qw += scale_dpi(q.w, dpi) + scale_dpi(6, dpi);
    int qbx = drop_zone_rect_.right - scale_dpi(10, dpi) - total_qw + scale_dpi(6, dpi);
    for (const auto& q : qdefs) {
        int qw = scale_dpi(q.w, dpi);
        queue_btns_.push_back({ q.id, { qbx, qby, qbx + qw, qby + qbh }, q.ico, q.lbl, false, false, false, false, false });
        qbx += qw + scale_dpi(6, dpi);
    }

    // 4. Explorer Details View Column Header Row (30px)
    int hdr_top = drop_zone_rect_.bottom + scale_dpi(10, dpi);
    int hdr_h = scale_dpi(30, dpi);
    col_hdr_rect_ = { cpad, hdr_top, cw - cpad, hdr_top + hdr_h };

    // 5. Explorer Details View Peer Rows
    int status_h = scale_dpi(28, dpi);
    int list_top = col_hdr_rect_.bottom + scale_dpi(4, dpi);
    peers_area_rect_ = { cpad, list_top, cw - cpad, std::max<int>(list_top + 40, ch - status_h - scale_dpi(6, dpi)) };

    // 6. Status Bar Quick-Jump Pill (visible once at least one item is received)
    if (!recent_receives_.empty()) {
        int proto_w = scale_dpi(114, dpi);
        int pill_w  = scale_dpi(104, dpi);
        int pill_h  = scale_dpi(20, dpi);
        int sbar_top = ch - status_h;
        int pill_y = sbar_top + (status_h - pill_h) / 2;
        int pill_r = cw - proto_w - scale_dpi(18, dpi);
        if (pill_r - pill_w > scale_dpi(220, dpi)) {
            status_recent_rect_ = { pill_r - pill_w, pill_y, pill_r, pill_y + pill_h };
        } else {
            status_recent_rect_ = {};
        }
    } else {
        status_recent_rect_ = {};
    }

    peer_cards_.clear();
    auto peers = get_peers_snapshot();
    int row_h = scale_dpi(50, dpi);
    int row_gap = scale_dpi(2, dpi);
    int total_h = static_cast<int>(peers.size()) * (row_h + row_gap);
    int view_h = std::max<int>(1, peers_area_rect_.bottom - peers_area_rect_.top);
    int max_scroll = std::max<int>(0, total_h - view_h);
    if (scroll_offset_ > max_scroll) scroll_offset_ = max_scroll;
    if (scroll_offset_ < 0) scroll_offset_ = 0;
    int cy = peers_area_rect_.top - scroll_offset_;
    for (size_t i = 0; i < peers.size(); ++i) {
        RECT cr{ peers_area_rect_.left, cy, peers_area_rect_.right, cy + row_h };
        RECT sbtn{ cr.right - scale_dpi(84, dpi), cr.top + scale_dpi(10, dpi),
                   cr.right - scale_dpi(10, dpi), cr.bottom - scale_dpi(10, dpi) };
        peer_cards_.push_back({ i, cr, sbtn });
        cy += row_h + row_gap;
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

    D2DCanvas cv;
    if (!cv.begin(hdc, cw, ch)) {
        EndPaint(hwnd_, &ps);
        return;
    }

    float f_ui    = scale_dpi_f(12.5f, dpi);
    float f_bold  = scale_dpi_f(13.0f, dpi);
    float f_small = scale_dpi_f(11.5f, dpi);
    float f_mono  = scale_dpi_f(12.5f, dpi);
    float f_ico   = scale_dpi_f(14.0f, dpi);
    float r4      = scale_dpi_f(4.0f, dpi);
    float r6      = scale_dpi_f(6.0f, dpi);

    // Base Explorer content canvas
    cv.clear(pal.canvas);

    // ============================================================
    // 1. Explorer Command Bar (top 48px)
    // ============================================================
    cv.fill_rect(cmd_bar_rect_, pal.command_bar);
    cv.draw_line(0, (float)cmd_bar_rect_.bottom - 1, (float)cw, (float)cmd_bar_rect_.bottom - 1, pal.border, 1.0f);

    for (const auto& b : toolbar_btns_) {
        bool hov = (hover_btn_id_ == b.id);
        COLORREF fill = CLR_INVALID;
        COLORREF stroke = CLR_INVALID;
        COLORREF fg = pal.text_primary;
        COLORREF ico_col = pal.text_primary;

        if (b.accent) {
            fill = hov ? pal.accent_hover : pal.accent;
            fg = pal.accent_text;
            ico_col = pal.accent_text;
        } else if (hov) {
            fill = pal.surface_hover;
            stroke = pal.border;
        } else if (b.active) {
            fill = pal.surface_selected;
            fg = pal.text_primary;
            ico_col = pal.accent;
        }

        if (fill != CLR_INVALID || stroke != CLR_INVALID) {
            cv.fill_round_rect(b.rect, r4, fill, 1.0f, stroke, 1.0f);
        }

        int x = b.rect.left + scale_dpi(9, dpi);
        if (b.icon) {
            RECT ir{ x, b.rect.top, x + scale_dpi(16, dpi), b.rect.bottom };
            cv.draw_icon(b.icon, ir, f_ico, b.dot ? pal.success : ico_col);
            x += scale_dpi(20, dpi);
        }
        int right_pad = b.dropdown ? scale_dpi(18, dpi) : scale_dpi(8, dpi);
        RECT tr{ x, b.rect.top, b.rect.right - right_pad, b.rect.bottom };
        cv.draw_text(b.label, tr, f_ui, fg, b.accent, D2DCanvas::Align::Left);

        if (b.dropdown) {
            RECT cr{ b.rect.right - scale_dpi(18, dpi), b.rect.top, b.rect.right - scale_dpi(4, dpi), b.rect.bottom };
            cv.draw_icon(icons::ChevronDown, cr, scale_dpi_f(9.0f, dpi), b.accent ? pal.accent_text : pal.text_secondary);
        }
        if (b.sep_after) {
            float sx = (float)(b.rect.right + scale_dpi(6, dpi));
            cv.draw_line(sx, (float)(b.rect.top + scale_dpi(6, dpi)),
                         sx, (float)(b.rect.bottom - scale_dpi(6, dpi)), pal.control_border, 1.0f);
        }
    }

    // ============================================================
    // 2. Explorer Breadcrumb Address Bar (42px)
    // ============================================================
    cv.fill_rect(addr_bar_rect_, pal.bg);
    cv.draw_line(0, (float)addr_bar_rect_.bottom - 1, (float)cw, (float)addr_bar_rect_.bottom - 1, pal.border, 1.0f);

    int pad = scale_dpi(12, dpi);
    RECT addr_box{ pad, addr_bar_rect_.top + scale_dpi(6, dpi), cw - pad, addr_bar_rect_.bottom - scale_dpi(6, dpi) };
    cv.fill_round_rect(addr_box, r4, pal.surface, 1.0f, pal.control_border, 1.0f);

    bool recv_on = receiver_ && receiver_->is_running();
    auto ips = get_preferred_lan_ipv4_addresses();
    std::wstring ip_w = utf8_to_wide(ips.empty() ? "127.0.0.1" : ips[0]);

    for (const auto& ab : addr_btns_) {
        bool hov = (hover_btn_id_ == ab.id);
        if (ab.id == BTN_ADDR_WL) {
            COLORREF fill = hov ? pal.surface_selected : (ab.active ? pal.success_bg : pal.bg);
            COLORREF stroke = hov ? pal.accent : (ab.active ? pal.success : pal.border);
            cv.fill_round_rect(ab.rect, r4, fill, 1.0f, stroke, 1.0f);
            RECT ir{ ab.rect.left + scale_dpi(7, dpi), ab.rect.top, ab.rect.left + scale_dpi(22, dpi), ab.rect.bottom };
            cv.draw_icon(ab.icon, ir, scale_dpi_f(12.0f, dpi), ab.active ? pal.success : pal.text_secondary);
            std::wstring wtxt = L"白名单 " + std::to_wstring(whitelisted_fps_.size());
            RECT tr{ ir.right + scale_dpi(4, dpi), ab.rect.top, ab.rect.right - scale_dpi(6, dpi), ab.rect.bottom };
            cv.draw_text(wtxt, tr, f_small, ab.active ? pal.success : pal.text_secondary, ab.active);
            continue;
        }
        if (hov) {
            cv.fill_round_rect(ab.rect, r4, pal.surface_hover, 1.0f, pal.border, 1.0f);
        }
        if (ab.id == BTN_ADDR_RECV) {
            float dx = (float)(ab.rect.left + scale_dpi(10, dpi));
            float dy = (float)((ab.rect.top + ab.rect.bottom) / 2);
            cv.fill_circle(dx, dy, scale_dpi_f(3.5f, dpi), recv_on ? pal.success : pal.text_tertiary);
            std::wstring rtxt = recv_on
                ? (L"接收  " + ip_w + L":" + std::to_wstring(receiver_->listen_port()))
                : L"接收已暂停";
            RECT tr{ ab.rect.left + scale_dpi(20, dpi), ab.rect.top, ab.rect.right - scale_dpi(4, dpi), ab.rect.bottom };
            cv.draw_text(rtxt, tr, f_small, recv_on ? pal.text_primary : pal.text_secondary, recv_on);

            // Explorer breadcrumb chevron ">"
            RECT chev{ ab.rect.right, ab.rect.top, ab.rect.right + scale_dpi(18, dpi), ab.rect.bottom };
            cv.draw_icon(icons::ChevronRight, chev, scale_dpi_f(9.5f, dpi), pal.text_tertiary);
        } else if (ab.id == BTN_ADDR_SAVEDIR) {
            RECT ir{ ab.rect.left + scale_dpi(6, dpi), ab.rect.top, ab.rect.left + scale_dpi(22, dpi), ab.rect.bottom };
            cv.draw_icon(icons::FolderOpen, ir, scale_dpi_f(13.0f, dpi), pal.accent);
            RECT tr{ ir.right + scale_dpi(5, dpi), ab.rect.top, ab.rect.right - scale_dpi(6, dpi), ab.rect.bottom };
            cv.draw_text(save_dir_, tr, f_small, pal.text_secondary);
        }
    }

    // ============================================================
    // 3. Compact Explorer Drag & Queue Strip
    // ============================================================
    {
        cv.fill_round_rect(drop_zone_rect_, r6,
                           drag_over_zone_ ? pal.drop_active : pal.drop_bg, 1.0f,
                           drag_over_zone_ ? pal.accent : pal.control_border,
                           drag_over_zone_ ? 2.0f : 1.0f,
                           !drag_over_zone_);

        int iz = scale_dpi(38, dpi);
        int ix = drop_zone_rect_.left + scale_dpi(14, dpi);
        int iy = drop_zone_rect_.top + (drop_zone_rect_.bottom - drop_zone_rect_.top - iz) / 2;
        cv.fill_round_rect({ ix, iy, ix + iz, iy + iz }, r6, pal.surface, 1.0f, pal.border, 1.0f);
        cv.draw_icon(queued_paths_.empty() ? icons::Upload : icons::Document,
                     { ix, iy, ix + iz, iy + iz }, scale_dpi_f(17.0f, dpi), pal.accent);

        int text_r = queue_btns_.empty() ? (drop_zone_rect_.right - scale_dpi(12, dpi))
                                         : (queue_btns_.front().rect.left - scale_dpi(12, dpi));
        int tx = ix + iz + scale_dpi(12, dpi);

        std::wstring main_txt;
        if (drag_over_zone_) {
            main_txt = L"松开添加到发送队列";
        } else if (queued_paths_.empty()) {
            main_txt = L"拖入文件或文件夹即可发送";
        } else {
            main_txt = L"待发送 (" + std::to_wstring(queued_paths_.size()) + L" 项)：";
            for (size_t i = 0; i < std::min<size_t>(queued_paths_.size(), 3); ++i) {
                if (i > 0) main_txt += L"、";
                main_txt += path_basename(queued_paths_[i]);
            }
            if (queued_paths_.size() > 3) main_txt += L" 等";
        }
        RECT rt1{ tx, drop_zone_rect_.top + scale_dpi(14, dpi), text_r, drop_zone_rect_.top + scale_dpi(38, dpi) };
        cv.draw_text(main_txt, rt1, f_bold, drag_over_zone_ ? pal.accent : pal.text_primary, true);

        RECT rt2{ tx, drop_zone_rect_.top + scale_dpi(40, dpi), text_r, drop_zone_rect_.bottom - scale_dpi(12, dpi) };
        cv.draw_text(L"支持多选，也可直接拖到下方设备行发送",
                     rt2, f_small, pal.text_secondary);

        for (const auto& qb : queue_btns_) {
            bool hov = (hover_btn_id_ == qb.id);
            cv.fill_round_rect(qb.rect, r4,
                               hov ? pal.surface_hover : pal.surface, 1.0f,
                               hov ? pal.border_accent : pal.control_border, 1.0f);
            RECT ir{ qb.rect.left + scale_dpi(7, dpi), qb.rect.top, qb.rect.left + scale_dpi(21, dpi), qb.rect.bottom };
            cv.draw_icon(qb.icon, ir, scale_dpi_f(11.5f, dpi), hov ? pal.accent : pal.text_secondary);
            RECT tr{ ir.right + scale_dpi(3, dpi), qb.rect.top, qb.rect.right - scale_dpi(6, dpi), qb.rect.bottom };
            cv.draw_text(qb.label, tr, f_small, pal.text_primary);
        }
    }

    // ============================================================
    // 4. Explorer Details View Column Header Row
    // ============================================================
    auto peers = get_peers_snapshot();
    int col_name_l = col_hdr_rect_.left + scale_dpi(12, dpi);
    int col_act_l  = col_hdr_rect_.right - scale_dpi(96, dpi);
    int col_sas_l  = col_act_l - scale_dpi(114, dpi);
    int col_addr_l = col_sas_l - scale_dpi(184, dpi);
    if (col_addr_l < col_name_l + scale_dpi(160, dpi)) {
        col_addr_l = col_name_l + scale_dpi(160, dpi);
    }

    {
        cv.draw_line((float)col_hdr_rect_.left, (float)col_hdr_rect_.bottom - 1,
                     (float)col_hdr_rect_.right, (float)col_hdr_rect_.bottom - 1, pal.border, 1.0f);
        auto draw_col = [&](int x1, int x2, const std::wstring& title, bool sep) {
            RECT r{ x1 + scale_dpi(4, dpi), col_hdr_rect_.top, x2 - scale_dpi(4, dpi), col_hdr_rect_.bottom };
            cv.draw_text(title, r, f_small, pal.text_tertiary);
            if (sep) {
                cv.draw_line((float)x2, (float)(col_hdr_rect_.top + scale_dpi(6, dpi)),
                             (float)x2, (float)(col_hdr_rect_.bottom - scale_dpi(6, dpi)), pal.border, 1.0f);
            }
        };
        draw_col(col_name_l, col_addr_l, L"设备 (" + std::to_wstring(peers.size()) + L")", true);
        draw_col(col_addr_l, col_sas_l,  L"地址", true);
        draw_col(col_sas_l,  col_act_l,  L"配对码", true);
        draw_col(col_act_l,  col_hdr_rect_.right, L"操作", false);
    }

    // ============================================================
    // 5. Explorer Details View Online Device Rows
    // ============================================================
    cv.push_clip(peers_area_rect_);
    if (peers.empty()) {
        int cy_mid = peers_area_rect_.top + scale_dpi(28, dpi);
        cv.draw_icon(icons::Phone,
                     { peers_area_rect_.left, cy_mid, peers_area_rect_.right, cy_mid + scale_dpi(34, dpi) },
                     scale_dpi_f(28.0f, dpi), pal.text_tertiary);
        RECT er1{ peers_area_rect_.left + scale_dpi(24, dpi), cy_mid + scale_dpi(40, dpi),
                  peers_area_rect_.right - scale_dpi(24, dpi), cy_mid + scale_dpi(64, dpi) };
        cv.draw_text(scanning_.load() ? L"正在扫描局域网设备..." : L"未发现局域网设备",
                     er1, f_bold, pal.text_secondary, true, D2DCanvas::Align::Center);
        RECT er2{ peers_area_rect_.left + scale_dpi(24, dpi), cy_mid + scale_dpi(66, dpi),
                  peers_area_rect_.right - scale_dpi(24, dpi), cy_mid + scale_dpi(104, dpi) };
        cv.draw_text(L"请确认手机 MT 管理器已进入接收界面，或使用上方扫码 / 配对码连接",
                     er2, f_small, pal.text_tertiary, false, D2DCanvas::Align::Center, false);
    } else {
        for (const auto& card : peer_cards_) {
            if (card.card_rect.bottom < peers_area_rect_.top || card.card_rect.top > peers_area_rect_.bottom) continue;
            const auto& p = peers[card.peer_index];
            int idx = static_cast<int>(card.peer_index);
            bool sel = (idx == selected_peer_);
            bool hov = (idx == hover_peer_idx_);
            bool ddrop = (idx == drag_over_peer_);
            bool is_pin = has_pinned_ && !pinned_fp_.empty() && p.fingerprint == pinned_fp_;
            bool is_wl = !p.fingerprint.empty() && whitelisted_fps_.count(p.fingerprint) > 0;

            COLORREF fill = CLR_INVALID;
            COLORREF stroke = CLR_INVALID;
            if (ddrop) {
                fill = pal.drop_active;
                stroke = pal.accent;
            } else if (sel) {
                fill = pal.surface_selected;
            } else if (hov) {
                fill = pal.surface_hover;
            }
            if (fill != CLR_INVALID || stroke != CLR_INVALID) {
                cv.fill_round_rect(card.card_rect, r4, fill, 1.0f, stroke, ddrop ? 1.5f : 1.0f);
            }

            // Iconic Windows 11 3px rounded left accent selection indicator pill
            if (sel || ddrop) {
                float pw = scale_dpi_f(3.0f, dpi);
                float ph = scale_dpi_f(20.0f, dpi);
                float py = (card.card_rect.top + card.card_rect.bottom - ph) * 0.5f;
                cv.fill_round_rect_f(D2D1::RectF((float)card.card_rect.left + 2.0f, py,
                                                 (float)card.card_rect.left + 2.0f + pw, py + ph),
                                     pw * 0.5f, pal.accent);
            }

            // Device vector icon badge
            int isz = scale_dpi(32, dpi);
            int ix = card.card_rect.left + scale_dpi(12, dpi);
            int iy = card.card_rect.top + (card.card_rect.bottom - card.card_rect.top - isz) / 2;
            RECT ir{ ix, iy, ix + isz, iy + isz };
            cv.fill_round_rect(ir, r6, pal.drop_bg, 1.0f, pal.border, 1.0f);
            const wchar_t* glyph = (p.device_type == "phone") ? icons::Phone
                                   : (p.device_type == "tablet" ? icons::Tablet : icons::ThisPC);
            cv.draw_icon(glyph, ir, scale_dpi_f(15.0f, dpi), pal.accent);

            // Column 1: Device Name + inline pill badges ([白名单], [默认])
            int nx = ir.right + scale_dpi(10, dpi);
            int name_max_r = col_addr_l - scale_dpi(8, dpi);
            std::wstring wname = utf8_to_wide(p.name);
            int badge_reserved = (is_wl ? scale_dpi(54, dpi) : 0) + (is_pin ? scale_dpi(48, dpi) : 0);
            int name_w = std::min<int>(name_max_r - nx - badge_reserved,
                                       static_cast<int>(cv.measure_text_width(wname, f_bold, true)) + scale_dpi(6, dpi));
            name_w = std::max<int>(name_w, scale_dpi(60, dpi));
            RECT rn{ nx, card.card_rect.top, std::min<int>(nx + name_w, name_max_r), card.card_rect.bottom };
            cv.draw_text(wname, rn, f_bold, pal.text_primary, true);

            int bx_badge = rn.right + scale_dpi(4, dpi);
            int bh_badge = scale_dpi(18, dpi);
            int by_badge = card.card_rect.top + (card.card_rect.bottom - card.card_rect.top - bh_badge) / 2;
            if (is_wl && bx_badge + scale_dpi(48, dpi) <= name_max_r) {
                RECT rwl{ bx_badge, by_badge, bx_badge + scale_dpi(48, dpi), by_badge + bh_badge };
                cv.fill_round_rect(rwl, scale_dpi_f(9.0f, dpi), pal.success_bg);
                cv.draw_text(L"白名单", rwl, scale_dpi_f(10.0f, dpi), pal.success, true, D2DCanvas::Align::Center);
                bx_badge = rwl.right + scale_dpi(4, dpi);
            }
            if (is_pin && bx_badge + scale_dpi(42, dpi) <= name_max_r) {
                RECT rpin{ bx_badge, by_badge, bx_badge + scale_dpi(42, dpi), by_badge + bh_badge };
                cv.fill_round_rect(rpin, scale_dpi_f(9.0f, dpi), pal.drop_bg, 1.0f, pal.accent, 0.8f);
                cv.draw_text(L"默认", rpin, scale_dpi_f(10.0f, dpi), pal.accent, true, D2DCanvas::Align::Center);
            }

            // Column 2: LAN IP:Port & Discovery Source
            RECT raddr{ col_addr_l + scale_dpi(4, dpi), card.card_rect.top, col_sas_l - scale_dpi(6, dpi), card.card_rect.bottom };
            std::wstring waddr = utf8_to_wide(p.host + ":" + std::to_string(p.port) + " · " + p.source);
            cv.draw_text(waddr, raddr, f_small, pal.text_secondary);

            // Column 3: 6-digit SAS Code Pill
            if (!p.pairing_code.empty()) {
                RECT rsas{ col_sas_l + scale_dpi(6, dpi), card.card_rect.top + scale_dpi(12, dpi),
                           col_act_l - scale_dpi(12, dpi), card.card_rect.bottom - scale_dpi(12, dpi) };
                cv.fill_round_rect(rsas, r4, pal.bg, 1.0f, pal.border, 1.0f);
                cv.draw_text(utf8_to_wide(p.pairing_code), rsas, f_mono, pal.accent, true, D2DCanvas::Align::Center, true, true);
            }

            // Column 4: Fluent Send Action Button
            bool btn_hov = hov && hover_peer_send_;
            COLORREF bfill = (btn_hov || ddrop) ? pal.accent_hover : (sel || hov ? pal.accent : pal.surface);
            COLORREF bstroke = (btn_hov || ddrop || sel || hov) ? pal.accent : pal.control_border;
            COLORREF bfg = (btn_hov || ddrop || sel || hov) ? pal.accent_text : pal.text_primary;
            cv.fill_round_rect(card.send_btn_rect, r4, bfill, 1.0f, bstroke, 1.0f);

            RECT rbi{ card.send_btn_rect.left + scale_dpi(10, dpi), card.send_btn_rect.top,
                      card.send_btn_rect.left + scale_dpi(24, dpi), card.send_btn_rect.bottom };
            cv.draw_icon(icons::Send, rbi, scale_dpi_f(11.5f, dpi), bfg);
            RECT rbt{ rbi.right + scale_dpi(4, dpi), card.send_btn_rect.top,
                      card.send_btn_rect.right - scale_dpi(6, dpi), card.send_btn_rect.bottom };
            cv.draw_text(ddrop ? L"松开" : L"发送", rbt, f_small, bfg, true);
        }
    }
    cv.pop_clip();

    // ============================================================
    // 6. Explorer Bottom Status Bar (28px)
    // ============================================================
    int status_h = scale_dpi(28, dpi);
    RECT sbar{ 0, ch - status_h, cw, ch };
    cv.fill_rect(sbar, pal.bg);
    cv.draw_line(0, (float)sbar.top, (float)cw, (float)sbar.top, pal.border, 1.0f);

    std::wstring cnt_txt = std::to_wstring(peers.size()) + L" 台设备";
    RECT rcnt{ scale_dpi(14, dpi), sbar.top, scale_dpi(96, dpi), sbar.bottom };
    cv.draw_text(cnt_txt, rcnt, f_small, pal.text_secondary);
    cv.draw_line((float)rcnt.right, (float)(sbar.top + scale_dpi(6, dpi)),
                 (float)rcnt.right, (float)(sbar.bottom - scale_dpi(6, dpi)), pal.control_border, 1.0f);

    int proto_w = scale_dpi(114, dpi);
    RECT rproto{ cw - proto_w - scale_dpi(12, dpi), sbar.top, cw - scale_dpi(12, dpi), sbar.bottom };
    cv.draw_text(L"MTQ5 · TLS 1.2", rproto, f_small, pal.text_tertiary, false, D2DCanvas::Align::Right);

    int stxt_right = rproto.left - scale_dpi(8, dpi);
    if (!recent_receives_.empty() && status_recent_rect_.right > status_recent_rect_.left) {
        bool hov = (hover_btn_id_ == BTN_STATUS_RECENT);
        bool is_txt = recent_receives_[0].is_text;
        cv.fill_round_rect(status_recent_rect_, r4,
                           hov ? pal.accent : pal.surface, 1.0f,
                           hov ? pal.accent : pal.control_border, 1.0f);
        COLORREF fg = hov ? pal.accent_text : pal.accent;
        RECT ri{ status_recent_rect_.left + scale_dpi(7, dpi), status_recent_rect_.top,
                 status_recent_rect_.left + scale_dpi(21, dpi), status_recent_rect_.bottom };
        cv.draw_icon(is_txt ? icons::Edit : icons::FolderOpen, ri, scale_dpi_f(11.0f, dpi), fg);
        RECT rt{ ri.right + scale_dpi(4, dpi), status_recent_rect_.top,
                 status_recent_rect_.right - scale_dpi(5, dpi), status_recent_rect_.bottom };
        cv.draw_text(is_txt ? L"查看上次文本" : L"定位上次文件", rt, scale_dpi_f(11.0f, dpi),
                     hov ? pal.accent_text : pal.text_primary, hov);
        stxt_right = status_recent_rect_.left - scale_dpi(10, dpi);
    }

    RECT stxt{ rcnt.right + scale_dpi(10, dpi), sbar.top, stxt_right, sbar.bottom };
    cv.draw_text(utf8_to_wide(status_text_), stxt, f_small, pal.text_secondary);

    cv.end_and_blit();
    EndPaint(hwnd_, &ps);
}

void MainWindow::refresh_theme() {
    auto pal = get_current_palette();
    apply_fluent_window_style(hwnd_, pal.dark, false, pal.command_bar);
    drop_window_.refresh_theme();
    toast_mgr_.refresh_theme();
    refresh_received_text_windows_theme();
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
            mm->ptMinTrackSize.x = scale_dpi(700, dpi);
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
                        ? ("已发现 " + std::to_string(n) + " 台设备")
                        : "未发现局域网设备";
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
                HWND dlg_owner = IsWindowVisible(hwnd_) ? hwnd_ : nullptr;
                bool ok = show_incoming_offer_dialog(dlg_owner, sync->offer, save_dir_, &trust_perm);
                if (ok && trust_perm && is_valid_fingerprint(sync->offer.sender_fingerprint)) {
                    add_device_to_whitelist(sync->offer.sender_fingerprint,
                                            sync->offer.sender_name,
                                            sync->offer.sender_device_type);
                    reload_whitelist_cache();
                    status_text_ = "已将 " + sync->offer.sender_name + " 加入白名单";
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
                if (!res->accepted) {
                    status_text_ = "已拒绝来自 " + res->offer.sender_name + " 的传输";
                } else if (res->ok) {
                    std::wstring now_hms = format_local_time_hms();
                    if (res->offer.is_text) {
                        size_t char_cnt = utf16_len(res->received_text);
                        status_text_ = "已接收文本 (来自 " + res->offer.sender_name + "，" +
                                       std::to_string(char_cnt) + " 字符)";

                        RecentReceiveItem rec;
                        rec.is_text      = true;
                        rec.sender_name  = res->offer.sender_name;
                        rec.title        = res->offer.title.empty()
                                           ? compute_text_preview(res->received_text)
                                           : res->offer.title;
                        rec.save_dir     = save_dir_;
                        rec.text_content = res->received_text;
                        rec.text_syntax  = res->offer.text_syntax;
                        rec.entry_count  = 1;
                        rec.total_bytes  = res->bytes_transferred;
                        rec.time_str     = now_hms;
                        record_recent_receive(std::move(rec));

                        ReceivedTextPayload payload;
                        payload.sender_name = res->offer.sender_name;
                        payload.text_utf8   = res->received_text;
                        payload.syntax      = res->offer.text_syntax;
                        payload.save_dir    = save_dir_;
                        payload.time_str    = now_hms;
                        show_received_text_window(payload);
                    } else {
                        std::wstring actual_dir = save_dir_;
                        if (!res->saved_top_paths.empty()) {
                            std::wstring pdir = get_parent_dir_of(res->saved_top_paths[0]);
                            if (!pdir.empty()) actual_dir = std::move(pdir);
                        }

                        std::string title_u8;
                        if (res->saved_top_paths.size() == 1) {
                            title_u8 = wide_to_utf8(get_path_basename(res->saved_top_paths[0]));
                        } else if (!res->saved_top_paths.empty()) {
                            title_u8 = wide_to_utf8(get_path_basename(res->saved_top_paths[0])) +
                                       " 等 " + std::to_string(res->saved_top_paths.size()) + " 项";
                        } else {
                            title_u8 = "共 " + std::to_string(res->offer.entry_count) + " 项";
                        }

                        std::string skip_note = (res->skipped_count > 0)
                            ? ("，跳过 " + std::to_string(res->skipped_count) + " 个同名文件")
                            : "";
                        status_text_ = "已接收 " + title_u8 + skip_note + " -> " + wide_to_utf8(actual_dir);

                        RecentReceiveItem rec;
                        rec.is_text       = false;
                        rec.sender_name   = res->offer.sender_name;
                        rec.title         = title_u8;
                        rec.save_dir      = actual_dir;
                        rec.saved_paths   = res->saved_top_paths;
                        rec.entry_count   = res->offer.entry_count;
                        rec.total_bytes   = res->bytes_transferred;
                        rec.skipped_count = res->skipped_count;
                        rec.time_str      = now_hms;
                        record_recent_receive(std::move(rec));

                        FileToastInfo toast;
                        toast.ok            = true;
                        toast.sender_name   = res->offer.sender_name;
                        toast.save_dir      = actual_dir;
                        toast.saved_paths   = res->saved_top_paths;
                        toast.entry_count   = res->offer.entry_count;
                        toast.total_bytes   = res->bytes_transferred;
                        toast.skipped_count = res->skipped_count;
                        toast.time_str      = now_hms;
                        toast_mgr_.show_file_toast(toast);
                    }
                } else {
                    status_text_ = "接收失败: " + res->error;
                    FileToastInfo err_toast;
                    err_toast.ok          = false;
                    err_toast.sender_name = res->offer.sender_name;
                    err_toast.error_text  = res->error;
                    err_toast.time_str    = format_local_time_hms();
                    toast_mgr_.show_file_toast(err_toast);
                }
                delete res;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
                last_deactivated_ms_ = GetTickCount64();
            }
            break;
        case WM_APP_TRAY: {
            UINT ev = LOWORD(lp);
            if (ev == WM_LBUTTONDBLCLK) {
                last_tray_dblclk_ms_ = GetTickCount64();
                ShowWindow(hwnd_, SW_RESTORE);
                ShowWindow(hwnd_, SW_SHOW);
                SetForegroundWindow(hwnd_);
            } else if (ev == WM_LBUTTONUP) {
                // Ignore the trailing WM_LBUTTONUP right after a double-click
                if (GetTickCount64() - last_tray_dblclk_ms_ > 250) {
                    if (!IsWindowVisible(hwnd_) || IsIconic(hwnd_)) {
                        ShowWindow(hwnd_, SW_RESTORE);
                        ShowWindow(hwnd_, SW_SHOW);
                        SetForegroundWindow(hwnd_);
                    } else if (GetForegroundWindow() == hwnd_ ||
                               (GetTickCount64() - last_deactivated_ms_) < 400) {
                        ShowWindow(hwnd_, SW_HIDE);
                    } else {
                        SetForegroundWindow(hwnd_);
                    }
                }
            } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                show_tray_menu();
            } else if (ev == NIN_BALLOONUSERCLICK) {
                if (!recent_receives_.empty()) {
                    open_recent_receive(0);
                } else {
                    ShowWindow(hwnd_, SW_RESTORE);
                    ShowWindow(hwnd_, SW_SHOW);
                    SetForegroundWindow(hwnd_);
                }
            }
            return 0;
        }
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
                for (const auto& b : addr_btns_) {
                    if (PtInRect(&b.rect, pt)) { new_btn = b.id; break; }
                }
            }
            if (!new_btn) {
                for (const auto& b : queue_btns_) {
                    if (PtInRect(&b.rect, pt)) { new_btn = b.id; break; }
                }
            }
            if (!new_btn && status_recent_rect_.right > status_recent_rect_.left &&
                PtInRect(&status_recent_rect_, pt)) {
                new_btn = BTN_STATUS_RECENT;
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
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (hover_btn_id_ != 0 || hover_peer_idx_ != -1 || hover_peer_send_) {
                hover_btn_id_ = 0;
                hover_peer_idx_ = -1;
                hover_peer_send_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            for (const auto& b : toolbar_btns_) {
                if (PtInRect(&b.rect, pt)) { on_toolbar_click(b.id, b.rect); return 0; }
            }
            for (const auto& b : addr_btns_) {
                if (PtInRect(&b.rect, pt)) { on_toolbar_click(b.id, b.rect); return 0; }
            }
            for (const auto& b : queue_btns_) {
                if (PtInRect(&b.rect, pt)) { on_toolbar_click(b.id, b.rect); return 0; }
            }
            if (status_recent_rect_.right > status_recent_rect_.left &&
                PtInRect(&status_recent_rect_, pt)) {
                on_toolbar_click(BTN_STATUS_RECENT, status_recent_rect_);
                return 0;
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
            int total_h = static_cast<int>(get_peers_snapshot().size()) * scale_dpi(52, dpi);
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
                    show_tray_balloon(L"MT 文件快传",
                                      L"已最小化到系统托盘，右键图标可打开菜单或退出。");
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
