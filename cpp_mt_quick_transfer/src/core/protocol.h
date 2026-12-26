#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mtqt {

// Wire magic constants
constexpr uint32_t MAGIC_FILE = 0x4D545135u; // "MTQ5" (1297371445)
constexpr uint32_t MAGIC_TEXT = 0x4D545432u; // "MTT2" (1297372210)
constexpr uint32_t MAGIC_UDP  = 0x4D545144u; // "MTQD" (1297371460) -> LE wire "DQTM"

constexpr uint8_t  UDP_VERSION = 1;
constexpr uint8_t  UDP_TYPE_PROBE = 1;
constexpr uint8_t  UDP_TYPE_RESPONSE = 2;
constexpr uint16_t UDP_PORT_BASE = 54871;
constexpr uint16_t UDP_PORT_COUNT = 8; // 54871..54878
constexpr size_t   UDP_PROBE_LEN = 14;
constexpr size_t   UDP_MAX_PACKET_LEN = 512;

constexpr const char* MDNS_SERVICE_TYPE = "_mtquick._tcp.local.";
constexpr const char* MDNS_PROTOCOL_VERSION = "5";
constexpr const char* MDNS_MULTICAST_ADDR = "224.0.0.251";
constexpr uint16_t    MDNS_PORT = 5353;

constexpr int      NUM_DATA_LANES = 4;
constexpr uint32_t MAX_CHUNK_SIZE = 4u * 1024u * 1024u;
constexpr uint32_t SMALL_FILE_THRESHOLD = 1u * 1024u * 1024u;
constexpr uint32_t DEFAULT_CHUNK_SIZE = 1u * 1024u * 1024u;
constexpr size_t   MAX_PIPELINE_DEPTH = 2;

constexpr size_t   MAX_DEVICE_NAME_CHARS = 80;
constexpr size_t   MAX_DEVICE_NAME_UTF8_BYTES = 120;
constexpr size_t   MAX_TITLE_CHARS = 300;
constexpr size_t   MAX_TEXT_PREVIEW_CHARS = 81;
constexpr size_t   MAX_PREVIEW_ITEMS = 3;
constexpr size_t   MAX_THUMBNAIL_BYTES = 131072;
constexpr int      MAX_THUMBNAIL_DIM = 128;
constexpr int32_t  MAX_TEXT_UTF16_LEN = 16 * 1024 * 1024;
constexpr int64_t  MIN_GZIP_BYTES = 18;
constexpr size_t   MAX_PATH_CHARS = 4096;
constexpr int      MAX_TREE_DEPTH = 128;
constexpr size_t   MAX_QR_LEN = 2953;

struct PeerEndpoint {
    std::string name;
    std::string fingerprint; // 64 lowercase hex SHA-256, or empty for manual IP:port
    std::string host;
    uint16_t    port = 0;
    std::string device_type = "unknown"; // "phone" | "tablet" | "unknown"
    std::string source = "manual";       // "udp" | "mdns" | "qr" | "manual"
    std::string host_hash;
    std::string pairing_code;            // Precomputed "XXX XXX" (sender=local, receiver=peer)
};

struct FileSummary {
    int32_t                  top_level_count = 0;
    std::vector<std::string> preview_names;
    std::vector<uint8_t>     thumbnail_bytes;
};

struct TransferOffer {
    std::string transfer_id;
    bool        is_text = false;
    std::string sender_name;
    std::string sender_fingerprint;
    std::string sender_device_type = "unknown";
    std::string title;
    int32_t     entry_count = 0;
    int64_t     total_bytes = 0;
    std::string verification_code;
    std::string remote_ip;
    uint16_t    remote_port = 0;
    FileSummary file_summary;
    int32_t     text_length = -1;
    std::string text_syntax = "Text";
};

enum class ConflictPolicy : int {
    AutoRename = 0, // 自动重命名，不覆盖（默认，与 MT 管理器一致）
    Overwrite  = 1, // 覆盖同名文件（同名文件夹合并进入）
    Skip       = 2, // 跳过已存在的同名文件（不重复传输）
};

struct ManifestEntry {
    int32_t      ordinal = 0;
    std::string  rel_path;       // UTF-8 forward-slash relative path
    bool         is_dir = false;
    int64_t      size = 0;
    int64_t      last_modified_ms = 0;
    std::wstring local_path;     // Windows wide filesystem path
    bool         completed = false;
    bool         skipped = false;
};

// UTF-8 <-> UTF-16 conversions (Windows native)
std::wstring utf8_to_wide(const std::string& s);
std::string  wide_to_utf8(const std::wstring& w);
size_t       utf16_len(const std::string& utf8);

// Java Modified UTF-8 (DataInputStream.readUTF / DataOutputStream.writeUTF)
std::vector<uint8_t> encode_mutf8(const std::string& utf8);
bool                 decode_mutf8(const uint8_t* data, size_t len, std::string& out_utf8);

// Validation & normalization
std::string normalize_device_type(const std::string& dt);
std::string sanitize_device_name(const std::string& name);
bool        is_valid_fingerprint(const std::string& fp);
bool        is_valid_uuid_canonical(const std::string& s);
std::string generate_uuid_v4();
bool        validate_transfer_path(const std::string& rel_path, std::string* err = nullptr);

// Hashing & SAS pairing code ("XXX XXX")
std::string sha256_hex(const uint8_t* data, size_t len);
std::vector<uint8_t> sha256_bytes(const uint8_t* data, size_t len);
std::string compute_verification_code(const std::string& sender_fp, const std::string& receiver_fp);
std::string normalize_pairing_code_digits(const std::string& input); // "123 456" -> "123456"

// Text preview & GZIP text payload (exact match with Ll/ܺ۟ܰ;)
std::string compute_text_preview(const std::string& utf8_text);
bool        validate_compressed_text_size(int32_t u16_len, int64_t gz_len);
bool        compress_text_payload(const std::string& utf8_text, std::vector<uint8_t>& out_gz,
                                  int32_t& out_u16_len, std::string& out_preview, std::string* err = nullptr);
bool        decompress_text_payload(const std::vector<uint8_t>& gz, int32_t declared_u16_len,
                                    const std::string* expected_preview, std::string& out_utf8,
                                    std::string* err = nullptr);

// UDP Discovery (LITTLE-ENDIAN MTQD v1)
std::vector<uint8_t>       encode_udp_probe(uint64_t nonce);
std::optional<uint64_t>    decode_udp_probe(const uint8_t* data, size_t len);
std::vector<uint8_t>       encode_udp_response(uint64_t nonce, uint16_t tcp_port,
                                               const std::string& device_name,
                                               const std::string& fingerprint,
                                               const std::string& host_hash = "",
                                               const std::string& device_type = "unknown");
std::optional<PeerEndpoint> decode_udp_response(const uint8_t* data, size_t len,
                                                const std::string& source_ip,
                                                std::optional<uint64_t> expected_nonce = std::nullopt);

// QR Code payload ("mtquick:1\n...")
std::string               encode_qr_payload(const std::string& fingerprint, uint16_t port,
                                            const std::vector<std::string>& ipv4_list,
                                            const std::string& device_name);
std::vector<PeerEndpoint> parse_qr_payload(const std::string& qr_text, std::string* err = nullptr);

// Networking helpers
struct LanInterface {
    std::string ip;
    std::string broadcast;
    uint32_t    if_index = 0;
    int         priority = 10;
    bool        is_virtual = false;
};

bool                      is_allowed_lan_address(const std::string& ip);
std::vector<LanInterface> get_lan_interfaces();
std::vector<std::string>  get_lan_arp_neighbors(uint32_t if_index = 0);
std::vector<std::string>  get_local_ipv4_addresses();
std::vector<std::string>  get_preferred_lan_ipv4_addresses();
std::vector<std::string>  get_broadcast_targets();
std::string               get_default_device_name();
std::string               format_bytes(int64_t bytes);

} // namespace mtqt
