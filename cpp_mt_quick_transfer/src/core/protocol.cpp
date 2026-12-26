#include "core/protocol.h"
#include "core/gzip_util.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>
#include <sstream>

namespace mtqt {

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(needed, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), needed);
    return w;
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string s(needed, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), needed, nullptr, nullptr);
    return s;
}

size_t utf16_len(const std::string& utf8) {
    if (utf8.empty()) return 0;
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0);
    return n > 0 ? (size_t)n : 0;
}

// ---------------------------------------------------------------------------
// Java Modified UTF-8
// ---------------------------------------------------------------------------

std::vector<uint8_t> encode_mutf8(const std::string& utf8) {
    std::wstring w = utf8_to_wide(utf8);
    std::vector<uint8_t> out;
    out.reserve(utf8.size() + 8);
    for (wchar_t wc : w) {
        uint16_t c = (uint16_t)wc;
        if (c >= 0x0001 && c <= 0x007F) {
            out.push_back((uint8_t)c);
        } else if (c <= 0x07FF) {
            out.push_back((uint8_t)(0xC0 | ((c >> 6) & 0x1F)));
            out.push_back((uint8_t)(0x80 | (c & 0x3F)));
        } else {
            out.push_back((uint8_t)(0xE0 | ((c >> 12) & 0x0F)));
            out.push_back((uint8_t)(0x80 | ((c >> 6) & 0x3F)));
            out.push_back((uint8_t)(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

bool decode_mutf8(const uint8_t* data, size_t len, std::string& out_utf8) {
    std::wstring w;
    w.reserve(len);
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = data[i];
        uint16_t c = 0;
        if (b0 < 0x80) {
            c = b0;
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0) {
            if (i + 1 >= len) return false;
            uint8_t b1 = data[i + 1];
            if ((b1 & 0xC0) != 0x80) return false;
            c = (uint16_t)(((b0 & 0x1F) << 6) | (b1 & 0x3F));
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0) {
            if (i + 2 >= len) return false;
            uint8_t b1 = data[i + 1];
            uint8_t b2 = data[i + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            c = (uint16_t)(((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F));
            i += 3;
        } else {
            return false;
        }
        w.push_back((wchar_t)c);
    }
    out_utf8 = wide_to_utf8(w);
    return true;
}

// ---------------------------------------------------------------------------
// Validation & Identity Helpers
// ---------------------------------------------------------------------------

std::string normalize_device_type(const std::string& dt) {
    if (dt == "phone" || dt == "tablet") return dt;
    return "unknown";
}

std::string sanitize_device_name(const std::string& name) {
    std::wstring w = utf8_to_wide(name);
    // Trim leading/trailing whitespace
    auto is_ws = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (!w.empty() && is_ws(w.front())) w.erase(w.begin());
    while (!w.empty() && is_ws(w.back())) w.pop_back();
    if (w.empty()) return "Windows-PC";

    while (!w.empty()) {
        std::string u8 = wide_to_utf8(w);
        if (w.size() <= MAX_DEVICE_NAME_CHARS && u8.size() <= MAX_DEVICE_NAME_UTF8_BYTES) {
            return u8;
        }
        // Pop full surrogate pair if needed
        if (w.size() >= 2 && w.back() >= 0xDC00 && w.back() <= 0xDFFF &&
            w[w.size() - 2] >= 0xD800 && w[w.size() - 2] <= 0xDBFF) {
            w.resize(w.size() - 2);
        } else {
            w.pop_back();
        }
    }
    return "Windows-PC";
}

bool is_valid_fingerprint(const std::string& fp) {
    if (fp.size() != 64) return false;
    for (char c : fp) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool is_valid_uuid_canonical(const std::string& s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else {
            char c = s[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        }
    }
    return true;
}

std::string generate_uuid_v4() {
    uint8_t b[16] = {};
    BCryptGenRandom(nullptr, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40); // version 4
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80); // variant 1
    char buf[40];
    std::snprintf(buf, sizeof(buf),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                  b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return std::string(buf);
}

bool validate_transfer_path(const std::string& rel_path, std::string* err) {
    if (rel_path.empty() || utf16_len(rel_path) > MAX_PATH_CHARS) {
        if (err) *err = "Invalid transfer path";
        return false;
    }
    if (rel_path.front() == '/' ||
        rel_path.find('\0') != std::string::npos ||
        rel_path.find('\\') != std::string::npos) {
        if (err) *err = "Invalid transfer path";
        return false;
    }
    int slashes = 0;
    size_t start = 0;
    while (true) {
        size_t pos = rel_path.find('/', start);
        std::string comp = (pos == std::string::npos) ? rel_path.substr(start) : rel_path.substr(start, pos - start);
        if (comp.empty() || comp == "." || comp == "..") {
            if (err) *err = "Invalid transfer component";
            return false;
        }
        if (pos == std::string::npos) break;
        ++slashes;
        if (slashes > MAX_TREE_DEPTH) {
            if (err) *err = "Transfer tree exceeds limit";
            return false;
        }
        start = pos + 1;
    }
    return true;
}

std::vector<uint8_t> sha256_bytes(const uint8_t* data, size_t len) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    std::vector<uint8_t> digest(32, 0);
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0) {
            if (len > 0) BCryptHashData(hHash, (PUCHAR)data, (ULONG)len, 0);
            BCryptFinishHash(hHash, digest.data(), 32, 0);
            BCryptDestroyHash(hHash);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    return digest;
}

std::string sha256_hex(const uint8_t* data, size_t len) {
    auto d = sha256_bytes(data, len);
    static const char hex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        out[i * 2]     = hex[(d[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[d[i] & 0xF];
    }
    return out;
}

std::string compute_verification_code(const std::string& sender_fp, const std::string& receiver_fp) {
    std::string payload = sender_fp + ":" + receiver_fp;
    auto digest = sha256_bytes((const uint8_t*)payload.data(), payload.size());
    // BigInteger(1, digest) mod 1,000,000
    uint64_t rem = 0;
    for (uint8_t b : digest) {
        rem = ((rem << 8) | b) % 1000000ULL;
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%03u %03u", (unsigned)(rem / 1000ULL), (unsigned)(rem % 1000ULL));
    return std::string(buf);
}

std::string normalize_pairing_code_digits(const std::string& input) {
    std::string digits;
    for (char c : input) {
        if (c >= '0' && c <= '9') digits.push_back(c);
    }
    return digits;
}

// ---------------------------------------------------------------------------
// Text preview (exact match with Java Ll/ܺ۟ܰ;)
// ---------------------------------------------------------------------------

static bool is_java_ws_or_space(uint32_t cp) {
    if (cp == 0x09 || cp == 0x0A || cp == 0x0B || cp == 0x0C || cp == 0x0D ||
        cp == 0x1C || cp == 0x1D || cp == 0x1E || cp == 0x1F || cp == 0x20 ||
        cp == 0xA0 || cp == 0x1680 || cp == 0x2028 || cp == 0x2029 ||
        cp == 0x202F || cp == 0x205F || cp == 0x3000) {
        return true;
    }
    if (cp >= 0x2000 && cp <= 0x200A) return true;
    return false;
}

std::string compute_text_preview(const std::string& utf8_text) {
    std::wstring w = utf8_to_wide(utf8_text);
    std::wstring out;
    out.reserve(81);
    bool pending_space = false;

    size_t i = 0, n = w.size();
    while (i < n) {
        uint32_t cp = w[i];
        size_t cc = 1;
        if (i + 1 < n && cp >= 0xD800 && cp <= 0xDBFF && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            cp = 0x10000 + (((cp - 0xD800) << 10) | (w[i + 1] - 0xDC00));
            cc = 2;
        }
        i += cc;
        if (is_java_ws_or_space(cp)) {
            if (!out.empty()) pending_space = true;
            continue;
        }
        size_t needed = out.size() + (pending_space ? 1 : 0) + cc;
        if (needed > 80) {
            out.push_back(L'\u2026');
            return wide_to_utf8(out);
        }
        if (pending_space) {
            out.push_back(L' ');
            pending_space = false;
        }
        if (cc == 2) {
            uint32_t v = cp - 0x10000;
            out.push_back((wchar_t)(0xD800 + (v >> 10)));
            out.push_back((wchar_t)(0xDC00 + (v & 0x3FF)));
        } else {
            out.push_back((wchar_t)cp);
        }
    }
    return wide_to_utf8(out);
}

bool validate_compressed_text_size(int32_t u16_len, int64_t gz_len) {
    if (u16_len < 1 || u16_len > MAX_TEXT_UTF16_LEN) return false;
    if (gz_len < MIN_GZIP_BYTES || gz_len > (int64_t)u16_len * 4LL + 128LL) return false;
    return true;
}

bool compress_text_payload(const std::string& utf8_text, std::vector<uint8_t>& out_gz,
                           int32_t& out_u16_len, std::string& out_preview, std::string* err) {
    size_t u16 = utf16_len(utf8_text);
    if (u16 < 1 || u16 > (size_t)MAX_TEXT_UTF16_LEN) {
        if (err) *err = "Text length out of range";
        return false;
    }
    out_u16_len = (int32_t)u16;
    out_preview = compute_text_preview(utf8_text);
    if (!gzip_compress((const uint8_t*)utf8_text.data(), utf8_text.size(), out_gz)) {
        if (err) *err = "GZIP compression failed";
        return false;
    }
    if (!validate_compressed_text_size(out_u16_len, (int64_t)out_gz.size())) {
        if (err) *err = "Invalid compressed text size";
        return false;
    }
    return true;
}

bool decompress_text_payload(const std::vector<uint8_t>& gz, int32_t declared_u16_len,
                             const std::string* expected_preview, std::string& out_utf8,
                             std::string* err) {
    if (!validate_compressed_text_size(declared_u16_len, (int64_t)gz.size())) {
        if (err) *err = "Invalid compressed text size";
        return false;
    }
    std::vector<uint8_t> raw;
    if (!gzip_decompress(gz.data(), gz.size(), raw, (size_t)declared_u16_len * 4 + 1024)) {
        if (err) *err = "GZIP decompression failed";
        return false;
    }
    out_utf8.assign((const char*)raw.data(), raw.size());
    int actual_u16 = out_utf8.empty() ? 0
        : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, out_utf8.data(), (int)out_utf8.size(), nullptr, 0);
    if (actual_u16 <= 0) {
        if (err) *err = "Invalid UTF-8 text payload";
        return false;
    }
    if (actual_u16 != declared_u16_len) {
        if (err) *err = "Incomplete or oversized text transfer";
        return false;
    }
    if (expected_preview) {
        std::string actual_prev = compute_text_preview(out_utf8);
        if (actual_prev != *expected_preview) {
            if (err) *err = "Text preview mismatch";
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// UDP Discovery codec (LITTLE-ENDIAN)
// ---------------------------------------------------------------------------

static void put_le16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back((uint8_t)(x & 0xFF));
    v.push_back((uint8_t)((x >> 8) & 0xFF));
}
static void put_le32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x & 0xFF));
    v.push_back((uint8_t)((x >> 8) & 0xFF));
    v.push_back((uint8_t)((x >> 16) & 0xFF));
    v.push_back((uint8_t)((x >> 24) & 0xFF));
}
static void put_le64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; ++i) v.push_back((uint8_t)((x >> (i * 8)) & 0xFF));
}
static void put_udp_str(std::vector<uint8_t>& v, const std::string& s) {
    put_le16(v, (uint16_t)s.size());
    v.insert(v.end(), s.begin(), s.end());
}
static uint16_t get_le16(const uint8_t* p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t get_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t get_le64(const uint8_t* p) {
    uint64_t r = 0;
    for (int i = 7; i >= 0; --i) r = (r << 8) | p[i];
    return r;
}
static bool get_udp_str(const uint8_t* p, size_t len, size_t& off, std::string& out) {
    if (off + 2 > len) return false;
    uint16_t slen = get_le16(p + off);
    off += 2;
    if (off + slen > len) return false;
    out.assign((const char*)(p + off), slen);
    off += slen;
    return true;
}

std::vector<uint8_t> encode_udp_probe(uint64_t nonce) {
    std::vector<uint8_t> v;
    v.reserve(14);
    put_le32(v, MAGIC_UDP);
    v.push_back(UDP_VERSION);
    v.push_back(UDP_TYPE_PROBE);
    put_le64(v, nonce);
    return v;
}

std::optional<uint64_t> decode_udp_probe(const uint8_t* data, size_t len) {
    if (len != UDP_PROBE_LEN) return std::nullopt;
    if (get_le32(data) != MAGIC_UDP) return std::nullopt;
    if (data[4] != UDP_VERSION || data[5] != UDP_TYPE_PROBE) return std::nullopt;
    return get_le64(data + 6);
}

std::vector<uint8_t> encode_udp_response(uint64_t nonce, uint16_t tcp_port,
                                         const std::string& device_name,
                                         const std::string& fingerprint,
                                         const std::string& host_hash,
                                         const std::string& device_type) {
    std::vector<uint8_t> v;
    v.reserve(256);
    put_le32(v, MAGIC_UDP);
    v.push_back(UDP_VERSION);
    v.push_back(UDP_TYPE_RESPONSE);
    put_le64(v, nonce);
    put_le16(v, tcp_port);
    put_udp_str(v, sanitize_device_name(device_name));
    put_udp_str(v, fingerprint);
    put_udp_str(v, host_hash);
    put_udp_str(v, normalize_device_type(device_type));
    return v;
}

std::optional<PeerEndpoint> decode_udp_response(const uint8_t* data, size_t len,
                                                const std::string& source_ip,
                                                std::optional<uint64_t> expected_nonce) {
    if (len < 16 || len > UDP_MAX_PACKET_LEN) return std::nullopt;
    if (get_le32(data) != MAGIC_UDP) return std::nullopt;
    if (data[4] != UDP_VERSION || data[5] != UDP_TYPE_RESPONSE) return std::nullopt;
    uint64_t nonce = get_le64(data + 6);
    if (expected_nonce && *expected_nonce != nonce) return std::nullopt;
    uint16_t tcp_port = get_le16(data + 14);
    if (tcp_port == 0) return std::nullopt;

    size_t off = 16;
    std::string name, fp, hhash, dtype;
    if (!get_udp_str(data, len, off, name)) return std::nullopt;
    if (!get_udp_str(data, len, off, fp)) return std::nullopt;
    if (!get_udp_str(data, len, off, hhash)) return std::nullopt;
    if (!get_udp_str(data, len, off, dtype)) return std::nullopt;
    if (off != len) return std::nullopt;
    if (name.size() > MAX_DEVICE_NAME_UTF8_BYTES) return std::nullopt;
    if (!is_valid_fingerprint(fp)) return std::nullopt;

    PeerEndpoint ep;
    ep.name = name;
    ep.fingerprint = fp;
    ep.host = source_ip;
    ep.port = tcp_port;
    ep.device_type = normalize_device_type(dtype);
    ep.source = "udp";
    ep.host_hash = hhash;
    return ep;
}

// ---------------------------------------------------------------------------
// QR Code Payload Codec ("mtquick:1\n...")
// ---------------------------------------------------------------------------

static bool is_valid_qr_ipv4(const std::string& s) {
    in_addr a{};
    if (inet_pton(AF_INET, s.c_str(), &a) != 1) return false;
    uint32_t h = ntohl(a.S_un.S_addr);
    if (h == 0) return false;                     // 0.0.0.0
    if ((h >> 24) == 127) return false;           // 127.0.0.0/8
    if ((h >> 28) == 0xE) return false;           // 224.0.0.0/4 multicast
    return true;
}

std::string encode_qr_payload(const std::string& fingerprint, uint16_t port,
                              const std::vector<std::string>& ipv4_list,
                              const std::string& device_name) {
    std::vector<std::string> valid;
    for (const auto& ip : ipv4_list) {
        if (is_valid_qr_ipv4(ip) && std::find(valid.begin(), valid.end(), ip) == valid.end()) {
            valid.push_back(ip);
        }
    }
    if (valid.empty() || !is_valid_fingerprint(fingerprint) || port == 0) return {};
    std::ostringstream oss;
    oss << "mtquick:1\n" << fingerprint << "\n" << port << "\n";
    for (size_t i = 0; i < valid.size(); ++i) {
        if (i > 0) oss << ",";
        oss << valid[i];
    }
    oss << "\n" << sanitize_device_name(device_name);
    return oss.str();
}

std::vector<PeerEndpoint> parse_qr_payload(const std::string& qr_text, std::string* err) {
    // Normalize CRLF -> LF just in case user pasted from clipboard
    std::string norm;
    norm.reserve(qr_text.size());
    for (size_t i = 0; i < qr_text.size(); ++i) {
        if (qr_text[i] == '\r') continue;
        norm.push_back(qr_text[i]);
    }
    if (norm.size() > MAX_QR_LEN || norm.rfind("mtquick:1\n", 0) != 0) {
        if (err) *err = "无效的 MT 快传二维码（缺少 mtquick:1 头）";
        return {};
    }
    std::vector<std::string> lines;
    size_t pos = 0;
    for (int k = 0; k < 4; ++k) {
        size_t nl = norm.find('\n', pos);
        if (nl == std::string::npos) {
            if (err) *err = "二维码格式不完整";
            return {};
        }
        lines.push_back(norm.substr(pos, nl - pos));
        pos = nl + 1;
    }
    lines.push_back(norm.substr(pos));

    const std::string& fp = lines[1];
    if (!is_valid_fingerprint(fp)) {
        if (err) *err = "二维码设备指纹格式无效";
        return {};
    }
    int port_val = 0;
    try {
        size_t idx = 0;
        port_val = std::stoi(lines[2], &idx);
        if (idx != lines[2].size() || port_val < 1 || port_val > 65535) {
            if (err) *err = "二维码端口无效";
            return {};
        }
    } catch (...) {
        if (err) *err = "二维码端口解析失败";
        return {};
    }
    const std::string& name = lines[4];
    if (name.empty()) {
        if (err) *err = "二维码设备名为空";
        return {};
    }

    std::vector<PeerEndpoint> result;
    std::set<std::string> seen;
    size_t ip_start = 0;
    while (true) {
        size_t comma = lines[3].find(',', ip_start);
        std::string ip = (comma == std::string::npos) ? lines[3].substr(ip_start) : lines[3].substr(ip_start, comma - ip_start);
        if (!is_valid_qr_ipv4(ip)) {
            if (err) *err = "二维码包含无效的 IPv4 地址: " + ip;
            return {};
        }
        if (seen.insert(ip).second) {
            PeerEndpoint ep;
            ep.name = name;
            ep.fingerprint = fp;
            ep.host = ip;
            ep.port = (uint16_t)port_val;
            ep.source = "qr";
            result.push_back(std::move(ep));
        }
        if (comma == std::string::npos) break;
        ip_start = comma + 1;
    }
    return result;
}

// ---------------------------------------------------------------------------
// LAN Network Helpers (GetAdaptersAddresses)
// ---------------------------------------------------------------------------

bool is_allowed_lan_address(const std::string& ip) {
    in_addr v4{};
    if (inet_pton(AF_INET, ip.c_str(), &v4) == 1) {
        uint32_t h = ntohl(v4.S_un.S_addr);
        if (h == 0) return false;
        if ((h >> 28) == 0xE) return false; // multicast
        if ((h >> 24) == 127) return true;  // loopback
        if ((h >> 24) == 10) return true;   // 10.0.0.0/8
        if ((h >> 20) == 0xAC1) return true; // 172.16.0.0/12
        if ((h >> 16) == 0xC0A8) return true; // 192.168.0.0/16
        if ((h >> 16) == 0xA9FE) return true; // 169.254.0.0/16 link-local
        if ((h >> 22) == (100u << 2 | 1u)) return true; // 100.64.0.0/10
        return false;
    }
    in6_addr v6{};
    if (inet_pton(AF_INET6, ip.c_str(), &v6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&v6)) return true;
        if (IN6_IS_ADDR_LINKLOCAL(&v6)) return true;
        if ((v6.s6_bytes[0] & 0xFE) == 0xFC) return true; // fc00::/7 ULA
    }
    return false;
}

static bool is_virtual_or_vpn_adapter(const std::wstring& desc, const std::wstring& fname, uint32_t ip_host) {
    // 198.18.0.0/15 is RFC 2544 benchmarking / Clash & Mihomo Fake-IP TUN range
    if ((ip_host >> 17) == (198u << 7 | 9u)) return true;
    auto has_kw = [](const std::wstring& s) {
        static const wchar_t* kws[] = {
            L"Virtual", L"VMware", L"vEthernet", L"WSL", L"Loopback",
            L"TAP-", L"TUN", L"Wintun", L"Mihomo", L"Clash", L"Meta",
            L"WireGuard", L"Tailscale", L"ZeroTier", L"Hyper-V", L"Bluetooth", L"蓝牙"
        };
        for (const wchar_t* kw : kws) {
            if (s.find(kw) != std::wstring::npos) return true;
        }
        return false;
    };
    return has_kw(desc) || has_kw(fname);
}

std::vector<LanInterface> get_lan_interfaces() {
    std::vector<LanInterface> list;
    ULONG bufLen = 32768;
    std::vector<uint8_t> buf(bufLen);
    ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, (PIP_ADAPTER_ADDRESSES)buf.data(), &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, (PIP_ADAPTER_ADDRESSES)buf.data(), &bufLen);
    }
    if (ret != NO_ERROR) return list;

    for (auto* a = (PIP_ADAPTER_ADDRESSES)buf.data(); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;

        int prio = 5;
        if (a->IfType == IF_TYPE_IEEE80211) prio = 1;            // Wi-Fi
        else if (a->IfType == IF_TYPE_ETHERNET_CSMACD) prio = 2; // Ethernet

        std::wstring desc = a->Description ? a->Description : L"";
        std::wstring fname = a->FriendlyName ? a->FriendlyName : L"";

        for (auto* ua = a->FirstUnicastAddress; ua; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = (sockaddr_in*)ua->Address.lpSockaddr;
            uint32_t ipHost = ntohl(sin->sin_addr.S_un.S_addr);
            if (ipHost == 0 || (ipHost >> 24) == 127) continue;
            if ((ipHost >> 16) == 0xA9FE) continue; // skip APIPA 169.254.x.x

            bool is_virt = is_virtual_or_vpn_adapter(desc, fname, ipHost);
            // Never use 198.18.0.0/15 Clash/Mihomo Fake-IP TUN for LAN transfer or discovery
            if ((ipHost >> 17) == (198u << 7 | 9u)) continue;

            char ipStr[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr));

            uint8_t prefix = ua->OnLinkPrefixLength;
            if (prefix > 32) prefix = 24;
            uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));
            uint32_t bcastHost = ipHost | ~mask;
            in_addr bAddr{};
            bAddr.S_un.S_addr = htonl(bcastHost);
            char bcastStr[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &bAddr, bcastStr, sizeof(bcastStr));

            LanInterface li;
            li.ip = ipStr;
            li.broadcast = bcastStr;
            li.if_index = a->IfIndex;
            li.priority = prio + (is_virt ? 10 : 0);
            li.is_virtual = is_virt;
            list.push_back(std::move(li));
        }
    }
    std::sort(list.begin(), list.end(), [](const LanInterface& x, const LanInterface& y) {
        return x.priority < y.priority;
    });
    return list;
}

std::vector<std::string> get_lan_arp_neighbors(uint32_t if_index) {
    std::vector<std::string> out;
    ULONG sz = 0;
    GetIpNetTable(nullptr, &sz, FALSE);
    if (sz == 0) return out;
    std::vector<uint8_t> buf(sz);
    auto* tbl = reinterpret_cast<PMIB_IPNETTABLE>(buf.data());
    if (GetIpNetTable(tbl, &sz, FALSE) != NO_ERROR) return out;

    std::set<std::string> seen;
    for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
        const auto& row = tbl->table[i];
        if (if_index != 0 && row.dwIndex != if_index) continue;
        if (row.dwType != MIB_IPNET_TYPE_DYNAMIC && row.dwType != MIB_IPNET_TYPE_STATIC) continue;
        uint32_t h = ntohl(row.dwAddr);
        if (h == 0 || (h >> 24) == 127 || (h >> 28) == 0xE || (h & 0xFF) == 255 || (h & 0xFF) == 0) continue;
        if ((h >> 17) == (198u << 7 | 9u)) continue; // skip Clash/Mihomo TUN fake-IP
        in_addr a{};
        a.S_un.S_addr = row.dwAddr;
        char ipStr[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &a, ipStr, sizeof(ipStr));
        if (is_allowed_lan_address(ipStr) && seen.insert(ipStr).second) {
            out.push_back(ipStr);
        }
    }
    return out;
}

std::vector<std::string> get_local_ipv4_addresses() {
    std::vector<std::string> out;
    for (const auto& info : get_lan_interfaces()) {
        if (std::find(out.begin(), out.end(), info.ip) == out.end()) {
            out.push_back(info.ip);
        }
    }
    return out;
}

std::vector<std::string> get_preferred_lan_ipv4_addresses() {
    std::vector<std::string> physical;
    std::vector<std::string> all;
    for (const auto& info : get_lan_interfaces()) {
        if (std::find(all.begin(), all.end(), info.ip) == all.end()) {
            all.push_back(info.ip);
        }
        if (!info.is_virtual && std::find(physical.begin(), physical.end(), info.ip) == physical.end()) {
            physical.push_back(info.ip);
        }
    }
    return !physical.empty() ? physical : all;
}

std::vector<std::string> get_broadcast_targets() {
    std::vector<std::string> out;
    for (const auto& info : get_lan_interfaces()) {
        if (!info.broadcast.empty() && std::find(out.begin(), out.end(), info.broadcast) == out.end()) {
            out.push_back(info.broadcast);
        }
    }
    if (std::find(out.begin(), out.end(), "255.255.255.255") == out.end()) {
        out.push_back("255.255.255.255");
    }
    return out;
}

std::string get_default_device_name() {
    wchar_t buf[256] = {};
    DWORD sz = 256;
    if (GetComputerNameExW(ComputerNameDnsHostname, buf, &sz) && sz > 0) {
        return sanitize_device_name(wide_to_utf8(std::wstring(buf, sz)));
    }
    return "Windows-PC";
}

std::string format_bytes(int64_t bytes) {
    static const char* units[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)(bytes < 0 ? 0 : bytes);
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        ++u;
    }
    char buf[64];
    if (u == 0) std::snprintf(buf, sizeof(buf), "%lld B", (long long)bytes);
    else std::snprintf(buf, sizeof(buf), "%.2f %s", v, units[u]);
    return buf;
}

} // namespace mtqt
