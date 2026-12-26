#pragma once

#include "core/protocol.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mtqt {

constexpr const wchar_t* IPC_PIPE_NAME      = L"\\\\.\\pipe\\MTQuickTransfer_IPC_v1";
constexpr const wchar_t* SHELLEXT_CLSID_STR = L"{8F5C4E2A-9B31-4D7E-A6C2-3E1F9B40D521}";
constexpr const wchar_t* REG_APP_SUBKEY     = L"Software\\MTQuickTransfer";

struct IpcSendRequest {
    std::string               target_spec; // empty, fingerprint, "ip:port", or "ip:port|fp"
    std::string               mode;        // "direct", "dialog", "qr", "pair", "flyout"
    int                       cursor_x = -1;
    int                       cursor_y = -1;
    std::vector<std::wstring> paths;
};

// Persistent peer cache in %LOCALAPPDATA%\MTQuickTransfer\peers_cache.tsv
std::wstring              get_app_data_dir();
std::wstring              get_peers_cache_path();
bool                      save_peers_cache(const std::vector<PeerEndpoint>& peers);
std::vector<PeerEndpoint> load_peers_cache(int max_age_seconds = 300);

// Path list temp file helpers (UTF-8, one path per line)
std::wstring              write_temp_path_list(const std::vector<std::wstring>& paths);
std::vector<std::wstring> read_path_list_file(const std::wstring& file_path, bool delete_after = false);

// Right-click takeover preference (true = single-click direct dynamic flyout takeover; false = live cascading submenu)
bool get_direct_takeover_mode();
void set_direct_takeover_mode(bool enabled);

// Persistent receiver settings (HKCU\Software\MTQuickTransfer)
std::wstring   get_default_save_dir();
std::wstring   get_save_dir();
void           set_save_dir(const std::wstring& dir);
ConflictPolicy get_conflict_policy();
void           set_conflict_policy(ConflictPolicy policy);
bool           get_auto_receive_enabled();
void           set_auto_receive_enabled(bool enabled);
bool           get_autostart_enabled();
bool           set_autostart_enabled(bool enabled);
void           promote_windows11_tray_icon();

// Permanent receive whitelist (%LOCALAPPDATA%\MTQuickTransfer\whitelist.tsv)
struct WhitelistedDevice {
    std::string fingerprint;
    std::string name;
    std::string device_type = "unknown";
    std::string added_at;
};

std::wstring                   get_whitelist_path();
std::vector<WhitelistedDevice> load_whitelist();
bool                           save_whitelist(const std::vector<WhitelistedDevice>& items);
bool                           is_device_whitelisted(const std::string& fingerprint);
bool                           add_device_to_whitelist(const std::string& fingerprint,
                                                       const std::string& name,
                                                       const std::string& device_type = "unknown");
bool                           remove_device_from_whitelist(const std::string& fingerprint);
bool                           clear_whitelist();

// Named Pipe IPC server (runs inside main GUI / tray process, cross-IL accessible by Explorer)
class IpcServer {
public:
    using GetPeersCallback  = std::function<std::vector<PeerEndpoint>()>;
    using SendFilesCallback = std::function<void(const IpcSendRequest&)>;
    using ActionCallback    = std::function<void()>;

    IpcServer() = default;
    ~IpcServer();

    void set_on_get_peers(GetPeersCallback cb) { on_get_peers_ = std::move(cb); }
    void set_on_get_peers_live(GetPeersCallback cb) { on_get_peers_live_ = std::move(cb); }
    void set_on_send_files(SendFilesCallback cb) { on_send_files_ = std::move(cb); }
    void set_on_show_main(ActionCallback cb) { on_show_main_ = std::move(cb); }
    void set_on_show_drop(ActionCallback cb) { on_show_drop_ = std::move(cb); }
    void set_on_rescan(ActionCallback cb) { on_rescan_ = std::move(cb); }

    bool start();
    void stop();

private:
    void loop();
    void handle_client(void* pipe_handle);

    std::atomic<bool> stop_{ false };
    std::atomic<int>  active_clients_{ 0 };
    std::thread       thread_;
    GetPeersCallback  on_get_peers_;
    GetPeersCallback  on_get_peers_live_;
    SendFilesCallback on_send_files_;
    ActionCallback    on_show_main_;
    ActionCallback    on_show_drop_;
    ActionCallback    on_rescan_;
};

// Named Pipe IPC clients
bool ipc_query_peers(std::vector<PeerEndpoint>& out_peers, int timeout_ms = 50, bool live = false);
bool ipc_send_files(const std::string& target_spec, const std::string& mode,
                    const std::wstring& list_file_path, int timeout_ms = 350);
bool ipc_quick_flyout(int x, int y, const std::wstring& list_file_path, int timeout_ms = 350);
bool ipc_send_command(const std::string& cmd, int timeout_ms = 200);

// Explorer Context Menu Shell Extension registration (prefers HKLM when elevated, HKCU fallback)
bool is_shell_extension_registered();
bool register_shell_extension(const std::wstring& dll_path, const std::wstring& exe_path, std::string* err = nullptr);
bool unregister_shell_extension(std::string* err = nullptr);
std::wstring get_executable_dir();

} // namespace mtqt
