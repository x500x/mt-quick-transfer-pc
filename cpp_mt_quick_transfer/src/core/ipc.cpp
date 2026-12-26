#include "core/ipc.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#include <shlobj.h>
#include <shlwapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <sstream>

namespace mtqt {

namespace {

std::string escape_tsv(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\t' || c == '\r' || c == '\n') out.push_back(' ');
        else out.push_back(c);
    }
    return out;
}

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = line.find('\t', start);
        if (pos == std::string::npos) {
            parts.push_back(line.substr(start));
            break;
        }
        parts.push_back(line.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

std::string serialize_peer_line(const PeerEndpoint& p) {
    std::ostringstream oss;
    oss << escape_tsv(p.name) << '\t'
        << escape_tsv(p.fingerprint) << '\t'
        << escape_tsv(p.host) << '\t'
        << p.port << '\t'
        << escape_tsv(p.device_type) << '\t'
        << escape_tsv(p.source) << '\t'
        << escape_tsv(p.pairing_code);
    return oss.str();
}

bool parse_peer_line(const std::string& line, PeerEndpoint& out) {
    auto parts = split_tabs(line);
    if (parts.size() < 4) return false;
    out.name = parts[0];
    out.fingerprint = parts[1];
    out.host = parts[2];
    int port = std::atoi(parts[3].c_str());
    if (port <= 0 || port > 65535) return false;
    out.port = static_cast<uint16_t>(port);
    out.device_type = parts.size() > 4 ? parts[4] : "unknown";
    out.source = parts.size() > 5 ? parts[5] : "udp";
    out.pairing_code = parts.size() > 6 ? parts[6] : "";
    return true;
}

bool reg_set_sz(HKEY root, const std::wstring& subkey, const wchar_t* value_name, const std::wstring& data) {
    HKEY hk = nullptr;
    LONG rc = RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr);
    if (rc != ERROR_SUCCESS) return false;
    DWORD cb = static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t));
    rc = RegSetValueExW(hk, value_name, 0, REG_SZ, reinterpret_cast<const BYTE*>(data.c_str()), cb);
    RegCloseKey(hk);
    return rc == ERROR_SUCCESS;
}

void reg_delete_tree_ignore_missing(HKEY root, const std::wstring& subkey) {
    RegDeleteTreeW(root, subkey.c_str());
}

} // namespace

std::wstring get_executable_dir() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0) return L".";
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

std::wstring get_app_data_dir() {
    wchar_t* local_app_data = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app_data)) && local_app_data) {
        dir = std::wstring(local_app_data) + L"\\MTQuickTransfer";
        CoTaskMemFree(local_app_data);
    } else {
        dir = L".\\MTQuickTransfer_data";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring get_peers_cache_path() {
    return get_app_data_dir() + L"\\peers_cache.tsv";
}

bool get_direct_takeover_mode() {
    DWORD val = 1;
    DWORD cb = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_APP_SUBKEY, L"DirectTakeover",
                     RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val != 0;
    }
    return true; // Default: direct dynamic flyout takeover by MTQuickTransfer.exe!
}

void set_direct_takeover_mode(bool enabled) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_SUBKEY, 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        DWORD v = enabled ? 1u : 0u;
        RegSetValueExW(hk, L"DirectTakeover", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
        RegCloseKey(hk);
    }
}

std::wstring get_default_save_dir() {
    wchar_t* dl = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &dl)) && dl) {
        dir = std::wstring(dl) + L"\\MTQuickTransfer";
        CoTaskMemFree(dl);
    } else {
        dir = get_app_data_dir() + L"\\Received";
    }
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir;
}

std::wstring get_save_dir() {
    wchar_t buf[32768]{};
    DWORD cb = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_APP_SUBKEY, L"SaveDir",
                     RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS && buf[0] != L'\0') {
        std::wstring dir(buf);
        while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        return dir;
    }
    return get_default_save_dir();
}

void set_save_dir(const std::wstring& dir) {
    if (dir.empty()) return;
    std::wstring clean = dir;
    while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) clean.pop_back();
    SHCreateDirectoryExW(nullptr, clean.c_str(), nullptr);
    reg_set_sz(HKEY_CURRENT_USER, REG_APP_SUBKEY, L"SaveDir", clean);
}

ConflictPolicy get_conflict_policy() {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_APP_SUBKEY, L"ConflictPolicy",
                     RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        if (val <= 2) return static_cast<ConflictPolicy>(val);
    }
    return ConflictPolicy::AutoRename;
}

void set_conflict_policy(ConflictPolicy policy) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_SUBKEY, 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        DWORD v = static_cast<DWORD>(policy);
        RegSetValueExW(hk, L"ConflictPolicy", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
        RegCloseKey(hk);
    }
}

bool get_auto_receive_enabled() {
    DWORD val = 1;
    DWORD cb = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_APP_SUBKEY, L"AutoReceive",
                     RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val != 0;
    }
    return true; // Default ON so mobile MT Manager can discover this PC immediately!
}

void set_auto_receive_enabled(bool enabled) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_SUBKEY, 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        DWORD v = enabled ? 1u : 0u;
        RegSetValueExW(hk, L"AutoReceive", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
        RegCloseKey(hk);
    }
}

bool get_autostart_enabled() {
    wchar_t buf[2048]{};
    DWORD cb = sizeof(buf);
    return RegGetValueW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                        L"MTQuickTransfer",
                        RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS && buf[0] != L'\0';
}

bool set_autostart_enabled(bool enabled) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                        0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    bool ok = false;
    if (enabled) {
        wchar_t exe[MAX_PATH]{};
        DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n > 0) {
            std::wstring cmd = L"\"" + std::wstring(exe, n) + L"\" --tray";
            DWORD cb = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
            ok = (RegSetValueExW(hk, L"MTQuickTransfer", 0, REG_SZ,
                                 reinterpret_cast<const BYTE*>(cmd.c_str()), cb) == ERROR_SUCCESS);
        }
    } else {
        LONG rc = RegDeleteValueW(hk, L"MTQuickTransfer");
        ok = (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
    }
    RegCloseKey(hk);
    return ok;
}

void promote_windows11_tray_icon() {
    // On Windows 11, promote our tray icon out of the hidden "^" overflow tray on first run
    // (only sets IsPromoted=1 when the user hasn't explicitly configured IsPromoted yet).
    wchar_t exe[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0) return;
    std::wstring exe_lower(exe, n);
    std::transform(exe_lower.begin(), exe_lower.end(), exe_lower.begin(), ::towlower);

    HKEY hRoot = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &hRoot) != ERROR_SUCCESS) {
        return;
    }
    for (DWORD idx = 0; ; ++idx) {
        wchar_t subname[256]{};
        DWORD sublen = 256;
        if (RegEnumKeyExW(hRoot, idx, subname, &sublen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hRoot, subname, 0, KEY_READ | KEY_SET_VALUE, &hSub) != ERROR_SUCCESS) continue;
        wchar_t path_buf[1024]{};
        DWORD cb = sizeof(path_buf);
        DWORD type = 0;
        if (RegQueryValueExW(hSub, L"ExecutablePath", nullptr, &type, reinterpret_cast<BYTE*>(path_buf), &cb) == ERROR_SUCCESS &&
            type == REG_SZ) {
            std::wstring p(path_buf);
            std::transform(p.begin(), p.end(), p.begin(), ::towlower);
            if (p == exe_lower || p.find(L"\\mtquicktransfer.exe") != std::wstring::npos) {
                DWORD promoted = 0;
                DWORD pcb = sizeof(promoted);
                if (RegQueryValueExW(hSub, L"IsPromoted", nullptr, nullptr, reinterpret_cast<BYTE*>(&promoted), &pcb) != ERROR_SUCCESS) {
                    DWORD one = 1;
                    RegSetValueExW(hSub, L"IsPromoted", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
                }
            }
        }
        RegCloseKey(hSub);
    }
    RegCloseKey(hRoot);
}

namespace {

std::mutex g_whitelist_mtx;

std::string current_local_timestamp() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::vector<WhitelistedDevice> load_whitelist_unlocked() {
    std::vector<WhitelistedDevice> result;
    std::wstring path = get_app_data_dir() + L"\\whitelist.tsv";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return result;

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 4 * 1024 * 1024) {
        CloseHandle(h);
        return result;
    }
    std::string content(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD got = 0;
    ReadFile(h, content.data(), static_cast<DWORD>(content.size()), &got, nullptr);
    CloseHandle(h);
    content.resize(got);

    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        auto parts = split_tabs(line);
        if (parts.size() < 2) continue;
        if (!is_valid_fingerprint(parts[0])) continue;
        WhitelistedDevice d;
        d.fingerprint = parts[0];
        d.name = parts[1].empty() ? "未知设备" : parts[1];
        d.device_type = parts.size() > 2 ? normalize_device_type(parts[2]) : "unknown";
        d.added_at = parts.size() > 3 ? parts[3] : "";
        result.push_back(std::move(d));
    }
    return result;
}

bool save_whitelist_unlocked(const std::vector<WhitelistedDevice>& items) {
    std::wstring target = get_app_data_dir() + L"\\whitelist.tsv";
    std::wstring tmp = target + L".tmp";

    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    std::ostringstream oss;
    oss << "#MTQT_WHITELIST_V1\n";
    for (const auto& d : items) {
        if (!is_valid_fingerprint(d.fingerprint)) continue;
        oss << escape_tsv(d.fingerprint) << '\t'
            << escape_tsv(d.name) << '\t'
            << escape_tsv(normalize_device_type(d.device_type)) << '\t'
            << escape_tsv(d.added_at) << '\n';
    }
    std::string content = oss.str();
    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);
    if (!ok || written != content.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

} // namespace

std::wstring get_whitelist_path() {
    return get_app_data_dir() + L"\\whitelist.tsv";
}

std::vector<WhitelistedDevice> load_whitelist() {
    std::lock_guard<std::mutex> lk(g_whitelist_mtx);
    return load_whitelist_unlocked();
}

bool save_whitelist(const std::vector<WhitelistedDevice>& items) {
    std::lock_guard<std::mutex> lk(g_whitelist_mtx);
    return save_whitelist_unlocked(items);
}

bool is_device_whitelisted(const std::string& fingerprint) {
    if (!is_valid_fingerprint(fingerprint)) return false;
    std::lock_guard<std::mutex> lk(g_whitelist_mtx);
    auto items = load_whitelist_unlocked();
    for (const auto& d : items) {
        if (d.fingerprint == fingerprint) return true;
    }
    return false;
}

bool add_device_to_whitelist(const std::string& fingerprint,
                             const std::string& name,
                             const std::string& device_type) {
    if (!is_valid_fingerprint(fingerprint)) return false;
    std::lock_guard<std::mutex> lk(g_whitelist_mtx);
    auto items = load_whitelist_unlocked();
    std::string clean_name = sanitize_device_name(name);
    std::string clean_type = normalize_device_type(device_type);
    for (auto& d : items) {
        if (d.fingerprint == fingerprint) {
            d.name = clean_name;
            d.device_type = clean_type;
            if (d.added_at.empty()) d.added_at = current_local_timestamp();
            return save_whitelist_unlocked(items);
        }
    }
    WhitelistedDevice d;
    d.fingerprint = fingerprint;
    d.name = clean_name;
    d.device_type = clean_type;
    d.added_at = current_local_timestamp();
    items.push_back(std::move(d));
    return save_whitelist_unlocked(items);
}

bool remove_device_from_whitelist(const std::string& fingerprint) {
    if (fingerprint.empty()) return false;
    std::lock_guard<std::mutex> lk(g_whitelist_mtx);
    auto items = load_whitelist_unlocked();
    size_t before = items.size();
    items.erase(std::remove_if(items.begin(), items.end(), [&](const WhitelistedDevice& d) {
        return d.fingerprint == fingerprint;
    }), items.end());
    if (items.size() == before) return false;
    return save_whitelist_unlocked(items);
}

bool clear_whitelist() {
    std::lock_guard<std::mutex> lk(g_whitelist_mtx);
    return save_whitelist_unlocked({});
}

bool save_peers_cache(const std::vector<PeerEndpoint>& peers) {
    std::wstring target = get_peers_cache_path();
    std::wstring tmp = target + L".tmp";

    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    auto now = std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();

    std::ostringstream oss;
    oss << "#MTQT_PEERS_V1\t" << now << "\n";
    for (const auto& p : peers) {
        oss << serialize_peer_line(p) << "\n";
    }
    std::string content = oss.str();
    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);
    if (!ok || written != content.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

std::vector<PeerEndpoint> load_peers_cache(int max_age_seconds) {
    std::vector<PeerEndpoint> result;
    std::wstring path = get_peers_cache_path();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return result;

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 1024 * 1024) {
        CloseHandle(h);
        return result;
    }
    std::string content(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD got = 0;
    ReadFile(h, content.data(), static_cast<DWORD>(content.size()), &got, nullptr);
    CloseHandle(h);
    content.resize(got);

    std::istringstream iss(content);
    std::string line;
    bool first = true;
    auto now = std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();

    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty()) continue;
        if (first) {
            first = false;
            if (line.rfind("#MTQT_PEERS_V1\t", 0) == 0) {
                long long ts = std::atoll(line.c_str() + 15);
                if (max_age_seconds > 0 && (now - ts) > max_age_seconds) {
                    return {};
                }
                continue;
            }
        }
        PeerEndpoint p;
        if (parse_peer_line(line, p)) {
            result.push_back(std::move(p));
        }
    }
    return result;
}

std::wstring write_temp_path_list(const std::vector<std::wstring>& paths) {
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    std::string id = generate_uuid_v4();
    std::wstring file_path = std::wstring(temp_dir) + L"mtqt_sel_" + utf8_to_wide(id) + L".txt";

    HANDLE h = CreateFileW(file_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};

    std::string content;
    for (const auto& p : paths) {
        content += wide_to_utf8(p);
        content += "\n";
    }
    DWORD written = 0;
    WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);
    return file_path;
}

std::vector<std::wstring> read_path_list_file(const std::wstring& file_path, bool delete_after) {
    std::vector<std::wstring> paths;
    HANDLE h = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return paths;

    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 32 * 1024 * 1024) {
        std::string content(static_cast<size_t>(sz.QuadPart), '\0');
        DWORD got = 0;
        ReadFile(h, content.data(), static_cast<DWORD>(content.size()), &got, nullptr);
        content.resize(got);

        if (content.size() >= 3 &&
            static_cast<uint8_t>(content[0]) == 0xEF &&
            static_cast<uint8_t>(content[1]) == 0xBB &&
            static_cast<uint8_t>(content[2]) == 0xBF) {
            content.erase(0, 3);
        }
        std::istringstream iss(content);
        std::string line;
        while (std::getline(iss, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (!line.empty()) {
                paths.push_back(utf8_to_wide(line));
            }
        }
    }
    CloseHandle(h);
    if (delete_after) {
        DeleteFileW(file_path.c_str());
    }
    return paths;
}

// ============================================================
// Named Pipe IPC Server (Cross-IL Security Descriptor)
// ============================================================

IpcServer::~IpcServer() {
    stop();
}

bool IpcServer::start() {
    stop_ = false;
    thread_ = std::thread(&IpcServer::loop, this);
    return true;
}

void IpcServer::stop() {
    if (stop_.exchange(true)) return;
    HANDLE h = CreateFileW(IPC_PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        const char* bye = "PING\n";
        DWORD w = 0;
        WriteFile(h, bye, 5, &w, nullptr);
        CloseHandle(h);
    }
    if (thread_.joinable()) thread_.join();
    for (int i = 0; i < 40 && active_clients_.load() > 0; ++i) {
        Sleep(25);
    }
}

void IpcServer::loop() {
    // Allow connections across Medium / High Integrity Level (explorer.exe <-> MTQuickTransfer.exe)
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    SECURITY_ATTRIBUTES* psa = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;AU)(A;;GA;;;BA)(A;;GA;;;SY)S:(ML;;NW;;;LW)",
            SDDL_REVISION_1, &sd, nullptr)) {
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        psa = &sa;
    }

    while (!stop_.load()) {
        HANDLE pipe = CreateNamedPipeW(
            IPC_PIPE_NAME,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            65536,
            65536,
            1000,
            psa);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(200);
            continue;
        }
        BOOL connected = ConnectNamedPipe(pipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (connected && !stop_.load()) {
            // Handle client on a detached thread so concurrent Explorer probes never serialize/block!
            active_clients_.fetch_add(1);
            std::thread([this, pipe]() {
                handle_client(pipe);
                FlushFileBuffers(pipe);
                DisconnectNamedPipe(pipe);
                CloseHandle(pipe);
                active_clients_.fetch_sub(1);
            }).detach();
        } else {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
        }
    }
    if (sd) LocalFree(sd);
}

void IpcServer::handle_client(void* pipe_handle) {
    HANDLE pipe = static_cast<HANDLE>(pipe_handle);
    std::string req;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(pipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
        req.append(buf, got);
        if (req.find('\n') != std::string::npos || req.size() > 65536) break;
    }
    while (!req.empty() && (req.back() == '\r' || req.back() == '\n')) req.pop_back();
    if (req.empty()) return;

    std::string resp = "ERR\n";
    if (req == "PING") {
        resp = "PONG\n";
    } else if (req == "GET_PEERS" || req == "GET_PEERS_LIVE") {
        std::ostringstream oss;
        oss << "OK\n";
        std::vector<PeerEndpoint> peers;
        if (req == "GET_PEERS_LIVE" && on_get_peers_live_) {
            peers = on_get_peers_live_();
        } else if (on_get_peers_) {
            peers = on_get_peers_();
        }
        for (const auto& p : peers) {
            oss << serialize_peer_line(p) << "\n";
        }
        oss << "END\n";
        resp = oss.str();
    } else if (req == "SHOW_MAIN") {
        if (on_show_main_) on_show_main_();
        resp = "OK\n";
    } else if (req == "SHOW_DROP") {
        if (on_show_drop_) on_show_drop_();
        resp = "OK\n";
    } else if (req == "RESCAN") {
        if (on_rescan_) on_rescan_();
        resp = "OK\n";
    } else if (req.rfind("QUICK_FLYOUT\t", 0) == 0) {
        auto parts = split_tabs(req);
        if (parts.size() >= 4) {
            IpcSendRequest sr;
            sr.mode = "flyout";
            sr.cursor_x = std::atoi(parts[1].c_str());
            sr.cursor_y = std::atoi(parts[2].c_str());
            std::wstring list_path = utf8_to_wide(parts[3]);
            sr.paths = read_path_list_file(list_path, true);
            if (!sr.paths.empty() && on_send_files_) {
                on_send_files_(sr);
                resp = "OK\n";
            }
        }
    } else if (req.rfind("SEND_LIST\t", 0) == 0) {
        auto parts = split_tabs(req);
        if (parts.size() >= 4) {
            IpcSendRequest sr;
            sr.target_spec = parts[1];
            sr.mode = parts[2];
            std::wstring list_path = utf8_to_wide(parts[3]);
            sr.paths = read_path_list_file(list_path, true);
            if (!sr.paths.empty() && on_send_files_) {
                on_send_files_(sr);
                resp = "OK\n";
            }
        }
    }

    DWORD written = 0;
    WriteFile(pipe, resp.data(), static_cast<DWORD>(resp.size()), &written, nullptr);
}

// ============================================================
// Named Pipe IPC Client
// ============================================================

static bool ipc_transact(const std::string& request, std::string& response, int timeout_ms) {
    if (!WaitNamedPipeW(IPC_PIPE_NAME, static_cast<DWORD>(timeout_ms))) {
        return false;
    }
    HANDLE pipe = CreateFileW(IPC_PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    BOOL ok = WriteFile(pipe, request.data(), static_cast<DWORD>(request.size()), &written, nullptr);
    if (!ok || written != request.size()) {
        CloseHandle(pipe);
        return false;
    }

    response.clear();
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(pipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
        response.append(buf, got);
        if (response.size() > 262144) break;
    }
    CloseHandle(pipe);
    return !response.empty();
}

bool ipc_query_peers(std::vector<PeerEndpoint>& out_peers, int timeout_ms, bool live) {
    out_peers.clear();
    std::string resp;
    if (!ipc_transact(live ? "GET_PEERS_LIVE\n" : "GET_PEERS\n", resp, timeout_ms)) return false;

    std::istringstream iss(resp);
    std::string line;
    if (!std::getline(iss, line)) return false;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line != "OK") return false;

    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line == "END") break;
        PeerEndpoint p;
        if (parse_peer_line(line, p)) {
            out_peers.push_back(std::move(p));
        }
    }
    return true;
}

bool ipc_send_files(const std::string& target_spec, const std::string& mode,
                    const std::wstring& list_file_path, int timeout_ms) {
    std::ostringstream oss;
    oss << "SEND_LIST\t" << escape_tsv(target_spec) << "\t" << escape_tsv(mode)
        << "\t" << escape_tsv(wide_to_utf8(list_file_path)) << "\n";
    std::string resp;
    return ipc_transact(oss.str(), resp, timeout_ms) && resp.rfind("OK", 0) == 0;
}

bool ipc_quick_flyout(int x, int y, const std::wstring& list_file_path, int timeout_ms) {
    std::ostringstream oss;
    oss << "QUICK_FLYOUT\t" << x << "\t" << y << "\t" << escape_tsv(wide_to_utf8(list_file_path)) << "\n";
    std::string resp;
    return ipc_transact(oss.str(), resp, timeout_ms) && resp.rfind("OK", 0) == 0;
}

bool ipc_send_command(const std::string& cmd, int timeout_ms) {
    std::string resp;
    return ipc_transact(cmd + "\n", resp, timeout_ms) && resp.rfind("OK", 0) == 0;
}

// ============================================================
// Explorer Context Menu Shell Extension Registration
// ============================================================

bool is_shell_extension_registered() {
    std::wstring key = std::wstring(L"Software\\Classes\\CLSID\\") + SHELLEXT_CLSID_STR + L"\\InprocServer32";
    for (HKEY root : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER }) {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) continue;
        wchar_t buf[MAX_PATH]{};
        DWORD cb = sizeof(buf);
        DWORD type = 0;
        LONG rc = RegQueryValueExW(hk, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb);
        RegCloseKey(hk);
        if (rc == ERROR_SUCCESS && type == REG_SZ && buf[0] != L'\0' &&
            GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES) {
            return true;
        }
    }
    return false;
}

bool register_shell_extension(const std::wstring& dll_path, const std::wstring& exe_path, std::string* err) {
    if (GetFileAttributesW(dll_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (err) *err = "找不到 Shell 扩展 DLL: " + wide_to_utf8(dll_path);
        return false;
    }
    std::wstring clsid_key = std::wstring(L"Software\\Classes\\CLSID\\") + SHELLEXT_CLSID_STR;
    std::wstring inproc_key = clsid_key + L"\\InprocServer32";

    bool hklm_ok = true;
    hklm_ok &= reg_set_sz(HKEY_LOCAL_MACHINE, clsid_key, nullptr, L"MT Quick Transfer Context Menu");
    hklm_ok &= reg_set_sz(HKEY_LOCAL_MACHINE, inproc_key, nullptr, dll_path);
    hklm_ok &= reg_set_sz(HKEY_LOCAL_MACHINE, inproc_key, L"ThreadingModel", L"Apartment");
    hklm_ok &= reg_set_sz(HKEY_LOCAL_MACHINE,
                          L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
                          SHELLEXT_CLSID_STR, L"MT Quick Transfer Context Menu");
    hklm_ok &= reg_set_sz(HKEY_LOCAL_MACHINE,
                          L"Software\\Classes\\AllFilesystemObjects\\shellex\\ContextMenuHandlers\\MTQuickTransfer",
                          nullptr, SHELLEXT_CLSID_STR);

    if (hklm_ok) {
        reg_delete_tree_ignore_missing(HKEY_LOCAL_MACHINE, L"Software\\Classes\\*\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(HKEY_LOCAL_MACHINE, L"Software\\Classes\\Directory\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(HKEY_CURRENT_USER, L"Software\\Classes\\*\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(HKEY_CURRENT_USER, L"Software\\Classes\\Directory\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(HKEY_CURRENT_USER, L"Software\\Classes\\AllFilesystemObjects\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(HKEY_CURRENT_USER, clsid_key);
        reg_set_sz(HKEY_LOCAL_MACHINE, REG_APP_SUBKEY, L"ExePath", exe_path);
        reg_set_sz(HKEY_LOCAL_MACHINE, REG_APP_SUBKEY, L"DllPath", dll_path);
    } else {
        bool hkcu_ok = true;
        hkcu_ok &= reg_set_sz(HKEY_CURRENT_USER, clsid_key, nullptr, L"MT Quick Transfer Context Menu");
        hkcu_ok &= reg_set_sz(HKEY_CURRENT_USER, inproc_key, nullptr, dll_path);
        hkcu_ok &= reg_set_sz(HKEY_CURRENT_USER, inproc_key, L"ThreadingModel", L"Apartment");
        hkcu_ok &= reg_set_sz(HKEY_CURRENT_USER,
                              L"Software\\Classes\\AllFilesystemObjects\\shellex\\ContextMenuHandlers\\MTQuickTransfer",
                              nullptr, SHELLEXT_CLSID_STR);
        reg_delete_tree_ignore_missing(HKEY_CURRENT_USER, L"Software\\Classes\\*\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(HKEY_CURRENT_USER, L"Software\\Classes\\Directory\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        if (!hkcu_ok) {
            if (err) *err = "写入注册表项失败";
            return false;
        }
    }

    reg_set_sz(HKEY_CURRENT_USER, REG_APP_SUBKEY, L"ExePath", exe_path);
    reg_set_sz(HKEY_CURRENT_USER, REG_APP_SUBKEY, L"DllPath", dll_path);

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return true;
}

bool unregister_shell_extension(std::string* err) {
    (void)err;
    for (HKEY root : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER }) {
        reg_delete_tree_ignore_missing(root, L"Software\\Classes\\*\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(root, L"Software\\Classes\\Directory\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(root, L"Software\\Classes\\AllFilesystemObjects\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        reg_delete_tree_ignore_missing(root, std::wstring(L"Software\\Classes\\CLSID\\") + SHELLEXT_CLSID_STR);
    }
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
                      0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
        RegDeleteValueW(hk, SHELLEXT_CLSID_STR);
        RegCloseKey(hk);
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return true;
}

} // namespace mtqt
