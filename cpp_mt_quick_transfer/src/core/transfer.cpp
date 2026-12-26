#include "core/transfer.h"

#include <wincodec.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>

namespace fs = std::filesystem;

namespace mtqt {

// ---------------------------------------------------------------------------
// WIC Thumbnail Generator (<= 128x128 PNG, <= 128 KiB)
// ---------------------------------------------------------------------------

std::vector<uint8_t> generate_wic_thumbnail(const std::wstring& file_path) {
    fs::path p(file_path);
    std::wstring ext = p.extension().wstring();
    for (auto& c : ext) c = (wchar_t)towlower(c);
    if (ext != L".jpg" && ext != L".jpeg" && ext != L".png" && ext != L".bmp" && ext != L".webp" && ext != L".gif") {
        return {};
    }

    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool didInit = SUCCEEDED(hrInit);
    std::vector<uint8_t> result;

    IWICImagingFactory* factory = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&factory))) && factory) {
        IWICBitmapDecoder* decoder = nullptr;
        if (SUCCEEDED(factory->CreateDecoderFromFilename(file_path.c_str(), nullptr, GENERIC_READ,
                                                         WICDecodeMetadataCacheOnDemand, &decoder)) && decoder) {
            IWICBitmapFrameDecode* frame = nullptr;
            if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
                UINT w = 0, h = 0;
                frame->GetSize(&w, &h);
                if (w > 0 && h > 0) {
                    double scale = std::min(1.0, std::min((double)MAX_THUMBNAIL_DIM / w, (double)MAX_THUMBNAIL_DIM / h));
                    UINT tw = std::max<UINT>(1, (UINT)(w * scale));
                    UINT th = std::max<UINT>(1, (UINT)(h * scale));

                    IWICBitmapScaler* scaler = nullptr;
                    if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler) {
                        if (SUCCEEDED(scaler->Initialize(frame, tw, th, WICBitmapInterpolationModeFant))) {
                            IStream* memStream = nullptr;
                            if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &memStream)) && memStream) {
                                IWICBitmapEncoder* encoder = nullptr;
                                // JPEG for opaque photos, PNG otherwise (both supported by Android BitmapFactory!)
                                GUID fmt = (ext == L".png" || ext == L".webp" || ext == L".gif")
                                               ? GUID_ContainerFormatPng
                                               : GUID_ContainerFormatJpeg;
                                if (SUCCEEDED(factory->CreateEncoder(fmt, nullptr, &encoder)) && encoder) {
                                    if (SUCCEEDED(encoder->Initialize(memStream, WICBitmapEncoderNoCache))) {
                                        IWICBitmapFrameEncode* encFrame = nullptr;
                                        if (SUCCEEDED(encoder->CreateNewFrame(&encFrame, nullptr)) && encFrame) {
                                            if (SUCCEEDED(encFrame->Initialize(nullptr)) &&
                                                SUCCEEDED(encFrame->SetSize(tw, th))) {
                                                WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
                                                encFrame->SetPixelFormat(&pf);
                                                if (SUCCEEDED(encFrame->WriteSource(scaler, nullptr)) &&
                                                    SUCCEEDED(encFrame->Commit()) &&
                                                    SUCCEEDED(encoder->Commit())) {
                                                    HGLOBAL hg = nullptr;
                                                    if (SUCCEEDED(GetHGlobalFromStream(memStream, &hg)) && hg) {
                                                        SIZE_T sz = GlobalSize(hg);
                                                        if (sz > 0 && sz <= MAX_THUMBNAIL_BYTES) {
                                                            void* ptr = GlobalLock(hg);
                                                            if (ptr) {
                                                                result.assign((const uint8_t*)ptr, (const uint8_t*)ptr + sz);
                                                                GlobalUnlock(hg);
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                            encFrame->Release();
                                        }
                                    }
                                    encoder->Release();
                                }
                                memStream->Release();
                            }
                        }
                        scaler->Release();
                    }
                }
                frame->Release();
            }
            decoder->Release();
        }
        factory->Release();
    }
    if (didInit) CoUninitialize();
    return result;
}

// ---------------------------------------------------------------------------
// File Collection & Collision Helpers
// ---------------------------------------------------------------------------

static std::string dedup_top_name(const std::string& name, bool is_dir, std::set<std::string>& seen) {
    if (seen.insert(name).second) return name;
    size_t dot = is_dir ? std::string::npos : name.rfind('.');
    int idx = 1;
    while (true) {
        std::string cand = (dot == std::string::npos || dot == 0)
            ? (name + " (" + std::to_string(idx) + ")")
            : (name.substr(0, dot) + " (" + std::to_string(idx) + ")" + name.substr(dot));
        if (seen.insert(cand).second) return cand;
        ++idx;
    }
}

static std::wstring sanitize_win_component(const std::wstring& raw) {
    std::wstring s;
    s.reserve(raw.size());
    for (wchar_t c : raw) {
        if (c < 0x20 || c == L'<' || c == L'>' || c == L':' || c == L'"' ||
            c == L'/' || c == L'\\' || c == L'|' || c == L'?' || c == L'*') {
            s.push_back(L'_');
        } else {
            s.push_back(c);
        }
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) {
        s.pop_back();
    }
    if (s.empty() || s == L"." || s == L"..") return L"_unnamed";

    // Prefix Windows reserved DOS device names (CON, PRN, AUX, NUL, COM1..9, LPT1..9)
    size_t dot = s.find(L'.');
    std::wstring stem = (dot == std::wstring::npos) ? s : s.substr(0, dot);
    std::wstring up = stem;
    for (wchar_t& c : up) {
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
    }
    bool reserved = (up == L"CON" || up == L"PRN" || up == L"AUX" || up == L"NUL");
    if (!reserved && up.size() == 4 &&
        ((up.rfind(L"COM", 0) == 0) || (up.rfind(L"LPT", 0) == 0)) &&
        up[3] >= L'1' && up[3] <= L'9') {
        reserved = true;
    }
    if (reserved) s.insert(s.begin(), L'_');
    return s;
}

static std::wstring lower_win_path(const std::wstring& s) {
    if (s.empty()) return {};
    int needed = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                               s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr, 0);
    if (needed <= 0) {
        std::wstring out = s;
        for (wchar_t& c : out) {
            if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        }
        return out;
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                  s.c_str(), static_cast<int>(s.size()), out.data(), needed, nullptr, nullptr, 0);
    return out;
}

static fs::path resolve_unique_dest_path(const fs::path& parent_dir,
                                         const std::wstring& safe_name,
                                         bool is_dir,
                                         bool avoid_disk_existing,
                                         const std::set<std::wstring>& batch_claimed) {
    std::error_code ec;
    auto is_taken = [&](const fs::path& p) {
        if (batch_claimed.count(lower_win_path(p.wstring())) > 0) return true;
        if (avoid_disk_existing && fs::exists(p, ec)) return true;
        return false;
    };
    fs::path cand = parent_dir / safe_name;
    if (!is_taken(cand)) return cand;
    size_t dot = is_dir ? std::wstring::npos : safe_name.rfind(L'.');
    int idx = 1;
    while (true) {
        std::wstring alt = (dot == std::wstring::npos || dot == 0)
            ? (safe_name + L" (" + std::to_wstring(idx) + L")")
            : (safe_name.substr(0, dot) + L" (" + std::to_wstring(idx) + L")" + safe_name.substr(dot));
        cand = parent_dir / alt;
        if (!is_taken(cand)) return cand;
        ++idx;
    }
}

static int64_t file_mtime_ms(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER uli{};
    uli.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    uli.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    constexpr uint64_t EPOCH_DIFF_100NS = 116444736000000000ULL;
    if (uli.QuadPart < EPOCH_DIFF_100NS) return 0;
    return (int64_t)((uli.QuadPart - EPOCH_DIFF_100NS) / 10000ULL);
}

static void set_file_mtime_ms(const std::wstring& path, int64_t ms) {
    if (ms <= 0) return;
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    constexpr uint64_t EPOCH_DIFF_100NS = 116444736000000000ULL;
    ULARGE_INTEGER uli{};
    uli.QuadPart = (uint64_t)ms * 10000ULL + EPOCH_DIFF_100NS;
    FILETIME ft{ uli.LowPart, uli.HighPart };
    SetFileTime(h, nullptr, &ft, &ft);
    CloseHandle(h);
}

bool collect_manifest_entries(const std::vector<std::wstring>& paths,
                              std::vector<ManifestEntry>& out_entries,
                              FileSummary& out_summary,
                              std::string& out_title,
                              int64_t& out_total_bytes,
                              bool generate_thumbnail,
                              std::string* err) {
    out_entries.clear();
    out_summary = FileSummary{};
    out_total_bytes = 0;

    if (paths.empty()) {
        if (err) *err = "未选择任何文件或文件夹";
        return false;
    }

    std::vector<fs::path> resolved;
    std::error_code ec;
    for (const auto& wp : paths) {
        fs::path p = fs::weakly_canonical(fs::path(wp), ec);
        if (ec) p = fs::path(wp);
        if (!fs::exists(p, ec)) {
            if (err) *err = "文件不存在: " + wide_to_utf8(wp);
            return false;
        }
        if (!fs::is_regular_file(p, ec) && !fs::is_directory(p, ec)) {
            if (err) *err = "不支持的源类型: " + wide_to_utf8(wp);
            return false;
        }
        resolved.push_back(std::move(p));
    }

    // Build preview summary (up to 3 items; directories use "/" like MT Ll/֫ܿܰ;)
    out_summary.top_level_count = (int32_t)resolved.size();
    std::set<std::string> seen_types;
    for (const auto& p : resolved) {
        if (out_summary.preview_names.size() >= MAX_PREVIEW_ITEMS) break;
        bool is_d = fs::is_directory(p, ec);
        std::string key = is_d ? "/" : wide_to_utf8(p.extension().wstring());
        std::string val = is_d ? "/" : wide_to_utf8(p.filename().wstring());
        if (key.empty()) key = val;
        if (seen_types.insert(key).second) {
            out_summary.preview_names.push_back(val);
        }
    }
    if (out_summary.preview_names.empty()) {
        bool is_d = fs::is_directory(resolved[0], ec);
        out_summary.preview_names.push_back(is_d ? "/" : wide_to_utf8(resolved[0].filename().wstring()));
    }
    if (generate_thumbnail && resolved.size() == 1 && fs::is_regular_file(resolved[0], ec)) {
        out_summary.thumbnail_bytes = generate_wic_thumbnail(resolved[0].wstring());
    }

    out_title = wide_to_utf8(resolved[0].filename().wstring());
    if (out_title.empty()) out_title = "Files";

    std::set<std::string> seen_top;
    std::function<bool(const fs::path&, const std::string&, int)> walk =
        [&](const fs::path& local, const std::string& rel, int depth) -> bool {
        if (depth > MAX_TREE_DEPTH) {
            if (err) *err = "目录嵌套层级超过限制 (128)";
            return false;
        }
        if (!validate_transfer_path(rel, err)) return false;

        std::error_code wec;
        bool is_d = fs::is_directory(local, wec);
        int64_t sz = 0;
        if (!is_d) {
            if (!fs::is_regular_file(local, wec)) {
                if (err) *err = "不支持的文件类型: " + rel;
                return false;
            }
            sz = (int64_t)fs::file_size(local, wec);
            if (wec || sz < 0) {
                if (err) *err = "无法获取文件大小: " + rel;
                return false;
            }
        }

        ManifestEntry e;
        e.ordinal = (int32_t)out_entries.size();
        e.rel_path = rel;
        e.is_dir = is_d;
        e.size = sz;
        e.last_modified_ms = file_mtime_ms(local.wstring());
        e.local_path = local.wstring();
        out_entries.push_back(std::move(e));
        out_total_bytes += sz;

        if (is_d) {
            std::vector<fs::path> children;
            for (const auto& entry : fs::directory_iterator(local, fs::directory_options::skip_permission_denied, wec)) {
                if (entry.is_symlink(wec)) continue;
                children.push_back(entry.path());
            }
            std::sort(children.begin(), children.end());
            for (const auto& ch : children) {
                std::string chName = wide_to_utf8(ch.filename().wstring());
                if (chName.empty()) continue;
                if (!walk(ch, rel + "/" + chName, depth + 1)) return false;
            }
        }
        return true;
    };

    for (const auto& p : resolved) {
        bool is_d = fs::is_directory(p, ec);
        std::string baseName = wide_to_utf8(p.filename().wstring());
        if (baseName.empty()) baseName = "folder";
        std::string topRel = dedup_top_name(baseName, is_d, seen_top);
        if (!walk(p, topRel, 0)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// QuickTransferSender
// ---------------------------------------------------------------------------

QuickTransferSender::QuickTransferSender(std::shared_ptr<TransferIdentity> identity,
                                         std::string device_name,
                                         std::string device_type)
    : identity_(std::move(identity)),
      device_name_(sanitize_device_name(device_name.empty() ? get_default_device_name() : device_name)),
      device_type_(normalize_device_type(device_type)) {}

std::unique_ptr<SchannelSocket> QuickTransferSender::connect_peer(
    const std::vector<PeerEndpoint>& endpoints,
    PeerEndpoint& out_chosen,
    std::atomic<bool>* cancel,
    std::string& out_err) {
    if (endpoints.empty()) {
        out_err = "没有可用的目标设备地址";
        return nullptr;
    }
    int conn_timeout = (endpoints.size() == 1) ? 10000 : 3000;
    for (const auto& ep : endpoints) {
        if (cancel && cancel->load()) {
            out_err = "传输已取消";
            return nullptr;
        }
        if (!is_allowed_lan_address(ep.host)) {
            out_err = "目标地址不在允许的局域网范围内: " + ep.host;
            continue;
        }
        if (!ep.fingerprint.empty() && ep.fingerprint == identity_->fingerprint()) {
            out_err = "不能向本机自身发送";
            continue;
        }
        SOCKET raw = tcp_connect_timeout(ep.host, ep.port, conn_timeout, cancel);
        if (raw == INVALID_SOCKET) {
            out_err = "TCP 连接失败: " + ep.host + ":" + std::to_string(ep.port);
            continue;
        }
        auto tls = std::make_unique<SchannelSocket>(raw, identity_, false);
        tls->set_cancel_flag(cancel);
        std::string herr;
        if (!tls->handshake(conn_timeout, &herr)) {
            out_err = "TLS 握手失败: " + herr;
            tls->close();
            continue;
        }
        if (!ep.fingerprint.empty() && tls->peer_fingerprint() != ep.fingerprint) {
            out_err = "目标设备身份指纹不匹配（可能已更换）";
            tls->close();
            continue;
        }
        tls->set_timeout_ms(120000);
        out_chosen = ep;
        return tls;
    }
    return nullptr;
}

SendResult QuickTransferSender::send_text(const std::vector<PeerEndpoint>& endpoints,
                                          const std::string& utf8_text,
                                          const std::string& syntax,
                                          WaitingCallback on_waiting,
                                          ProgressCallback on_progress,
                                          StageCallback on_stage,
                                          std::atomic<bool>* cancel) {
    SendResult res;
    auto t0 = std::chrono::steady_clock::now();

    std::vector<uint8_t> gz;
    int32_t u16_len = 0;
    std::string preview;
    if (!compress_text_payload(utf8_text, gz, u16_len, preview, &res.error)) {
        return res;
    }

    if (on_stage) on_stage("正在连接目标设备...");
    PeerEndpoint chosen;
    auto conn = connect_peer(endpoints, chosen, cancel, res.error);
    if (!conn) return res;

    DataStream stream(*conn);
    std::string peer_fp = conn->peer_fingerprint();
    std::string code = compute_verification_code(identity_->fingerprint(), peer_fp);
    std::string tid = generate_uuid_v4();
    res.transfer_id = tid;
    res.peer_fingerprint = peer_fp;
    res.verification_code = code;
    res.entry_count = 1;
    res.total_bytes = (int64_t)gz.size();

    if (on_stage) on_stage("正在等待对方确认接收...");
    stream.write_int((int32_t)MAGIC_TEXT);
    stream.write_utf(tid);
    stream.write_utf(device_name_);
    stream.write_utf(preview);
    stream.write_int(1);
    stream.write_long((int64_t)gz.size());
    stream.write_utf(device_type_);
    stream.write_int(u16_len);
    stream.write_utf(syntax.empty() ? "Text" : syntax);
    if (!stream.flush()) {
        res.error = "发送文本请求失败: " + stream.last_error();
        return res;
    }

    if (on_waiting) on_waiting(code, peer_fp, chosen);

    bool accepted = false;
    if (!stream.read_bool(accepted)) {
        res.error = "等待接收端确认失败: " + stream.last_error();
        return res;
    }
    if (!accepted) {
        res.error = "对方拒绝了本次传输请求";
        return res;
    }
    if (!stream.read_utf(res.peer_name) || !stream.read_utf(res.peer_device_type)) {
        res.error = "读取接收端信息失败";
        return res;
    }
    res.peer_device_type = normalize_device_type(res.peer_device_type);

    if (on_stage) on_stage("正在发送文本...");
    size_t sent = 0;
    while (sent < gz.size()) {
        if (cancel && cancel->load()) { res.error = "传输已取消"; return res; }
        size_t chunk = std::min<size_t>(8192, gz.size() - sent);
        if (!stream.write_raw(gz.data() + sent, chunk)) {
            res.error = "发送文本数据失败: " + stream.last_error();
            return res;
        }
        sent += chunk;
        if (on_progress) on_progress((int64_t)sent, (int64_t)gz.size(), preview);
    }
    if (!stream.flush()) {
        res.error = "发送文本数据失败";
        return res;
    }

    if (on_stage) on_stage("等待对方完成确认...");
    bool final_ok = false;
    if (!stream.read_bool(final_ok) || !final_ok) {
        res.error = "接收端未确认完成";
        return res;
    }

    res.ok = true;
    res.elapsed_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

SendResult QuickTransferSender::send_files(const std::vector<PeerEndpoint>& endpoints,
                                           const std::vector<std::wstring>& paths,
                                           bool generate_thumbnail,
                                           WaitingCallback on_waiting,
                                           ProgressCallback on_progress,
                                           StageCallback on_stage,
                                           std::atomic<bool>* cancel) {
    SendResult res;
    auto t0 = std::chrono::steady_clock::now();

    if (on_stage) on_stage("正在扫描文件列表...");
    std::vector<ManifestEntry> entries;
    FileSummary summary;
    std::string title;
    int64_t total_bytes = 0;
    if (!collect_manifest_entries(paths, entries, summary, title, total_bytes, generate_thumbnail, &res.error)) {
        return res;
    }

    if (on_stage) on_stage("正在建立 TLSv1.2 加密连接...");
    PeerEndpoint chosen;
    auto conn = connect_peer(endpoints, chosen, cancel, res.error);
    if (!conn) return res;

    DataStream stream(*conn);
    std::string peer_fp = conn->peer_fingerprint();
    std::string code = compute_verification_code(identity_->fingerprint(), peer_fp);
    std::string tid = generate_uuid_v4();
    res.transfer_id = tid;
    res.peer_fingerprint = peer_fp;
    res.verification_code = code;
    res.entry_count = (int32_t)entries.size();
    res.total_bytes = total_bytes;

    // 1. Send MTQ5 offer
    if (on_stage) on_stage("正在等待对方确认接收...");
    stream.write_int((int32_t)MAGIC_FILE);
    stream.write_utf(tid);
    stream.write_utf(device_name_);
    stream.write_utf(title);
    stream.write_int((int32_t)entries.size());
    stream.write_long(total_bytes);
    stream.write_utf(device_type_);

    stream.write_int(summary.top_level_count);
    stream.write_byte((uint8_t)summary.preview_names.size());
    for (const auto& pn : summary.preview_names) stream.write_utf(pn);
    stream.write_int((int32_t)summary.thumbnail_bytes.size());
    if (!summary.thumbnail_bytes.empty()) {
        stream.write_raw(summary.thumbnail_bytes.data(), summary.thumbnail_bytes.size());
    }
    if (!stream.flush()) {
        res.error = "发送传输请求失败: " + stream.last_error();
        return res;
    }

    if (on_waiting) on_waiting(code, peer_fp, chosen);

    // 2. Wait acceptance
    bool accepted = false;
    if (!stream.read_bool(accepted)) {
        res.error = "等待对方确认超时或连接断开: " + stream.last_error();
        return res;
    }
    if (!accepted) {
        res.error = "对方拒绝了本次传输请求";
        return res;
    }
    if (!stream.read_utf(res.peer_name) || !stream.read_utf(res.peer_device_type)) {
        res.error = "读取接收端信息失败";
        return res;
    }
    res.peer_device_type = normalize_device_type(res.peer_device_type);

    // 3. Manifest phase
    if (on_stage) on_stage("正在同步文件清单...");
    std::error_code ec;
    for (auto& e : entries) {
        if (cancel && cancel->load()) { res.error = "传输已取消"; return res; }
        fs::path lp(e.local_path);
        if (fs::is_directory(lp, ec) != e.is_dir) {
            res.error = "源文件发生变化: " + e.rel_path;
            return res;
        }
        if (!e.is_dir && ((int64_t)fs::file_size(lp, ec) != e.size)) {
            res.error = "源文件大小已变化: " + e.rel_path;
            return res;
        }
        stream.write_utf(e.rel_path);
        stream.write_bool(e.is_dir);
        stream.write_long(e.size);
        stream.write_long(e.last_modified_ms);
        if (!stream.flush()) {
            res.error = "发送文件清单失败";
            return res;
        }
        int64_t ack = -1;
        if (!stream.read_long(ack) || ack != 0) {
            res.error = "无效的清单确认响应";
            return res;
        }
        if (e.is_dir || e.size == 0) e.completed = true;
    }

    stream.write_int((int32_t)MAGIC_FILE);
    if (!stream.flush()) {
        res.error = "发送清单结束标记失败";
        return res;
    }

    // 4. Parallel 4-lane data phase
    if (on_stage) on_stage("正在高速并行传输文件...");
    int32_t data_port = 0;
    std::string data_token;
    if (!stream.read_int(data_port) || !stream.read_utf(data_token)) {
        res.error = "读取并行数据通道信息失败";
        return res;
    }
    if (data_port < 1 || data_port > 65535) {
        res.error = "无效的数据端口";
        return res;
    }

    if (!serve_parallel_data(*conn, stream, peer_fp, (uint16_t)data_port, data_token,
                             entries, total_bytes, on_progress, cancel, res.error)) {
        return res;
    }

    // 5. Final confirmation
    if (on_stage) on_stage("等待接收端完成校验...");
    bool final_ok = false;
    if (!stream.read_bool(final_ok) || !final_ok) {
        res.error = "接收端未确认传输完成";
        return res;
    }

    res.ok = true;
    res.elapsed_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

bool QuickTransferSender::serve_parallel_data(SchannelSocket& ctrl_sock,
                                              DataStream& ctrl_stream,
                                              const std::string& peer_fp,
                                              uint16_t data_port,
                                              const std::string& data_token,
                                              std::vector<ManifestEntry>& entries,
                                              int64_t total_bytes,
                                              ProgressCallback on_progress,
                                              std::atomic<bool>* cancel,
                                              std::string& out_err) {
    std::string peer_ip = ctrl_sock.peer_ip();
    std::atomic<bool> abort_flag{ false };
    std::atomic<int64_t> bytes_sent{ 0 };
    std::mutex err_mtx;
    std::string first_err;
    auto set_err = [&](const std::string& e) {
        std::lock_guard<std::mutex> lk(err_mtx);
        if (first_err.empty()) first_err = e;
        abort_flag.store(true);
    };

    std::atomic<int> alive_lanes{ NUM_DATA_LANES };

    auto lane_fn = [&](int lane_idx) {
        HANDLE hFile = INVALID_HANDLE_VALUE;
        int32_t open_ord = -1;
        auto close_file = [&]() {
            if (hFile != INVALID_HANDLE_VALUE) {
                CloseHandle(hFile);
                hFile = INVALID_HANDLE_VALUE;
            }
            open_ord = -1;
        };

        try {
            SOCKET raw = tcp_connect_timeout(peer_ip, data_port, 10000, &abort_flag);
            if (raw == INVALID_SOCKET) {
                set_err("数据通道 TCP 连接失败");
                alive_lanes.fetch_sub(1);
                return;
            }
            SchannelSocket lane_sock(raw, identity_, false);
            lane_sock.set_cancel_flag(&abort_flag);
            std::string herr;
            if (!lane_sock.handshake(10000, &herr)) {
                set_err("数据通道 TLS 握手失败: " + herr);
                alive_lanes.fetch_sub(1);
                return;
            }
            if (lane_sock.peer_fingerprint() != peer_fp) {
                set_err("数据通道对端指纹不匹配");
                alive_lanes.fetch_sub(1);
                return;
            }
            lane_sock.set_timeout_ms(120000);
            DataStream ls(lane_sock);
            ls.write_utf(data_token);
            ls.write_int(lane_idx);
            if (!ls.flush()) {
                set_err("数据通道发送令牌失败");
                alive_lanes.fetch_sub(1);
                return;
            }

            std::vector<uint8_t> buf(65536);
            while (!abort_flag.load()) {
                if (cancel && cancel->load()) {
                    set_err("传输已取消");
                    break;
                }
                int32_t ord = 0;
                if (!ls.read_int(ord)) {
                    set_err("读取数据拉取请求失败: " + ls.last_error());
                    break;
                }
                if (ord == -1) break;

                int64_t offset = 0;
                int32_t length = 0;
                if (!ls.read_long(offset) || !ls.read_int(length)) {
                    set_err("读取数据范围失败");
                    break;
                }
                if (ord < 0 || (size_t)ord >= entries.size()) {
                    set_err("无效的文件序号");
                    break;
                }
                const auto& entry = entries[(size_t)ord];
                if (entry.is_dir || offset < 0 || length <= 0 ||
                    (uint32_t)length > MAX_CHUNK_SIZE || offset > entry.size - length) {
                    set_err("无效的数据块范围");
                    break;
                }

                if (open_ord != ord) {
                    close_file();
                    hFile = CreateFileW(entry.local_path.c_str(), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                    if (hFile == INVALID_HANDLE_VALUE) {
                        set_err("无法打开源文件: " + entry.rel_path);
                        break;
                    }
                    LARGE_INTEGER fsz{};
                    if (!GetFileSizeEx(hFile, &fsz) || fsz.QuadPart != entry.size) {
                        set_err("源文件大小已改变: " + entry.rel_path);
                        break;
                    }
                    open_ord = ord;
                }

                LARGE_INTEGER li{};
                li.QuadPart = offset;
                if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN)) {
                    set_err("源文件定位失败");
                    break;
                }

                int32_t rem = length;
                bool chunk_ok = true;
                while (rem > 0) {
                    if (abort_flag.load() || (cancel && cancel->load())) {
                        set_err("传输已取消");
                        chunk_ok = false;
                        break;
                    }
                    DWORD toRead = (DWORD)std::min<int32_t>(rem, (int32_t)buf.size());
                    DWORD got = 0;
                    if (!ReadFile(hFile, buf.data(), toRead, &got, nullptr) || got == 0) {
                        set_err("读取源文件提前结束");
                        chunk_ok = false;
                        break;
                    }
                    if (!ls.write_raw(buf.data(), got)) {
                        set_err("写入数据通道失败: " + ls.last_error());
                        chunk_ok = false;
                        break;
                    }
                    rem -= (int32_t)got;
                    int64_t total_cur = bytes_sent.fetch_add(got) + got;
                    if (on_progress) on_progress(total_cur, total_bytes, entry.rel_path);
                }
                if (!chunk_ok) break;
                if (!ls.flush()) {
                    set_err("写入数据通道失败");
                    break;
                }
            }
            close_file();
        } catch (...) {
            close_file();
            set_err("数据通道内部异常");
        }
        alive_lanes.fetch_sub(1);
    };

    std::vector<std::thread> threads;
    threads.reserve(NUM_DATA_LANES);
    for (int i = 0; i < NUM_DATA_LANES; ++i) threads.emplace_back(lane_fn, i);

    // Concurrently read file confirmation ordinals on control channel until -1
    uint8_t pend[4];
    size_t plen = 0;
    auto last_act = std::chrono::steady_clock::now();
    bool ctrl_ok = true;

    while (true) {
        if (cancel && cancel->load()) {
            set_err("传输已取消");
            ctrl_ok = false;
            break;
        }
        if (abort_flag.load()) {
            ctrl_ok = false;
            break;
        }
        int r = ctrl_stream.read_some(pend + plen, 4 - plen, 100);
        if (r > 0) {
            plen += (size_t)r;
            last_act = std::chrono::steady_clock::now();
            if (plen < 4) continue;
            uint32_t u = ((uint32_t)pend[0] << 24) | ((uint32_t)pend[1] << 16) |
                         ((uint32_t)pend[2] << 8) | pend[3];
            int32_t ord = (int32_t)u;
            plen = 0;
            if (ord == -1) break;
            if (ord < 0 || (size_t)ord >= entries.size()) {
                set_err("无效的文件确认序号");
                ctrl_ok = false;
                break;
            }
            auto& e = entries[(size_t)ord];
            if (e.is_dir || e.completed) {
                set_err("重复的文件完成确认");
                ctrl_ok = false;
                break;
            }
            e.completed = true;
        } else if (r == -1) {
            if (alive_lanes.load() > 0) {
                last_act = std::chrono::steady_clock::now();
            } else if (std::chrono::steady_clock::now() - last_act > std::chrono::seconds(120)) {
                set_err("等待接收端文件确认超时");
                ctrl_ok = false;
                break;
            }
        } else {
            set_err("接收端在传输完成前断开了连接");
            ctrl_ok = false;
            break;
        }
    }

    if (!ctrl_ok) abort_flag.store(true);
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }

    if (!first_err.empty()) {
        out_err = first_err;
        return false;
    }
    for (const auto& e : entries) {
        if (!e.completed) {
            out_err = "部分文件未收到完成确认";
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// QuickTransferReceiver
// ---------------------------------------------------------------------------

namespace {

struct ActiveWriter {
    ManifestEntry* entry = nullptr;
    std::mutex     mtx;
    HANDLE         hFile = INVALID_HANDLE_VALUE;
    int64_t        bytes_written = 0;
    bool           created = false;

    bool write_chunk(int64_t offset, const uint8_t* data, size_t len, bool& out_finished) {
        std::lock_guard<std::mutex> lk(mtx);
        if (hFile == INVALID_HANDLE_VALUE) {
            fs::path lp(entry->local_path);
            std::error_code ec;
            fs::create_directories(lp.parent_path(), ec);
            DWORD disp = created ? OPEN_ALWAYS : CREATE_ALWAYS;
            hFile = CreateFileW(entry->local_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ, nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile == INVALID_HANDLE_VALUE) return false;
            created = true;
        }
        LARGE_INTEGER li{};
        li.QuadPart = offset;
        if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN)) return false;
        DWORD written = 0;
        if (!WriteFile(hFile, data, (DWORD)len, &written, nullptr) || written != (DWORD)len) return false;
        bytes_written += (int64_t)written;
        out_finished = (bytes_written >= entry->size);
        if (out_finished) {
            FlushFileBuffers(hFile);
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
            entry->completed = true;
            set_file_mtime_ms(entry->local_path, entry->last_modified_ms);
        }
        return true;
    }

    void close() {
        std::lock_guard<std::mutex> lk(mtx);
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
        }
    }
};

} // namespace

QuickTransferReceiver::QuickTransferReceiver(std::shared_ptr<TransferIdentity> identity,
                                             std::wstring save_dir,
                                             std::string device_name,
                                             std::string device_type,
                                             uint16_t port,
                                             bool enable_udp,
                                             bool enable_mdns)
    : identity_(std::move(identity)),
      save_dir_(std::move(save_dir)),
      device_name_(sanitize_device_name(device_name.empty() ? get_default_device_name() : device_name)),
      device_type_(normalize_device_type(device_type)),
      req_port_(port),
      enable_udp_(enable_udp),
      enable_mdns_(enable_mdns) {}

QuickTransferReceiver::~QuickTransferReceiver() {
    stop();
}

void QuickTransferReceiver::set_save_dir(const std::wstring& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::lock_guard<std::mutex> lk(save_dir_mtx_);
    save_dir_ = dir;
}

std::wstring QuickTransferReceiver::save_dir() const {
    std::lock_guard<std::mutex> lk(save_dir_mtx_);
    return save_dir_;
}

uint16_t QuickTransferReceiver::start(std::string* err) {
    if (running_.load()) return listen_port_;
    ensure_winsock_init();
    std::error_code ec;
    fs::create_directories(save_dir(), ec);

    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        if (err) *err = "创建监听 Socket 失败";
        return 0;
    }
    BOOL reuse = TRUE;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.S_un.S_addr = INADDR_ANY;
    sin.sin_port = htons(req_port_);
    if (bind(srv, (sockaddr*)&sin, sizeof(sin)) != 0 || listen(srv, 16) != 0) {
        closesocket(srv);
        if (err) *err = "绑定监听端口失败";
        return 0;
    }
    int alen = sizeof(sin);
    getsockname(srv, (sockaddr*)&sin, &alen);
    srv_sock_ = srv;
    listen_port_ = ntohs(sin.sin_port);

    if (enable_udp_) {
        udp_resp_ = std::make_unique<UdpDiscoveryResponder>(listen_port_, device_name_, identity_->fingerprint(), device_type_);
        udp_port_ = udp_resp_->start();
    }
    if (enable_mdns_) {
        mdns_resp_ = std::make_unique<MdnsDiscoveryResponder>(listen_port_, device_name_, identity_->fingerprint(), device_type_);
        mdns_resp_->start();
    }

    stop_.store(false);
    running_.store(true);
    accept_thread_ = std::thread(&QuickTransferReceiver::accept_loop, this);
    return listen_port_;
}

void QuickTransferReceiver::stop() {
    stop_.store(true);
    running_.store(false);
    if (udp_resp_) { udp_resp_->stop(); udp_resp_.reset(); }
    if (mdns_resp_) { mdns_resp_->stop(); mdns_resp_.reset(); }
    if (srv_sock_ != INVALID_SOCKET) {
        closesocket(srv_sock_);
        srv_sock_ = INVALID_SOCKET;
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    {
        std::unique_lock<std::mutex> lk(active_conn_mtx_);
        active_conn_cv_.wait_for(lk, std::chrono::seconds(2), [&]() { return active_conns_ == 0; });
    }
    listen_port_ = 0;
    udp_port_ = 0;
}

std::string QuickTransferReceiver::get_qr_payload() const {
    if (!listen_port_ || !identity_) return {};
    return encode_qr_payload(identity_->fingerprint(), listen_port_, get_preferred_lan_ipv4_addresses(), device_name_);
}

void QuickTransferReceiver::accept_loop() {
    while (!stop_.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv_sock_, &rfds);
        timeval tv{ 0, 400000 };
        int sel = select(0, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        sockaddr_in peer{};
        int plen = sizeof(peer);
        SOCKET c = accept(srv_sock_, (sockaddr*)&peer, &plen);
        if (c == INVALID_SOCKET) continue;

        char ipStr[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &peer.sin_addr, ipStr, sizeof(ipStr));
        uint16_t pport = ntohs(peer.sin_port);
        if (!is_allowed_lan_address(ipStr)) {
            closesocket(c);
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(active_conn_mtx_);
            if (stop_.load()) {
                closesocket(c);
                break;
            }
            ++active_conns_;
        }
        std::thread(&QuickTransferReceiver::handle_connection, this, c, std::string(ipStr), pport).detach();
    }
}

void QuickTransferReceiver::handle_connection(SOCKET raw, std::string peer_ip, uint16_t peer_port) {
    struct ConnGuard {
        QuickTransferReceiver* self;
        ~ConnGuard() {
            {
                std::lock_guard<std::mutex> lk(self->active_conn_mtx_);
                --self->active_conns_;
            }
            self->active_conn_cv_.notify_all();
        }
    } guard{ this };

    SchannelSocket conn(raw, identity_, true);
    conn.set_cancel_flag(&stop_);
    std::string herr;
    if (!conn.handshake(10000, &herr)) return;

    DataStream stream(conn);
    int32_t magic = 0;
    if (!stream.read_int(magic, 10000)) {
        // EOF immediately after TLS handshake = MT discovery probe -> ignore silently!
        return;
    }
    bool is_text = false;
    if ((uint32_t)magic == MAGIC_FILE) is_text = false;
    else if ((uint32_t)magic == MAGIC_TEXT) is_text = true;
    else return;

    std::unique_lock<std::mutex> busy_lk(busy_mtx_, std::try_to_lock);
    if (!busy_lk.owns_lock()) return;

    conn.set_timeout_ms(120000);
    ReceiveResult res = handle_transfer(conn, stream, is_text);
    res.offer.remote_ip = peer_ip;
    res.offer.remote_port = peer_port;
    if (on_complete_) on_complete_(res);
}

ReceiveResult QuickTransferReceiver::handle_transfer(SchannelSocket& conn, DataStream& stream, bool is_text) {
    ReceiveResult res;
    auto t0 = std::chrono::steady_clock::now();
    auto& offer = res.offer;
    offer.is_text = is_text;
    offer.sender_fingerprint = conn.peer_fingerprint();
    offer.remote_ip = conn.peer_ip();
    offer.remote_port = conn.peer_port();
    offer.verification_code = compute_verification_code(offer.sender_fingerprint, identity_->fingerprint());

    if (!stream.read_utf(offer.transfer_id) || !is_valid_uuid_canonical(offer.transfer_id)) {
        res.error = "Invalid transfer id";
        return res;
    }
    if (!stream.read_utf(offer.sender_name) || !stream.read_utf(offer.title) ||
        !stream.read_int(offer.entry_count) || !stream.read_long(offer.total_bytes) ||
        !stream.read_utf(offer.sender_device_type)) {
        res.error = "Invalid transfer offer";
        return res;
    }
    offer.sender_device_type = normalize_device_type(offer.sender_device_type);
    if (utf16_len(offer.sender_name) > MAX_DEVICE_NAME_CHARS ||
        utf16_len(offer.title) > MAX_TITLE_CHARS ||
        offer.entry_count < 1 || offer.total_bytes < 0) {
        res.error = "Invalid transfer offer bounds";
        return res;
    }

    {
        std::lock_guard<std::mutex> lk(seen_mtx_);
        if (seen_ids_.count(offer.transfer_id)) {
            res.error = "Transfer already exists";
            return res;
        }
    }

    if (is_text) {
        if (!stream.read_int(offer.text_length) || !stream.read_utf(offer.text_syntax)) {
            res.error = "Invalid text offer";
            return res;
        }
        if (!validate_compressed_text_size(offer.text_length, offer.total_bytes) ||
            offer.entry_count != 1 || utf16_len(offer.title) > MAX_TEXT_PREVIEW_CHARS) {
            res.error = "Invalid text offer metadata";
            return res;
        }
    } else {
        uint8_t prevCount = 0;
        if (!stream.read_int(offer.file_summary.top_level_count) || !stream.read_ubyte(prevCount)) {
            res.error = "Invalid transfer summary";
            return res;
        }
        if (offer.file_summary.top_level_count < 1 || offer.file_summary.top_level_count > offer.entry_count ||
            prevCount < 1 || prevCount > MAX_PREVIEW_ITEMS || prevCount > offer.file_summary.top_level_count) {
            res.error = "Invalid transfer summary bounds";
            return res;
        }
        for (uint8_t i = 0; i < prevCount; ++i) {
            std::string pn;
            if (!stream.read_utf(pn) || pn.empty() || utf16_len(pn) > MAX_TITLE_CHARS) {
                res.error = "Invalid transfer preview";
                return res;
            }
            offer.file_summary.preview_names.push_back(std::move(pn));
        }
        int32_t thumbLen = 0;
        if (!stream.read_int(thumbLen) || thumbLen < 0 || (size_t)thumbLen > MAX_THUMBNAIL_BYTES) {
            res.error = "Invalid thumbnail length";
            return res;
        }
        if (thumbLen > 0) {
            offer.file_summary.thumbnail_bytes.resize((size_t)thumbLen);
            if (!stream.read_exact(offer.file_summary.thumbnail_bytes.data(), (size_t)thumbLen)) {
                res.error = "Failed to read thumbnail";
                return res;
            }
        }
    }

    bool accepted = on_offer_ ? on_offer_(offer) : true;
    res.accepted = accepted;
    stream.write_bool(accepted);
    if (!stream.flush()) {
        res.error = "Failed to send acceptance";
        return res;
    }
    if (!accepted) {
        res.ok = true;
        res.elapsed_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return res;
    }

    {
        std::lock_guard<std::mutex> lk(seen_mtx_);
        seen_ids_.insert(offer.transfer_id);
    }

    stream.write_utf(device_name_);
    stream.write_utf(device_type_);
    if (!stream.flush()) {
        res.error = "Failed to send receiver identity";
        return res;
    }

    if (is_text) {
        std::vector<uint8_t> gz((size_t)offer.total_bytes);
        size_t got = 0;
        while (got < gz.size()) {
            size_t chunk = std::min<size_t>(8192, gz.size() - got);
            if (!stream.read_exact(gz.data() + got, chunk)) {
                res.error = "Failed to read text stream";
                return res;
            }
            got += chunk;
            if (on_progress_) on_progress_((int64_t)got, offer.total_bytes, offer.title);
        }
        if (!decompress_text_payload(gz, offer.text_length, &offer.title, res.received_text, &res.error)) {
            return res;
        }
        stream.write_bool(true);
        stream.flush();
        res.bytes_transferred = offer.total_bytes;
        res.ok = true;
        res.elapsed_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return res;
    }

    // File mode (MTQ5)
    std::vector<ManifestEntry> entries;
    if (!receive_manifest_and_files(conn, stream, offer, entries, res.error)) {
        // Remove incomplete received files (never touch skipped pre-existing files!)
        std::error_code ec;
        for (const auto& e : entries) {
            if (!e.is_dir && !e.completed && !e.skipped && !e.local_path.empty()) {
                fs::remove(e.local_path, ec);
            }
        }
        return res;
    }

    stream.write_bool(true);
    stream.flush();

    int64_t written_bytes = 0;
    int32_t skipped_files = 0;
    for (const auto& e : entries) {
        if (e.rel_path.find('/') == std::string::npos) {
            res.saved_top_paths.push_back(e.local_path);
        }
        if (!e.is_dir) {
            if (e.skipped) ++skipped_files;
            else written_bytes += e.size;
        }
    }
    res.bytes_transferred = written_bytes;
    res.skipped_count = skipped_files;
    res.ok = true;
    res.elapsed_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

bool QuickTransferReceiver::receive_manifest_and_files(SchannelSocket& ctrl_conn, DataStream& ctrl_stream,
                                                       const TransferOffer& offer,
                                                       std::vector<ManifestEntry>& entries,
                                                       std::string& out_err) {
    std::wstring cur_save_dir = save_dir();
    ConflictPolicy policy = conflict_policy();
    std::error_code ec;
    fs::create_directories(cur_save_dir, ec);
    entries.clear();
    entries.reserve((size_t)offer.entry_count);
    std::map<std::string, size_t> by_path;
    std::set<std::wstring> batch_claimed; // Case-insensitive Windows paths claimed within this transfer batch
    int64_t acc = 0;

    for (int32_t ord = 0; ord < offer.entry_count; ++ord) {
        ManifestEntry e;
        e.ordinal = ord;
        if (!ctrl_stream.read_utf(e.rel_path) || !ctrl_stream.read_bool(e.is_dir) ||
            !ctrl_stream.read_long(e.size) || !ctrl_stream.read_long(e.last_modified_ms)) {
            out_err = "Failed to read manifest entry";
            return false;
        }
        if (!validate_transfer_path(e.rel_path, &out_err)) return false;
        if (e.size < 0 || (e.is_dir && e.size != 0) || e.size > offer.total_bytes - acc) {
            out_err = "Invalid entry size";
            return false;
        }
        if (by_path.count(e.rel_path)) {
            out_err = "Duplicate manifest path";
            return false;
        }

        size_t slash = e.rel_path.rfind('/');
        fs::path parent_dir;
        std::wstring safe_name;
        bool parent_skipped = false;

        if (slash == std::string::npos) {
            parent_dir = fs::path(cur_save_dir);
            safe_name = sanitize_win_component(utf8_to_wide(e.rel_path));
        } else {
            std::string parentRel = e.rel_path.substr(0, slash);
            auto it = by_path.find(parentRel);
            if (it == by_path.end() || !entries[it->second].is_dir || !entries[it->second].completed) {
                out_err = "Missing parent directory";
                return false;
            }
            parent_dir = fs::path(entries[it->second].local_path);
            safe_name = sanitize_win_component(utf8_to_wide(e.rel_path.substr(slash + 1)));
            parent_skipped = entries[it->second].skipped;
        }

        fs::path dst;
        if (parent_skipped) {
            dst = parent_dir / safe_name;
            e.skipped = true;
            e.completed = true;
        } else {
            fs::path cand = parent_dir / safe_name;
            bool in_batch_collision = batch_claimed.count(lower_win_path(cand.wstring())) > 0;

            if (policy == ConflictPolicy::AutoRename) {
                // Always avoid both same-batch sibling collisions (case-insensitive / sanitized)
                // and pre-existing disk files/folders!
                dst = resolve_unique_dest_path(parent_dir, safe_name, e.is_dir, true, batch_claimed);
            } else if (policy == ConflictPolicy::Overwrite) {
                if (in_batch_collision) {
                    // Two distinct entries in THIS SAME transfer collide on Windows -> deduplicate!
                    dst = resolve_unique_dest_path(parent_dir, safe_name, e.is_dir, false, batch_claimed);
                } else {
                    dst = cand;
                }
                if (fs::exists(dst, ec)) {
                    bool existing_is_dir = fs::is_directory(dst, ec);
                    if (e.is_dir && !existing_is_dir) {
                        fs::remove(dst, ec);
                        if (fs::exists(dst, ec)) {
                            dst = resolve_unique_dest_path(parent_dir, safe_name, true, true, batch_claimed);
                        }
                    } else if (!e.is_dir && existing_is_dir) {
                        // Never delete an existing directory to write a single file; auto-rename instead.
                        dst = resolve_unique_dest_path(parent_dir, safe_name, false, true, batch_claimed);
                    }
                }
            } else { // ConflictPolicy::Skip
                if (in_batch_collision) {
                    // Deduplicate distinct sibling entries in THIS SAME transfer (e.g. Test.txt vs test.txt)
                    dst = resolve_unique_dest_path(parent_dir, safe_name, e.is_dir, false, batch_claimed);
                } else {
                    dst = cand;
                }
                if (fs::exists(dst, ec)) {
                    bool existing_is_dir = fs::is_directory(dst, ec);
                    if (e.is_dir && existing_is_dir) {
                        // Existing directory: enter it so child files are evaluated individually
                    } else {
                        e.skipped = true;
                        e.completed = true;
                    }
                }
            }
            batch_claimed.insert(lower_win_path(dst.wstring()));
        }

        e.local_path = dst.wstring();

        if (!e.skipped) {
            if (e.is_dir) {
                fs::create_directories(dst, ec);
                e.completed = true;
            } else {
                // Touch new files for AutoRename reservation or zero-byte files immediately.
                // For Overwrite on non-empty files, defer truncation until ActiveWriter receives chunks.
                bool should_touch_now = (e.size == 0) ||
                                        (slash == std::string::npos && policy == ConflictPolicy::AutoRename);
                if (should_touch_now) {
                    fs::create_directories(dst.parent_path(), ec);
                    HANDLE hf = CreateFileW(e.local_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
                }
                if (e.size == 0) {
                    e.completed = true;
                    set_file_mtime_ms(e.local_path, e.last_modified_ms);
                }
            }
        }

        by_path[e.rel_path] = entries.size();
        entries.push_back(std::move(e));
        acc += entries.back().size;

        ctrl_stream.write_long(0);
        if (!ctrl_stream.flush()) {
            out_err = "Failed to send manifest ack";
            return false;
        }
    }

    if (acc != offer.total_bytes) {
        out_err = "Incomplete transfer manifest";
        return false;
    }
    int32_t end_magic = 0;
    if (!ctrl_stream.read_int(end_magic) || (uint32_t)end_magic != MAGIC_FILE) {
        out_err = "Incomplete transfer manifest";
        return false;
    }

    return receive_parallel_data(ctrl_conn, ctrl_stream, offer, entries, out_err);
}

bool QuickTransferReceiver::receive_parallel_data(SchannelSocket& ctrl_conn, DataStream& ctrl_stream,
                                                  const TransferOffer& offer,
                                                  std::vector<ManifestEntry>& entries,
                                                  std::string& out_err) {
    struct ChunkTask {
        int32_t ordinal;
        int64_t offset;
        int32_t length;
    };
    std::deque<ChunkTask> queue;
    std::map<int32_t, std::unique_ptr<ActiveWriter>> writers;

    int64_t skipped_bytes = 0;
    for (auto& e : entries) {
        if (e.is_dir || e.size == 0) continue;
        if (e.skipped) {
            skipped_bytes += e.size;
            continue;
        }
        auto w = std::make_unique<ActiveWriter>();
        w->entry = &e;
        writers[e.ordinal] = std::move(w);
        if (e.size <= (int64_t)SMALL_FILE_THRESHOLD) {
            queue.push_back({ e.ordinal, 0, (int32_t)e.size });
        } else {
            int64_t csz = (e.size <= 16LL * 1024 * 1024) ? DEFAULT_CHUNK_SIZE : MAX_CHUNK_SIZE;
            for (int64_t off = 0; off < e.size; off += csz) {
                int32_t len = (int32_t)std::min<int64_t>(csz, e.size - off);
                queue.push_back({ e.ordinal, off, len });
            }
        }
    }

    SOCKET dsrv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (dsrv == INVALID_SOCKET) {
        out_err = "Failed to create data server socket";
        return false;
    }
    BOOL reuse = TRUE;
    setsockopt(dsrv, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in daddr{};
    daddr.sin_family = AF_INET;
    std::string lip = ctrl_conn.local_ip();
    if (inet_pton(AF_INET, lip.c_str(), &daddr.sin_addr) != 1) {
        daddr.sin_addr.S_un.S_addr = INADDR_ANY;
    }
    daddr.sin_port = 0;
    if (bind(dsrv, (sockaddr*)&daddr, sizeof(daddr)) != 0 || listen(dsrv, NUM_DATA_LANES) != 0) {
        closesocket(dsrv);
        out_err = "Failed to bind data server socket";
        return false;
    }
    int dlen = sizeof(daddr);
    getsockname(dsrv, (sockaddr*)&daddr, &dlen);
    uint16_t data_port = ntohs(daddr.sin_port);
    std::string data_token = generate_uuid_v4();

    ctrl_stream.write_int((int32_t)data_port);
    ctrl_stream.write_utf(data_token);
    if (!ctrl_stream.flush()) {
        closesocket(dsrv);
        out_err = "Failed to send data port & token";
        return false;
    }

    std::mutex accept_mtx, q_mtx, lane_mtx, ctrl_w_mtx, err_mtx;
    bool seen_lanes[NUM_DATA_LANES] = {};
    std::atomic<bool> abort_flag{ false };
    std::atomic<int64_t> bytes_done{ skipped_bytes };
    std::atomic<int> alive{ NUM_DATA_LANES };
    std::string first_err;
    auto set_err = [&](const std::string& e) {
        std::lock_guard<std::mutex> lk(err_mtx);
        if (first_err.empty()) first_err = e;
        abort_flag.store(true);
    };

    auto lane_worker = [&]() {
        try {
            SOCKET raw = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lk(accept_mtx);
                if (!abort_flag.load()) {
                    fd_set rfds;
                    FD_ZERO(&rfds);
                    FD_SET(dsrv, &rfds);
                    timeval tv{ 10, 0 };
                    if (select(0, &rfds, nullptr, nullptr, &tv) > 0) {
                        raw = accept(dsrv, nullptr, nullptr);
                    }
                }
            }
            if (raw == INVALID_SOCKET) {
                set_err("Accept data lane timed out");
                alive.fetch_sub(1);
                return;
            }
            SchannelSocket lane_sock(raw, identity_, true);
            lane_sock.set_cancel_flag(&abort_flag);
            std::string herr;
            if (!lane_sock.handshake(10000, &herr)) {
                set_err("Data lane TLS handshake failed: " + herr);
                alive.fetch_sub(1);
                return;
            }
            if (lane_sock.peer_fingerprint() != offer.sender_fingerprint) {
                set_err("Transfer data peer identity changed");
                alive.fetch_sub(1);
                return;
            }
            DataStream ls(lane_sock);
            std::string tok;
            int32_t lane_idx = -1;
            if (!ls.read_utf(tok, 10000) || tok != data_token) {
                set_err("Invalid transfer data token");
                alive.fetch_sub(1);
                return;
            }
            if (!ls.read_int(lane_idx, 10000)) {
                set_err("Invalid transfer data lane");
                alive.fetch_sub(1);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(lane_mtx);
                if (lane_idx < 0 || lane_idx >= NUM_DATA_LANES || seen_lanes[lane_idx]) {
                    set_err("Invalid or duplicate transfer data lane");
                    alive.fetch_sub(1);
                    return;
                }
                seen_lanes[lane_idx] = true;
            }
            lane_sock.set_timeout_ms(120000);

            std::deque<ChunkTask> inflight;
            auto enqueue_more = [&]() {
                while (inflight.size() < MAX_PIPELINE_DEPTH) {
                    ChunkTask task{};
                    {
                        std::lock_guard<std::mutex> lk(q_mtx);
                        if (queue.empty()) break;
                        task = queue.front();
                        queue.pop_front();
                    }
                    inflight.push_back(task);
                    ls.write_int(task.ordinal);
                    ls.write_long(task.offset);
                    ls.write_int(task.length);
                }
            };

            std::vector<uint8_t> cbuf;
            while (!abort_flag.load()) {
                enqueue_more();
                if (inflight.empty()) {
                    ls.write_int(-1);
                    ls.flush();
                    break;
                }
                if (!ls.flush()) {
                    set_err("Failed to send chunk pull request");
                    break;
                }
                ChunkTask cur = inflight.front();
                inflight.pop_front();

                cbuf.resize((size_t)cur.length);
                size_t got = 0;
                bool ok = true;
                while (got < cbuf.size()) {
                    if (abort_flag.load() || stop_.load()) {
                        set_err("Transfer canceled");
                        ok = false;
                        break;
                    }
                    size_t step = std::min<size_t>(65536, cbuf.size() - got);
                    int r = ls.read_some(cbuf.data() + got, step);
                    if (r <= 0) {
                        set_err("Unexpected end of transfer data stream");
                        ok = false;
                        break;
                    }
                    got += (size_t)r;
                    int64_t total_cur = bytes_done.fetch_add(r) + r;
                    if (on_progress_) on_progress_(total_cur, offer.total_bytes, entries[(size_t)cur.ordinal].rel_path);
                }
                if (!ok) break;

                bool finished = false;
                if (!writers[cur.ordinal]->write_chunk(cur.offset, cbuf.data(), cbuf.size(), finished)) {
                    set_err("Failed writing received file");
                    break;
                }
                if (finished) {
                    std::lock_guard<std::mutex> lk(ctrl_w_mtx);
                    ctrl_stream.write_int(cur.ordinal);
                    if (!ctrl_stream.flush()) {
                        set_err("Failed sending file confirmation");
                        break;
                    }
                }
            }
        } catch (...) {
            set_err("Receiver data lane exception");
        }
        alive.fetch_sub(1);
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < NUM_DATA_LANES; ++i) threads.emplace_back(lane_worker);

    while (alive.load() > 0 && !abort_flag.load()) {
        std::string ierr;
        if (!ctrl_stream.check_idle(50, &ierr)) {
            set_err(ierr);
            break;
        }
    }

    closesocket(dsrv);
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
    for (auto& [k, w] : writers) w->close();

    if (!first_err.empty()) {
        out_err = first_err;
        return false;
    }
    for (const auto& e : entries) {
        if (!e.completed) {
            out_err = "Incomplete transfer files";
            return false;
        }
    }

    // Confirm skipped non-empty files so MT Manager / Python / C++ senders mark them complete cleanly
    for (const auto& e : entries) {
        if (!e.is_dir && e.size > 0 && e.skipped) {
            ctrl_stream.write_int(e.ordinal);
        }
    }
    ctrl_stream.write_int(-1);
    if (!ctrl_stream.flush()) {
        out_err = "Failed to send data-end sentinel";
        return false;
    }
    return true;
}

} // namespace mtqt
