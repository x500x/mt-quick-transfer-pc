#include "core/discovery.h"

#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <set>
#include <tuple>

namespace mtqt {

bool probe_peer_tls(const std::shared_ptr<TransferIdentity>& identity,
                    const std::string& host, uint16_t port,
                    const std::string& expected_fp,
                    std::string& out_actual_fp,
                    int timeout_ms) {
    if (!identity || !identity->valid()) return false;
    if (!expected_fp.empty() && expected_fp == identity->fingerprint()) return false;
    if (!is_allowed_lan_address(host)) return false;

    SOCKET raw = tcp_connect_timeout(host, port, timeout_ms);
    if (raw == INVALID_SOCKET) return false;

    SchannelSocket tls(raw, identity, false);
    std::string err;
    if (!tls.handshake(timeout_ms, &err)) {
        tls.close();
        return false;
    }
    out_actual_fp = tls.peer_fingerprint();
    tls.close();
    if (!expected_fp.empty() && out_actual_fp != expected_fp) return false;
    return true;
}

// ---------------------------------------------------------------------------
// UDP Discovery Responder (54871..54878)
// ---------------------------------------------------------------------------

UdpDiscoveryResponder::UdpDiscoveryResponder(uint16_t tcp_port, std::string device_name,
                                             std::string fingerprint, std::string device_type)
    : tcp_port_(tcp_port),
      device_name_(sanitize_device_name(device_name)),
      fingerprint_(std::move(fingerprint)),
      device_type_(normalize_device_type(device_type)) {}

UdpDiscoveryResponder::~UdpDiscoveryResponder() {
    stop();
}

uint16_t UdpDiscoveryResponder::start() {
    ensure_winsock_init();
    for (uint16_t port = UDP_PORT_BASE; port < UDP_PORT_BASE + UDP_PORT_COUNT; ++port) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) continue;
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_addr.S_un.S_addr = INADDR_ANY;
        sin.sin_port = htons(port);
        if (bind(s, (sockaddr*)&sin, sizeof(sin)) == 0) {
            DWORD rto = 400;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rto, sizeof(rto));
            sock_ = s;
            bound_port_ = port;
            break;
        }
        closesocket(s);
    }
    if (sock_ == INVALID_SOCKET) return 0;

    stop_.store(false);
    thread_ = std::thread(&UdpDiscoveryResponder::loop, this);
    return bound_port_;
}

void UdpDiscoveryResponder::stop() {
    stop_.store(true);
    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
    if (thread_.joinable()) thread_.join();
    bound_port_ = 0;
}

void UdpDiscoveryResponder::loop() {
    using Key = std::tuple<uint32_t, uint16_t, uint64_t>;
    std::set<Key> seen;
    auto window_end = std::chrono::steady_clock::now();

    uint8_t buf[513];
    while (!stop_.load()) {
        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(sock_, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
        if (n <= 0) continue;

        auto nonce = decode_udp_probe(buf, (size_t)n);
        if (!nonce) continue;

        char ipStr[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &from.sin_addr, ipStr, sizeof(ipStr));
        if (!is_allowed_lan_address(ipStr)) continue;

        auto now = std::chrono::steady_clock::now();
        if (now >= window_end) {
            seen.clear();
            window_end = now + std::chrono::seconds(1);
        }
        if (seen.size() >= 32) continue;
        Key k{ from.sin_addr.S_un.S_addr, ntohs(from.sin_port), *nonce };
        if (!seen.insert(k).second) continue;

        auto resp = encode_udp_response(*nonce, tcp_port_, device_name_, fingerprint_, "", device_type_);
        sendto(sock_, (const char*)resp.data(), (int)resp.size(), 0, (sockaddr*)&from, fromLen);
    }
}

// ---------------------------------------------------------------------------
// Minimal Pure-C++ mDNS (_mtquick._tcp.local.) Codec + Responder
// ---------------------------------------------------------------------------

namespace {

static void put_be16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back((uint8_t)((x >> 8) & 0xFF));
    v.push_back((uint8_t)(x & 0xFF));
}
static void put_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)((x >> 24) & 0xFF));
    v.push_back((uint8_t)((x >> 16) & 0xFF));
    v.push_back((uint8_t)((x >> 8) & 0xFF));
    v.push_back((uint8_t)(x & 0xFF));
}
static uint16_t get_be16(const uint8_t* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static std::vector<uint8_t> dns_encode_name(const std::string& name) {
    std::vector<uint8_t> out;
    size_t pos = 0;
    while (pos < name.size()) {
        size_t dot = name.find('.', pos);
        std::string label = (dot == std::string::npos) ? name.substr(pos) : name.substr(pos, dot - pos);
        if (!label.empty() && label.size() <= 63) {
            out.push_back((uint8_t)label.size());
            out.insert(out.end(), label.begin(), label.end());
        }
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    out.push_back(0);
    return out;
}

static bool dns_decode_name(const uint8_t* pkt, size_t len, size_t& off, std::string& out) {
    out.clear();
    bool jumped = false;
    size_t orig_next = off;
    int hops = 0;
    while (off < len && hops++ < 64) {
        uint8_t b = pkt[off];
        if (b == 0) {
            off += 1;
            if (!jumped) orig_next = off;
            off = orig_next;
            if (!out.empty()) out.push_back('.');
            return true;
        }
        if ((b & 0xC0) == 0xC0) {
            if (off + 1 >= len) return false;
            size_t ptr = (size_t)(((b & 0x3F) << 8) | pkt[off + 1]);
            if (!jumped) {
                orig_next = off + 2;
                jumped = true;
            }
            off = ptr;
            continue;
        }
        off += 1;
        if (off + b > len) return false;
        if (!out.empty()) out.push_back('.');
        out.append((const char*)(pkt + off), b);
        off += b;
        if (!jumped) orig_next = off;
    }
    return false;
}

static std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

static std::vector<uint8_t> build_mdns_query() {
    std::vector<uint8_t> pkt;
    put_be16(pkt, 0); put_be16(pkt, 0);
    put_be16(pkt, 1); put_be16(pkt, 0); put_be16(pkt, 0); put_be16(pkt, 0);
    auto qn = dns_encode_name(MDNS_SERVICE_TYPE);
    pkt.insert(pkt.end(), qn.begin(), qn.end());
    put_be16(pkt, 12); // PTR
    put_be16(pkt, 1);  // IN
    return pkt;
}

static std::vector<uint8_t> build_mdns_announce(uint16_t tcp_port, const std::string& name,
                                                const std::string& fp, const std::string& dtype,
                                                const std::vector<std::string>& ips, uint32_t ttl) {
    std::string inst = "MT-" + fp.substr(0, 20) + "." + MDNS_SERVICE_TYPE;
    std::string host = "mt-" + fp.substr(0, 12) + ".local.";

    std::vector<uint8_t> txt;
    auto add_kv = [&](const std::string& k, const std::string& v) {
        std::string item = k + "=" + v;
        if (item.size() <= 255) {
            txt.push_back((uint8_t)item.size());
            txt.insert(txt.end(), item.begin(), item.end());
        }
    };
    add_kv("name", sanitize_device_name(name));
    add_kv("id", fp);
    add_kv("type", normalize_device_type(dtype));
    add_kv("protocol", MDNS_PROTOCOL_VERSION);

    std::vector<std::vector<uint8_t>> rrs;
    auto append_rr = [&](const std::string& owner, uint16_t rtype, uint16_t rclass, const std::vector<uint8_t>& rdata) {
        std::vector<uint8_t> rr = dns_encode_name(owner);
        put_be16(rr, rtype);
        put_be16(rr, rclass);
        put_be32(rr, ttl);
        put_be16(rr, (uint16_t)rdata.size());
        rr.insert(rr.end(), rdata.begin(), rdata.end());
        rrs.push_back(std::move(rr));
    };

    append_rr(MDNS_SERVICE_TYPE, 12, 1, dns_encode_name(inst)); // PTR
    {
        std::vector<uint8_t> srv;
        put_be16(srv, 0); put_be16(srv, 0); put_be16(srv, tcp_port);
        auto hn = dns_encode_name(host);
        srv.insert(srv.end(), hn.begin(), hn.end());
        append_rr(inst, 33, 0x8001, srv); // SRV
    }
    append_rr(inst, 16, 0x8001, txt); // TXT
    for (const auto& ip : ips) {
        in_addr a{};
        if (inet_pton(AF_INET, ip.c_str(), &a) == 1) {
            std::vector<uint8_t> rdata(4);
            std::memcpy(rdata.data(), &a.S_un.S_addr, 4);
            append_rr(host, 1, 0x8001, rdata); // A
        }
    }

    std::vector<uint8_t> pkt;
    put_be16(pkt, 0); put_be16(pkt, 0x8400);
    put_be16(pkt, 0); put_be16(pkt, (uint16_t)rrs.size());
    put_be16(pkt, 0); put_be16(pkt, 0);
    for (const auto& rr : rrs) pkt.insert(pkt.end(), rr.begin(), rr.end());
    return pkt;
}

static std::vector<PeerEndpoint> parse_mdns_response(const uint8_t* pkt, size_t len, const std::string& src_ip) {
    std::vector<PeerEndpoint> out;
    if (len < 12) return out;
    uint16_t flags = get_be16(pkt + 2);
    if ((flags & 0x8000u) == 0) return out;
    uint16_t qd = get_be16(pkt + 4);
    uint16_t an = get_be16(pkt + 6);
    uint16_t ns = get_be16(pkt + 8);
    uint16_t ar = get_be16(pkt + 10);

    size_t off = 12;
    std::string dummy;
    for (uint16_t i = 0; i < qd; ++i) {
        if (!dns_decode_name(pkt, len, off, dummy) || off + 4 > len) return out;
        off += 4;
    }

    std::map<std::string, std::pair<uint16_t, std::string>> srv_map;
    std::map<std::string, std::map<std::string, std::string>> txt_map;
    std::map<std::string, std::vector<std::string>> a_map;
    std::string suffix = std::string(".") + MDNS_SERVICE_TYPE;

    uint32_t total = (uint32_t)an + ns + ar;
    for (uint32_t i = 0; i < total && off < len; ++i) {
        std::string name;
        if (!dns_decode_name(pkt, len, off, name) || off + 10 > len) break;
        uint16_t rtype = get_be16(pkt + off);
        uint16_t rdlen = get_be16(pkt + off + 8);
        off += 10;
        if (off + rdlen > len) break;
        size_t rstart = off;
        off += rdlen;

        std::string lname = to_lower_ascii(name);
        if (rtype == 33 && rdlen >= 6) {
            uint16_t port = get_be16(pkt + rstart + 4);
            size_t toff = rstart + 6;
            std::string target;
            if (dns_decode_name(pkt, len, toff, target) &&
                lname.size() > suffix.size() && lname.compare(lname.size() - suffix.size(), suffix.size(), suffix) == 0) {
                srv_map[lname] = { port, to_lower_ascii(target) };
            }
        } else if (rtype == 16) {
            if (lname.size() > suffix.size() && lname.compare(lname.size() - suffix.size(), suffix.size(), suffix) == 0) {
                std::map<std::string, std::string> kv;
                size_t p = rstart;
                while (p < rstart + rdlen) {
                    uint8_t sl = pkt[p++];
                    if (p + sl > rstart + rdlen) break;
                    std::string item((const char*)(pkt + p), sl);
                    p += sl;
                    size_t eq = item.find('=');
                    if (eq != std::string::npos) kv[item.substr(0, eq)] = item.substr(eq + 1);
                }
                txt_map[lname] = std::move(kv);
            }
        } else if (rtype == 1 && rdlen == 4) {
            char ipBuf[INET_ADDRSTRLEN]{};
            in_addr a{};
            std::memcpy(&a.S_un.S_addr, pkt + rstart, 4);
            inet_ntop(AF_INET, &a, ipBuf, sizeof(ipBuf));
            a_map[lname].push_back(ipBuf);
        }
    }

    for (const auto& [inst, srv] : srv_map) {
        auto it = txt_map.find(inst);
        if (it == txt_map.end() || srv.first == 0) continue;
        const auto& kv = it->second;
        auto fpIt = kv.find("id");
        auto nmIt = kv.find("name");
        if (fpIt == kv.end() || nmIt == kv.end()) continue;
        if (!is_valid_fingerprint(fpIt->second) || nmIt->second.empty()) continue;

        std::string dtype = "unknown";
        auto dtIt = kv.find("type");
        if (dtIt != kv.end()) dtype = normalize_device_type(dtIt->second);

        auto ipsIt = a_map.find(srv.second);
        std::vector<std::string> ips = (ipsIt != a_map.end() && !ipsIt->second.empty())
                                           ? ipsIt->second
                                           : std::vector<std::string>{ src_ip };
        for (const auto& ip : ips) {
            PeerEndpoint ep;
            ep.name = nmIt->second;
            ep.fingerprint = fpIt->second;
            ep.host = ip;
            ep.port = srv.first;
            ep.device_type = dtype;
            ep.source = "mdns";
            out.push_back(std::move(ep));
        }
    }
    return out;
}

} // namespace

MdnsDiscoveryResponder::MdnsDiscoveryResponder(uint16_t tcp_port, std::string device_name,
                                               std::string fingerprint, std::string device_type)
    : tcp_port_(tcp_port),
      device_name_(sanitize_device_name(device_name)),
      fingerprint_(std::move(fingerprint)),
      device_type_(normalize_device_type(device_type)) {}

MdnsDiscoveryResponder::~MdnsDiscoveryResponder() {
    stop();
}

bool MdnsDiscoveryResponder::start() {
    ensure_winsock_init();
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;

    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.S_un.S_addr = INADDR_ANY;
    sin.sin_port = htons(MDNS_PORT);
    if (bind(s, (sockaddr*)&sin, sizeof(sin)) != 0) {
        closesocket(s);
        return false;
    }

    ip_mreq mreq{};
    inet_pton(AF_INET, MDNS_MULTICAST_ADDR, &mreq.imr_multiaddr);
    mreq.imr_interface.S_un.S_addr = INADDR_ANY;
    setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&mreq, sizeof(mreq));
    DWORD ttl = 255;
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof(ttl));
    DWORD rto = 400;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rto, sizeof(rto));

    sock_ = s;
    stop_.store(false);
    thread_ = std::thread(&MdnsDiscoveryResponder::loop, this);
    return true;
}

void MdnsDiscoveryResponder::send_announce(uint32_t ttl) {
    if (sock_ == INVALID_SOCKET) return;
    auto ips = get_local_ipv4_addresses();
    if (ips.empty()) return;
    auto pkt = build_mdns_announce(tcp_port_, device_name_, fingerprint_, device_type_, ips, ttl);
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(MDNS_PORT);
    inet_pton(AF_INET, MDNS_MULTICAST_ADDR, &dst.sin_addr);
    sendto(sock_, (const char*)pkt.data(), (int)pkt.size(), 0, (sockaddr*)&dst, sizeof(dst));
}

void MdnsDiscoveryResponder::loop() {
    send_announce(120);
    auto last_reply = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    uint8_t buf[4096];
    std::string suffix = std::string(".") + MDNS_SERVICE_TYPE;
    while (!stop_.load()) {
        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(sock_, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
        if (n < 12) continue;
        uint16_t flags = get_be16(buf + 2);
        if (flags & 0x8000u) continue;
        uint16_t qd = get_be16(buf + 4);
        size_t off = 12;
        bool matched = false;
        for (uint16_t i = 0; i < qd; ++i) {
            std::string qn;
            if (!dns_decode_name(buf, (size_t)n, off, qn) || off + 4 > (size_t)n) break;
            off += 4;
            std::string lq = to_lower_ascii(qn);
            if (lq == MDNS_SERVICE_TYPE ||
                (lq.size() > suffix.size() && lq.compare(lq.size() - suffix.size(), suffix.size(), suffix) == 0)) {
                matched = true;
                break;
            }
        }
        auto now = std::chrono::steady_clock::now();
        if (matched && now - last_reply >= std::chrono::milliseconds(250)) {
            last_reply = now;
            send_announce(120);
        }
    }
}

void MdnsDiscoveryResponder::stop() {
    stop_.store(true);
    if (sock_ != INVALID_SOCKET) {
        send_announce(0);
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
    if (thread_.joinable()) thread_.join();
}

// ---------------------------------------------------------------------------
// Unified LAN Peer Scanner
// ---------------------------------------------------------------------------

std::vector<PeerEndpoint> scan_lan_peers(
    const std::shared_ptr<TransferIdentity>& identity,
    int timeout_ms,
    const std::vector<std::string>& extra_targets,
    bool verify_tls,
    bool use_mdns,
    std::atomic<bool>* cancel) {

    ensure_winsock_init();
    uint64_t nonce = 0;
    BCryptGenRandom(nullptr, (PUCHAR)&nonce, sizeof(nonce), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    auto probe = encode_udp_probe(nonce);

    auto targets = get_broadcast_targets();
    for (const auto& t : extra_targets) {
        if (std::find(targets.begin(), targets.end(), t) == targets.end()) targets.push_back(t);
    }

    SOCKET udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp == INVALID_SOCKET) return {};

    BOOL bcast = TRUE;
    setsockopt(udp, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));
    sockaddr_in bindAddr{};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_addr.S_un.S_addr = INADDR_ANY;
    bindAddr.sin_port = 0;
    bind(udp, (sockaddr*)&bindAddr, sizeof(bindAddr));

    SOCKET mdns = INVALID_SOCKET;
    if (use_mdns) {
        mdns = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (mdns != INVALID_SOCKET) {
            BOOL reuse = TRUE;
            setsockopt(mdns, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
            sockaddr_in mbind{};
            mbind.sin_family = AF_INET;
            mbind.sin_addr.S_un.S_addr = INADDR_ANY;
            mbind.sin_port = 0;
            bind(mdns, (sockaddr*)&mbind, sizeof(mbind));
            DWORD ttl = 255;
            setsockopt(mdns, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof(ttl));
        }
    }

    auto send_burst = [&]() {
        for (const auto& ip : targets) {
            in_addr a{};
            if (inet_pton(AF_INET, ip.c_str(), &a) != 1) continue;
            for (uint16_t port = UDP_PORT_BASE; port < UDP_PORT_BASE + UDP_PORT_COUNT; ++port) {
                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_addr = a;
                dst.sin_port = htons(port);
                sendto(udp, (const char*)probe.data(), (int)probe.size(), 0, (sockaddr*)&dst, sizeof(dst));
            }
        }
        if (mdns != INVALID_SOCKET) {
            auto q = build_mdns_query();
            sockaddr_in mdst{};
            mdst.sin_family = AF_INET;
            mdst.sin_port = htons(MDNS_PORT);
            inet_pton(AF_INET, MDNS_MULTICAST_ADDR, &mdst.sin_addr);
            sendto(mdns, (const char*)q.data(), (int)q.size(), 0, (sockaddr*)&mdst, sizeof(mdst));
        }
    };

    send_burst();
    auto start = std::chrono::steady_clock::now();
    auto deadline = start + std::chrono::milliseconds(timeout_ms);
    auto second_at = start + std::chrono::milliseconds(std::min(700, timeout_ms / 2));
    bool sent_second = false;

    using DedupKey = std::tuple<std::string, std::string, uint16_t>;
    std::map<DedupKey, PeerEndpoint> found;

    uint8_t buf[4096];
    while (std::chrono::steady_clock::now() < deadline) {
        if (cancel && cancel->load()) break;
        if (!sent_second && std::chrono::steady_clock::now() >= second_at) {
            sent_second = true;
            send_burst();
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(udp, &rfds);
        if (mdns != INVALID_SOCKET) FD_SET(mdns, &rfds);
        timeval tv{ 0, 100000 }; // 100ms
        int sel = select(0, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        if (FD_ISSET(udp, &rfds)) {
            sockaddr_in from{};
            int fromLen = sizeof(from);
            int n = recvfrom(udp, (char*)buf, 513, 0, (sockaddr*)&from, &fromLen);
            if (n > 0) {
                uint16_t srcPort = ntohs(from.sin_port);
                if (srcPort >= UDP_PORT_BASE && srcPort < UDP_PORT_BASE + UDP_PORT_COUNT) {
                    char ipStr[INET_ADDRSTRLEN]{};
                    inet_ntop(AF_INET, &from.sin_addr, ipStr, sizeof(ipStr));
                    auto ep = decode_udp_response(buf, (size_t)n, ipStr, nonce);
                    if (ep && (!identity || ep->fingerprint != identity->fingerprint())) {
                        found[{ ep->fingerprint, ep->host, ep->port }] = std::move(*ep);
                    }
                }
            }
        }
        if (mdns != INVALID_SOCKET && FD_ISSET(mdns, &rfds)) {
            sockaddr_in from{};
            int fromLen = sizeof(from);
            int n = recvfrom(mdns, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
            if (n > 0) {
                char ipStr[INET_ADDRSTRLEN]{};
                inet_ntop(AF_INET, &from.sin_addr, ipStr, sizeof(ipStr));
                for (auto& ep : parse_mdns_response(buf, (size_t)n, ipStr)) {
                    if (!identity || ep.fingerprint != identity->fingerprint()) {
                        found.try_emplace({ ep.fingerprint, ep.host, ep.port }, std::move(ep));
                    }
                }
            }
        }
    }

    closesocket(udp);
    if (mdns != INVALID_SOCKET) closesocket(mdns);

    std::vector<PeerEndpoint> results;
    std::set<std::string> seen_fps;
    for (auto& [k, ep] : found) {
        if (cancel && cancel->load()) break;
        if (seen_fps.count(ep.fingerprint)) continue;
        if (verify_tls && identity) {
            std::string actual_fp;
            if (!probe_peer_tls(identity, ep.host, ep.port, ep.fingerprint, actual_fp, 1500)) {
                continue;
            }
        }
        if (identity) {
            ep.pairing_code = compute_verification_code(identity->fingerprint(), ep.fingerprint);
        }
        seen_fps.insert(ep.fingerprint);
        results.push_back(std::move(ep));
    }
    return results;
}

} // namespace mtqt
