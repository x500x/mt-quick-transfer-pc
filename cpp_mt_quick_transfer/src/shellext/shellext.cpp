#include "shellext/shellext.h"
#include "shellext/mt_menu_icon_data.h"

#include <shellapi.h>
#include <shlwapi.h>
#include <strsafe.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace {

HMODULE            g_hinst = nullptr;
std::atomic<LONG>  g_dll_refs{ 0 };

struct CachedPeer {
    std::string name;
    std::string fingerprint;
    std::string host;
    uint16_t    port = 0;
    std::string device_type;
    std::string source;
    std::string pairing_code;
};

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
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

bool parse_peer_tsv(const std::string& line, CachedPeer& out) {
    auto parts = split_tabs(line);
    if (parts.size() < 4) return false;
    out.name = parts[0];
    out.fingerprint = parts[1];
    out.host = parts[2];
    int p = atoi(parts[3].c_str());
    if (p <= 0 || p > 65535) return false;
    out.port = static_cast<uint16_t>(p);
    out.device_type = parts.size() > 4 ? parts[4] : "unknown";
    out.source = parts.size() > 5 ? parts[5] : "udp";
    out.pairing_code = parts.size() > 6 ? parts[6] : "";
    return true;
}

bool is_direct_takeover_enabled() {
    DWORD val = 1;
    DWORD cb = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegAppSubkey, L"DirectTakeover",
                     RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val != 0;
    }
    return true;
}

// Fast Named Pipe query to get live online receivers from MTQuickTransfer.exe
bool query_live_peers_ipc(std::vector<CachedPeer>& out, bool live_burst = false, DWORD wait_ms = 40) {
    out.clear();
    if (!WaitNamedPipeW(kIpcPipeName, wait_ms)) return false;
    HANDLE pipe = CreateFileW(kIpcPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return false;

    const char* req = live_burst ? "GET_PEERS_LIVE\n" : "GET_PEERS\n";
    DWORD req_len = static_cast<DWORD>(strlen(req));
    DWORD written = 0;
    if (!WriteFile(pipe, req, req_len, &written, nullptr) || written != req_len) {
        CloseHandle(pipe);
        return false;
    }

    std::string resp;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(pipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
        resp.append(buf, got);
        if (resp.size() > 131072) break;
    }
    CloseHandle(pipe);

    std::istringstream iss(resp);
    std::string line;
    if (!std::getline(iss, line)) return false;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line != "OK") return false;

    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line == "END") break;
        CachedPeer cp;
        if (parse_peer_tsv(line, cp)) out.push_back(std::move(cp));
    }
    return true;
}

// Fallback: read %LOCALAPPDATA%\MTQuickTransfer\peers_cache.tsv if IPC server isn't running
std::vector<CachedPeer> load_cached_peers_file() {
    std::vector<CachedPeer> out;
    wchar_t* lad = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &lad)) || !lad) return out;
    std::wstring path = std::wstring(lad) + L"\\MTQuickTransfer\\peers_cache.tsv";
    CoTaskMemFree(lad);

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;

    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 262144) {
        std::string content(static_cast<size_t>(sz.QuadPart), '\0');
        DWORD got = 0;
        ReadFile(h, content.data(), static_cast<DWORD>(content.size()), &got, nullptr);
        content.resize(got);
        std::istringstream iss(content);
        std::string line;
        while (std::getline(iss, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            CachedPeer cp;
            if (parse_peer_tsv(line, cp)) out.push_back(std::move(cp));
        }
    }
    CloseHandle(h);
    return out;
}

std::wstring find_exe_path() {
    for (HKEY root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE }) {
        wchar_t buf[MAX_PATH]{};
        DWORD cb = sizeof(buf);
        if (RegGetValueW(root, kRegAppSubkey, L"ExePath",
                         RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS && buf[0]) {
            if (GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES) return buf;
        }
    }
    wchar_t dll_path[MAX_PATH]{};
    if (GetModuleFileNameW(g_hinst, dll_path, MAX_PATH) > 0) {
        std::wstring dir(dll_path);
        size_t pos = dir.find_last_of(L"\\/");
        if (pos != std::wstring::npos) {
            std::wstring candidate = dir.substr(0, pos + 1) + L"MTQuickTransfer.exe";
            if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) return candidate;
        }
    }
    return L"MTQuickTransfer.exe";
}

void wake_background_daemon() {
    std::wstring exe = find_exe_path();
    std::wstring cmd = L"\"" + exe + L"\" --tray";
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    if (CreateProcessW(exe.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

std::vector<CachedPeer> get_available_peers(bool live_burst = false) {
    std::vector<CachedPeer> peers;
    bool ipc_ok = query_live_peers_ipc(peers, live_burst, live_burst ? 550 : 35);
    if (!ipc_ok && live_burst) {
        // Auto-wake MTQuickTransfer.exe --tray dynamically and wait briefly for its first live burst
        wake_background_daemon();
        for (int attempt = 0; attempt < 8; ++attempt) {
            Sleep(60);
            if (query_live_peers_ipc(peers, true, 500)) {
                ipc_ok = true;
                break;
            }
        }
    }
    if (!ipc_ok) {
        peers = load_cached_peers_file();
    }
    if (peers.size() > 16) peers.resize(16);
    return peers;
}

std::wstring write_selection_temp_file(const std::vector<std::wstring>& paths) {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    static std::atomic<uint32_t> seq{ 0 };
    wchar_t fname[96]{};
    StringCchPrintfW(fname, 96, L"mtqt_explorer_%lu_%lu_%u.txt",
                     GetCurrentProcessId(), GetTickCount(), ++seq);
    std::wstring full = std::wstring(tmp) + fname;

    HANDLE h = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};

    std::string body;
    for (const auto& p : paths) {
        body += wide_to_utf8(p);
        body.push_back('\n');
    }
    DWORD written = 0;
    WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
    CloseHandle(h);
    return full;
}

void dispatch_send_paths(const std::vector<std::wstring>& paths,
                         const std::string& target_spec,
                         const std::string& mode,
                         int cursor_x = -1,
                         int cursor_y = -1) {
    if (paths.empty()) return;
    std::wstring list_file = write_selection_temp_file(paths);
    if (list_file.empty()) return;

    if (mode == "flyout" && (cursor_x < 0 || cursor_y < 0)) {
        POINT pt{};
        GetCursorPos(&pt);
        cursor_x = pt.x;
        cursor_y = pt.y;
    }

    // 1. Try instant Named Pipe delivery to running MTQuickTransfer tray/GUI process
    if (WaitNamedPipeW(kIpcPipeName, 160)) {
        HANDLE pipe = CreateFileW(kIpcPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            std::string req;
            if (mode == "flyout") {
                req = "QUICK_FLYOUT\t" + std::to_string(cursor_x) + "\t" + std::to_string(cursor_y) +
                      "\t" + wide_to_utf8(list_file) + "\n";
            } else {
                req = "SEND_LIST\t" + target_spec + "\t" + mode + "\t" + wide_to_utf8(list_file) + "\n";
            }
            DWORD written = 0;
            BOOL ok = WriteFile(pipe, req.data(), static_cast<DWORD>(req.size()), &written, nullptr);
            char rbuf[32]{};
            DWORD got = 0;
            if (ok && ReadFile(pipe, rbuf, sizeof(rbuf) - 1, &got, nullptr) && got >= 2 &&
                rbuf[0] == 'O' && rbuf[1] == 'K') {
                CloseHandle(pipe);
                return;
            }
            CloseHandle(pipe);
        }
    }

    // 2. Main app not running -> launch MTQuickTransfer.exe directly (starts in tray + pops up live flyout!)
    std::wstring exe = find_exe_path();
    std::wstring cmd = L"\"" + exe + L"\" --send-list \"" + list_file + L"\" --mode \"" + utf8_to_wide(mode) + L"\"";
    if (mode == "flyout") {
        cmd += L" --flyout-x " + std::to_wstring(cursor_x) + L" --flyout-y " + std::to_wstring(cursor_y);
    }
    if (!target_spec.empty()) {
        cmd += L" --target \"" + utf8_to_wide(target_spec) + L"\"";
    }
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    if (CreateProcessW(exe.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// Create a crisp DPI-matched premultiplied 32-bit ARGB MT Manager icon bitmap for Windows Explorer
HBITMAP create_menu_icon_bitmap() {
    int sm = GetSystemMetrics(SM_CXSMICON);
    int sz = 16;
    const uint32_t* src = kMtIcon16;
    if (sm >= 28) {
        sz = 32;
        src = kMtIcon32;
    } else if (sm >= 20) {
        sz = 24;
        src = kMtIcon24;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = sz;
    bmi.bmiHeader.biHeight = -sz; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hbm = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hbm || !bits) return nullptr;

    memcpy(bits, src, static_cast<size_t>(sz) * sz * sizeof(uint32_t));
    return hbm;
}

std::wstring format_peer_menu_label(const CachedPeer& p) {
    std::wstring label = utf8_to_wide(p.name) + L"  [" + utf8_to_wide(p.host) + L"]";
    if (!p.pairing_code.empty()) {
        label += L"  (" + utf8_to_wide(p.pairing_code) + L")";
    }
    return label;
}

// ============================================================
// IExplorerCommand Sub-Command & Enumerator (Modern Win11 Support)
// ============================================================

class SubExplorerCommand : public IExplorerCommand {
public:
    SubExplorerCommand(std::wstring title, std::string target_spec, std::string mode)
        : title_(std::move(title)), target_spec_(std::move(target_spec)), mode_(std::move(mode)) {
        ++g_dll_refs;
    }
    ~SubExplorerCommand() { --g_dll_refs; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IExplorerCommand) {
            *ppv = static_cast<IExplorerCommand*>(this);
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

    HRESULT STDMETHODCALLTYPE GetTitle(IShellItemArray*, LPWSTR* ppszName) override {
        return SHStrDupW(title_.c_str(), ppszName);
    }
    HRESULT STDMETHODCALLTYPE GetIcon(IShellItemArray*, LPWSTR* ppszIcon) override {
        *ppszIcon = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetToolTip(IShellItemArray*, LPWSTR* ppszInfotip) override {
        return SHStrDupW(L"使用 MT 文件快传发送所选文件或文件夹", ppszInfotip);
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalName(GUID* pguidCommandName) override {
        *pguidCommandName = GUID_NULL;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetState(IShellItemArray*, BOOL, EXPCMDSTATE* pCmdState) override {
        *pCmdState = ECS_ENABLED;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Invoke(IShellItemArray* psiItemArray, IBindCtx*) override {
        if (!psiItemArray) return S_OK;
        DWORD count = 0;
        psiItemArray->GetCount(&count);
        std::vector<std::wstring> paths;
        paths.reserve(count);
        for (DWORD i = 0; i < count; ++i) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(psiItemArray->GetItemAt(i, &item)) && item) {
                PWSTR psz = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                    paths.emplace_back(psz);
                    CoTaskMemFree(psz);
                }
                item->Release();
            }
        }
        dispatch_send_paths(paths, target_spec_, mode_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFlags(EXPCMDFLAGS* pFlags) override {
        *pFlags = ECF_DEFAULT;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumSubCommands(IEnumExplorerCommand** ppEnum) override {
        *ppEnum = nullptr;
        return E_NOTIMPL;
    }

private:
    std::atomic<ULONG> ref_{ 1 };
    std::wstring       title_;
    std::string        target_spec_;
    std::string        mode_;
};

class SubCommandEnumerator : public IEnumExplorerCommand {
public:
    explicit SubCommandEnumerator(std::vector<IExplorerCommand*> cmds) : cmds_(std::move(cmds)) {
        ++g_dll_refs;
    }
    ~SubCommandEnumerator() {
        for (auto* c : cmds_) if (c) c->Release();
        --g_dll_refs;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumExplorerCommand) {
            *ppv = static_cast<IEnumExplorerCommand*>(this);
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

    HRESULT STDMETHODCALLTYPE Next(ULONG celt, IExplorerCommand** pUICommand, ULONG* pceltFetched) override {
        ULONG fetched = 0;
        while (fetched < celt && pos_ < cmds_.size()) {
            pUICommand[fetched] = cmds_[pos_++];
            pUICommand[fetched]->AddRef();
            ++fetched;
        }
        if (pceltFetched) *pceltFetched = fetched;
        return (fetched == celt) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override {
        pos_ = std::min(cmds_.size(), pos_ + static_cast<size_t>(celt));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Reset() override {
        pos_ = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IEnumExplorerCommand** ppenum) override {
        *ppenum = nullptr;
        return E_NOTIMPL;
    }

private:
    std::atomic<ULONG>             ref_{ 1 };
    std::vector<IExplorerCommand*> cmds_;
    size_t                         pos_ = 0;
};

// ============================================================
// Main COM Shell Extension: IShellExtInit + IContextMenu3 + IExplorerCommand
// ============================================================

class MTQuickTransferContextMenu
    : public IShellExtInit,
      public IContextMenu3,
      public IExplorerCommand {
public:
    MTQuickTransferContextMenu() {
        ++g_dll_refs;
        icon_bmp_ = create_menu_icon_bitmap();
    }
    ~MTQuickTransferContextMenu() {
        if (icon_bmp_) DeleteObject(icon_bmp_);
        --g_dll_refs;
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IShellExtInit) {
            *ppv = static_cast<IShellExtInit*>(this);
        } else if (riid == IID_IContextMenu || riid == IID_IContextMenu2 || riid == IID_IContextMenu3) {
            *ppv = static_cast<IContextMenu3*>(this);
        } else if (riid == IID_IExplorerCommand) {
            *ppv = static_cast<IExplorerCommand*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    // IShellExtInit: receives ALL selected files & folders in one call!
    HRESULT STDMETHODCALLTYPE Initialize(PCIDLIST_ABSOLUTE, IDataObject* pDataObj, HKEY) override {
        selected_paths_.clear();
        if (!pDataObj) return E_INVALIDARG;

        FORMATETC fmt{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM stg{};
        if (FAILED(pDataObj->GetData(&fmt, &stg))) return E_INVALIDARG;

        HDROP hdrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
        if (hdrop) {
            UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
            selected_paths_.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
                if (len > 0) {
                    std::wstring p(len + 1, L'\0');
                    DragQueryFileW(hdrop, i, p.data(), len + 1);
                    p.resize(len);
                    // Skip whole drive roots (e.g. "C:\") so user doesn't accidentally send an entire drive
                    if (p.size() <= 3 && p.size() >= 2 && p[1] == L':') continue;
                    selected_paths_.push_back(std::move(p));
                }
            }
            GlobalUnlock(stg.hGlobal);
        }
        ReleaseStgMedium(&stg);
        return selected_paths_.empty() ? E_INVALIDARG : S_OK;
    }

    static bool menu_has_mtqt_item(HMENU hmenu) {
        if (!hmenu) return false;
        int count = GetMenuItemCount(hmenu);
        wchar_t buf[128]{};
        for (int i = 0; i < count; ++i) {
            int len = GetMenuStringW(hmenu, static_cast<UINT>(i), buf, static_cast<int>(std::size(buf)), MF_BYPOSITION);
            if (len > 0 && wcsncmp(buf, L"MT 文件快传", 7) == 0) {
                return true;
            }
        }
        return false;
    }

    // IContextMenu: either Direct Dynamic Takeover (single crisp item -> cursor-anchored live flyout)
    // or Live Cascading Submenu (triggers real-time peer burst from MTQuickTransfer.exe).
    HRESULT STDMETHODCALLTYPE QueryContextMenu(HMENU hmenu, UINT indexMenu, UINT idCmdFirst, UINT idCmdLast, UINT uFlags) override {
        // Ignore CMF_DEFAULTONLY and CMF_VERBSONLY (matches Windows CopyAsPath/SendTo on AllFilesystemObjects,
        // preventing Explorer from inserting a second copy for .lnk shortcut targets), plus HMENU dedup guard.
        if (uFlags & (CMF_DEFAULTONLY | CMF_VERBSONLY)) return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);
        if (selected_paths_.empty() || menu_has_mtqt_item(hmenu)) return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);

        actions_.clear();
        UINT cur_id = idCmdFirst;

        if (is_direct_takeover_enabled()) {
            // Instant non-blocking live count query (<= 35ms) — zero Explorer lag!
            peers_ = get_available_peers(false);
            std::wstring title = L"MT 文件快传";
            if (!peers_.empty()) {
                title += L" (" + std::to_wstring(peers_.size()) + L" 台在线)";
            }
            actions_.push_back({ 0, "", "flyout" });

            MENUITEMINFOW mii{};
            mii.cbSize = sizeof(mii);
            mii.fMask = MIIM_STRING | MIIM_ID | (icon_bmp_ ? MIIM_BITMAP : 0);
            mii.wID = cur_id++;
            mii.dwTypeData = const_cast<LPWSTR>(title.c_str());
            mii.hbmpItem = icon_bmp_;
            if (!InsertMenuItemW(hmenu, indexMenu, TRUE, &mii)) return E_FAIL;
            return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 1);
        }

        // Cascading submenu mode with live real-time burst + auto-wake
        peers_ = get_available_peers(true);

        HMENU sub = CreatePopupMenu();
        if (!sub) return E_OUTOFMEMORY;

        auto add_action = [&](const std::wstring& label, const std::string& target, const std::string& mode) {
            if (cur_id > idCmdLast) return;
            UINT offset = cur_id - idCmdFirst;
            actions_.push_back({ offset, target, mode });
            InsertMenuW(sub, static_cast<UINT>(-1), MF_BYPOSITION | MF_STRING, cur_id++, label.c_str());
        };

        add_action(L"打开快传浮窗...", "", "flyout");
        InsertMenuW(sub, static_cast<UINT>(-1), MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);

        if (peers_.empty()) {
            InsertMenuW(sub, static_cast<UINT>(-1), MF_BYPOSITION | MF_STRING | MF_GRAYED,
                        cur_id++, L"(暂无在线设备)");
        } else {
            for (const auto& p : peers_) {
                std::string spec = p.host + ":" + std::to_string(p.port) + "|" + p.fingerprint;
                add_action(format_peer_menu_label(p), spec, "direct");
            }
        }

        InsertMenuW(sub, static_cast<UINT>(-1), MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
        add_action(L"扫码发送...", "", "qr");
        add_action(L"输入配对码 / IP...", "", "pair");
        add_action(L"打开主窗口...", "", "dialog");

        std::wstring root_title = L"MT 文件快传";
        if (!peers_.empty()) {
            root_title += L" (" + std::to_wstring(peers_.size()) + L" 台在线)";
        }

        MENUITEMINFOW mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_STRING | MIIM_SUBMENU | MIIM_ID | (icon_bmp_ ? MIIM_BITMAP : 0);
        mii.wID = cur_id++;
        mii.hSubMenu = sub;
        mii.dwTypeData = const_cast<LPWSTR>(root_title.c_str());
        mii.hbmpItem = icon_bmp_;

        if (!InsertMenuItemW(hmenu, indexMenu, TRUE, &mii)) {
            DestroyMenu(sub);
            return E_FAIL;
        }
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(cur_id - idCmdFirst));
    }

    HRESULT STDMETHODCALLTYPE InvokeCommand(CMINVOKECOMMANDINFO* pici) override {
        if (!pici || HIWORD(pici->lpVerb) != 0) return E_INVALIDARG;
        UINT offset = LOWORD(pici->lpVerb);
        for (const auto& act : actions_) {
            if (act.offset == offset) {
                dispatch_send_paths(selected_paths_, act.target_spec, act.mode);
                return S_OK;
            }
        }
        return E_INVALIDARG;
    }

    HRESULT STDMETHODCALLTYPE GetCommandString(UINT_PTR idCmd, UINT uType, UINT*, CHAR* pszName, UINT cchMax) override {
        if (uType == GCS_HELPTEXTW) {
            StringCchCopyW(reinterpret_cast<LPWSTR>(pszName), cchMax, L"通过 MT 文件快传发送所选文件或文件夹");
            return S_OK;
        }
        if (uType == GCS_HELPTEXTA) {
            StringCchCopyA(pszName, cchMax, "Send selected items via MT Quick Transfer");
            return S_OK;
        }
        (void)idCmd;
        return E_INVALIDARG;
    }

    // IContextMenu2 / IContextMenu3
    HRESULT STDMETHODCALLTYPE HandleMenuMsg(UINT, WPARAM, LPARAM) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE HandleMenuMsg2(UINT, WPARAM, LPARAM, LRESULT* plResult) override {
        if (plResult) *plResult = 0;
        return S_OK;
    }

    // IExplorerCommand (Root cascading command for modern Explorer)
    HRESULT STDMETHODCALLTYPE GetTitle(IShellItemArray*, LPWSTR* ppszName) override {
        return SHStrDupW(L"MT 文件快传", ppszName);
    }
    HRESULT STDMETHODCALLTYPE GetIcon(IShellItemArray*, LPWSTR* ppszIcon) override {
        std::wstring exe = find_exe_path();
        return SHStrDupW((exe + L",0").c_str(), ppszIcon);
    }
    HRESULT STDMETHODCALLTYPE GetToolTip(IShellItemArray*, LPWSTR* ppszInfotip) override {
        return SHStrDupW(L"通过 MT 文件快传发送所选项目", ppszInfotip);
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalName(GUID* pguidCommandName) override {
        *pguidCommandName = CLSID_MTQuickTransferMenu;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetState(IShellItemArray*, BOOL, EXPCMDSTATE* pCmdState) override {
        *pCmdState = ECS_ENABLED;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Invoke(IShellItemArray*, IBindCtx*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetFlags(EXPCMDFLAGS* pFlags) override {
        *pFlags = ECF_HASSUBCOMMANDS;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumSubCommands(IEnumExplorerCommand** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        auto peers = get_available_peers(true);
        std::vector<IExplorerCommand*> cmds;
        cmds.push_back(new SubExplorerCommand(L"打开快传浮窗...", "", "flyout"));
        for (const auto& p : peers) {
            std::string spec = p.host + ":" + std::to_string(p.port) + "|" + p.fingerprint;
            cmds.push_back(new SubExplorerCommand(format_peer_menu_label(p), spec, "direct"));
        }
        cmds.push_back(new SubExplorerCommand(L"扫码发送...", "", "qr"));
        cmds.push_back(new SubExplorerCommand(L"输入配对码 / IP...", "", "pair"));
        cmds.push_back(new SubExplorerCommand(L"打开主窗口...", "", "dialog"));
        *ppEnum = new SubCommandEnumerator(std::move(cmds));
        return S_OK;
    }

private:
    struct MenuAction {
        UINT        offset = 0;
        std::string target_spec;
        std::string mode;
    };

    std::atomic<ULONG>        ref_{ 1 };
    HBITMAP                   icon_bmp_ = nullptr;
    std::vector<std::wstring> selected_paths_;
    std::vector<CachedPeer>   peers_;
    std::vector<MenuAction>   actions_;
};

// ============================================================
// COM Class Factory
// ============================================================

class ClassFactory : public IClassFactory {
public:
    ClassFactory() { ++g_dll_refs; }
    ~ClassFactory() { --g_dll_refs; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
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

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        auto* obj = new MTQuickTransferContextMenu();
        HRESULT hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) ++g_dll_refs;
        else --g_dll_refs;
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{ 1 };
};

bool set_reg_sz(HKEY root, const std::wstring& subkey, const wchar_t* name, const std::wstring& val) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    DWORD cb = static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t));
    LONG rc = RegSetValueExW(hk, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()), cb);
    RegCloseKey(hk);
    return rc == ERROR_SUCCESS;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow() {
    return g_dll_refs.load() == 0 ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, CLSID_MTQuickTransferMenu)) return CLASS_E_CLASSNOTAVAILABLE;
    auto* cf = new ClassFactory();
    HRESULT hr = cf->QueryInterface(riid, ppv);
    cf->Release();
    return hr;
}

STDAPI DllRegisterServer() {
    wchar_t dll_path[MAX_PATH]{};
    if (GetModuleFileNameW(g_hinst, dll_path, MAX_PATH) == 0) return E_FAIL;

    std::wstring clsid_key = std::wstring(L"Software\\Classes\\CLSID\\") + kShellExtClsidStr;
    HKEY root = HKEY_LOCAL_MACHINE;
    bool ok = true;
    ok &= set_reg_sz(root, clsid_key, nullptr, L"MT Quick Transfer Context Menu");
    ok &= set_reg_sz(root, clsid_key + L"\\InprocServer32", nullptr, dll_path);
    ok &= set_reg_sz(root, clsid_key + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
    ok &= set_reg_sz(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
                     kShellExtClsidStr, L"MT Quick Transfer Context Menu");
    ok &= set_reg_sz(root, L"Software\\Classes\\AllFilesystemObjects\\shellex\\ContextMenuHandlers\\MTQuickTransfer",
                     nullptr, kShellExtClsidStr);
    if (!ok) {
        root = HKEY_CURRENT_USER;
        ok = true;
        ok &= set_reg_sz(root, clsid_key, nullptr, L"MT Quick Transfer Context Menu");
        ok &= set_reg_sz(root, clsid_key + L"\\InprocServer32", nullptr, dll_path);
        ok &= set_reg_sz(root, clsid_key + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
        ok &= set_reg_sz(root, L"Software\\Classes\\AllFilesystemObjects\\shellex\\ContextMenuHandlers\\MTQuickTransfer",
                         nullptr, kShellExtClsidStr);
    }

    std::wstring dir(dll_path);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        set_reg_sz(HKEY_CURRENT_USER, kRegAppSubkey, L"ExePath", dir.substr(0, pos + 1) + L"MTQuickTransfer.exe");
        set_reg_sz(HKEY_CURRENT_USER, kRegAppSubkey, L"DllPath", dll_path);
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok ? S_OK : E_FAIL;
}

STDAPI DllUnregisterServer() {
    for (HKEY root : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER }) {
        RegDeleteTreeW(root, L"Software\\Classes\\*\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        RegDeleteTreeW(root, L"Software\\Classes\\Directory\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        RegDeleteTreeW(root, L"Software\\Classes\\AllFilesystemObjects\\shellex\\ContextMenuHandlers\\MTQuickTransfer");
        RegDeleteTreeW(root, (std::wstring(L"Software\\Classes\\CLSID\\") + kShellExtClsidStr).c_str());
    }
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
                      0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
        RegDeleteValueW(hk, kShellExtClsidStr);
        RegCloseKey(hk);
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
}
