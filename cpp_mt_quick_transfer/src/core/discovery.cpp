#include "core/discovery.h"
#include "core/ipc.h"

#include <bcrypt.h>
#include <mswsock.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <set>
#include <tuple>

namespace mtqt {

namespace {

void disable_udp_connreset(SOCKET s) {
    if (s == INVALID_SOCKET) return;
    BOOL new_behavior = FALSE;
    DWORD returned = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior),
             nullptr, 0, &returned, nullptr, nullptr);
}

void put_be16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back((uint8_t)((x >> 8) & 0xFF));
    v.push_back((uint8_t)(x & 0xFF));
}
void put_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)((x >> 24) & 0xFF));
    v.push_back((uint8_t)((x >> 16) & 0xFF));
    v.push_back((uint8_t)((x >> 8) & 0xFF));
    v.push_back((uint8_t)(x & 0xFF));
}
uint16_t get_be16(const uint8_t* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

std::vector<uint8_t> dns_encode_name(const std::string& name) {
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

bool dns_decode_name(const uint8_t* pkt, size_t len, size_t& off, std::string& out) {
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

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

// Build mDNS PTR query for _mtquick._tcp.local. (request_unicast=true sets QU bit 0x8001)
std::vector<uint8_t> build_mdns_query(bool request_unicast = false) {
    std::vector<uint8_t> pkt;
    put_be16(pkt, 0); put_be16(pkt, 0);
    put_be16(pkt, 1); put_be16(pkt, 0); put_be16(pkt, 0); put_be16(pkt, 0);
    auto qn = dns_encode_name(MDNS_SERVICE_TYPE);
    pkt.insert(pkt.end(), qn.begin(), qn.end());
    put_be16(pkt, 12); // PTR
    put_be16(pkt, request_unicast ? 0x8001 : 0x0001);
    return pkt;
}

std::vector<uint8_t> build_mdns_announce(uint16_t tcp_port, const std::string& name,
                                         const std::string& fp, const std::string& dtype,
                                         const std::vector<std::string>& ips, uint32_t ttl,
                                         uint16_t txid = 0, bool clear_cache_flush = false) {
    std::string inst = "MT-" + fp.substr(0, 20) + "." + MDNS_SERVICE_TYPE;
    std::string host = "mt-" + fp.substr(0, 12) + ".local.";
    uint16_t unique_class = clear_cache_flush ? 0x0001 : 0x8001;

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

    append_rr(MDNS_SERVICE_TYPE, 12, 0x0001, dns_encode_name(inst)); // PTR (shared record, never cache-flush)
    {
        std::vector<uint8_t> srv;
        put_be16(srv, 0); put_be16(srv, 0); put_be16(srv, tcp_port);
        auto hn = dns_encode_name(host);
        srv.insert(srv.end(), hn.begin(), hn.end());
        append_rr(inst, 33, unique_class, srv); // SRV
    }
    append_rr(inst, 16, unique_class, txt); // TXT
    for (const auto& ip : ips) {
        in_addr a{};
        if (inet_pton(AF_INET, ip.c_str(), &a) == 1) {
            std::vector<uint8_t> rdata(4);
            std::memcpy(rdata.data(), &a.S_un.S_addr, 4);
            append_rr(host, 1, unique_class, rdata); // A
        }
    }

    std::vector<uint8_t> pkt;
    put_be16(pkt, txid); put_be16(pkt, 0x8400);
    put_be16(pkt, 0); put_be16(pkt, (uint16_t)rrs.size());
    put_be16(pkt, 0); put_be16(pkt, 0);
    for (const auto& rr : rrs) pkt.insert(pkt.end(), rr.begin(), rr.end());
    return pkt;
}

// Process-wide registry so ContinuousPeerMonitor's port-5353 socket also forwards
// incoming mDNS queries to active MdnsDiscoveryResponders (eliminates Winsock port-5353 contention!)
std::mutex                            g_mdns_resp_mtx;
std::vector<MdnsDiscoveryResponder*>  g_mdns_responders;

void register_mdns_responder(MdnsDiscoveryResponder* r) {
    std::lock_guard<std::mutex> lk(g_mdns_resp_mtx);
    if (std::find(g_mdns_responders.begin(), g_mdns_responders.end(), r) == g_mdns_responders.end()) {
        g_mdns_responders.push_back(r);
    }
}

void unregister_mdns_responder(MdnsDiscoveryResponder* r) {
    std::lock_guard<std::mutex> lk(g_mdns_resp_mtx);
    g_mdns_responders.erase(std::remove(g_mdns_responders.begin(), g_mdns_responders.end(), r),
                            g_mdns_responders.end());
}

void dispatch_mdns_query_to_responders(const uint8_t* pkt, size_t len, const sockaddr_in& from) {
    std::lock_guard<std::mutex> lk(g_mdns_resp_mtx);
    for (auto* r : g_mdns_responders) {
        if (r) r->handle_query(pkt, len, from);
    }
}

std::vector<PeerEndpoint> parse_mdns_response(const uint8_t* pkt, size_t len, const std::string& src_ip,
                                              std::vector<std::string>* out_goodbye_prefixes = nullptr) {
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
        uint32_t ttl = ((uint32_t)pkt[off + 4] << 24) | ((uint32_t)pkt[off + 5] << 16) |
                       ((uint32_t)pkt[off + 6] << 8) | pkt[off + 7];
        uint16_t rdlen = get_be16(pkt + off + 8);
        off += 10;
        if (off + rdlen > len) break;
        size_t rstart = off;
        off += rdlen;

        std::string lname = to_lower_ascii(name);
        if (ttl == 0) {
            // mDNS Goodbye packet -> extract "mt-<fp[:20]>" prefix for instant offline eviction!
            if (out_goodbye_prefixes) {
                auto check_inst = [&](const std::string& inst_lower) {
                    if (inst_lower.rfind("mt-", 0) == 0 &&
                        inst_lower.size() > 3 + suffix.size() &&
                        inst_lower.compare(inst_lower.size() - suffix.size(), suffix.size(), suffix) == 0) {
                        std::string pref = inst_lower.substr(3, inst_lower.size() - 3 - suffix.size());
                        if (pref.size() >= 8) out_goodbye_prefixes->push_back(pref);
                    }
                };
                if (rtype == 33 || rtype == 16) {
                    check_inst(lname);
                } else if (rtype == 12 && lname == MDNS_SERVICE_TYPE) {
                    size_t toff = rstart;
                    std::string target;
                    if (dns_decode_name(pkt, len, toff, target)) {
                        check_inst(to_lower_ascii(target));
                    }
                }
            }
            continue;
        }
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
            if (is_allowed_lan_address(ipBuf)) {
                a_map[lname].push_back(ipBuf);
            }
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
        std::vector<std::string> ips;
        if (ipsIt != a_map.end() && !ipsIt->second.empty()) {
            ips = ipsIt->second;
        } else if (is_allowed_lan_address(src_ip)) {
            ips.push_back(src_ip);
        }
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

// Create a multicast mDNS socket bound to port 5353 and joined to 224.0.0.251 on all physical LAN NICs
SOCKET create_multicast_mdns_socket(const std::vector<LanInterface>& ifaces) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    disable_udp_connreset(s);

    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));

    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.S_un.S_addr = INADDR_ANY;
    sin.sin_port = htons(MDNS_PORT);
    if (bind(s, (sockaddr*)&sin, sizeof(sin)) != 0) {
        // Fallback to ephemeral port if 5353 cannot be shared
        sin.sin_port = 0;
        if (bind(s, (sockaddr*)&sin, sizeof(sin)) != 0) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }

    DWORD ttl = 255;
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof(ttl));
    BOOL loop = TRUE;
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, (const char*)&loop, sizeof(loop));

    bool joined_any = false;
    for (const auto& iface : ifaces) {
        if (iface.is_virtual) continue;
        ip_mreq mreq{};
        inet_pton(AF_INET, MDNS_MULTICAST_ADDR, &mreq.imr_multiaddr);
        if (inet_pton(AF_INET, iface.ip.c_str(), &mreq.imr_interface) == 1) {
            if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&mreq, sizeof(mreq)) == 0) {
                joined_any = true;
            }
        }
    }
    if (!joined_any) {
        ip_mreq mreq{};
        inet_pton(AF_INET, MDNS_MULTICAST_ADDR, &mreq.imr_multiaddr);
        mreq.imr_interface.S_un.S_addr = INADDR_ANY;
        setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&mreq, sizeof(mreq));
    }
    return s;
}

void send_mdns_on_interfaces(SOCKET s, const std::vector<uint8_t>& pkt, const std::vector<LanInterface>& ifaces) {
    if (s == INVALID_SOCKET || pkt.empty()) return;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(MDNS_PORT);
    inet_pton(AF_INET, MDNS_MULTICAST_ADDR, &dst.sin_addr);

    bool sent_any = false;
    for (const auto& iface : ifaces) {
        if (iface.is_virtual) continue;
        in_addr ifAddr{};
        if (inet_pton(AF_INET, iface.ip.c_str(), &ifAddr) == 1) {
            setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char*)&ifAddr, sizeof(ifAddr));
            sendto(s, (const char*)pkt.data(), (int)pkt.size(), 0, (sockaddr*)&dst, sizeof(dst));
            sent_any = true;
        }
    }
    if (!sent_any) {
        sendto(s, (const char*)pkt.data(), (int)pkt.size(), 0, (sockaddr*)&dst, sizeof(dst));
    }
}

struct NicUdpSocket {
    SOCKET                   sock = INVALID_SOCKET;
    LanInterface             iface;
    std::vector<std::string> targets;
};

void send_udp_probe_ports(SOCKET s, const std::vector<uint8_t>& probe, const std::string& ip) {
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr = a;
    for (uint16_t port = UDP_PORT_BASE; port < UDP_PORT_BASE + UDP_PORT_COUNT; ++port) {
        dst.sin_port = htons(port);
        sendto(s, (const char*)probe.data(), (int)probe.size(), 0, (sockaddr*)&dst, sizeof(dst));
    }
}

// Score IP preference: physical LAN subnet > other LAN > virtual adapter (WSL/VMware) > loopback
int ip_preference_rank(const std::string& ip, const std::vector<LanInterface>& ifaces) {
    if (ip == "127.0.0.1") return 3;
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return 2;
    uint32_t h = ntohl(a.S_un.S_addr);
    for (const auto& iface : ifaces) {
        in_addr ia{};
        if (inet_pton(AF_INET, iface.ip.c_str(), &ia) != 1) continue;
        uint32_t ih = ntohl(ia.S_un.S_addr);
        // Check exact IP or same /24 subnet
        if (h == ih || (h >> 8) == (ih >> 8)) {
            return iface.is_virtual ? 2 : 0;
        }
    }
    return 1;
}

} // namespace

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
        disable_udp_connreset(s);
        BOOL bcast = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));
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
        if (seen.size() >= 64) continue;
        Key k{ from.sin_addr.S_un.S_addr, ntohs(from.sin_port), *nonce };
        if (!seen.insert(k).second) continue;

        auto resp = encode_udp_response(*nonce, tcp_port_, device_name_, fingerprint_, "", device_type_);
        sendto(sock_, (const char*)resp.data(), (int)resp.size(), 0, (sockaddr*)&from, fromLen);
    }
}

// ---------------------------------------------------------------------------
// Multi-NIC mDNS Responder (_mtquick._tcp.local.)
// ---------------------------------------------------------------------------

MdnsDiscoveryResponder::MdnsDiscoveryResponder(uint16_t tcp_port, std::string device_name,
                                               std::string fingerprint, std::string device_type)
    : tcp_port_(tcp_port),
      device_name_(sanitize_device_name(device_name)),
      fingerprint_(std::move(fingerprint)),
      device_type_(normalize_device_type(device_type)) {
    instance_lower_ = to_lower_ascii("MT-" + fingerprint_.substr(0, 20) + "." + MDNS_SERVICE_TYPE);
    host_lower_ = to_lower_ascii("mt-" + fingerprint_.substr(0, 12) + ".local.");
}

MdnsDiscoveryResponder::~MdnsDiscoveryResponder() {
    stop();
}

bool MdnsDiscoveryResponder::start() {
    ensure_winsock_init();
    auto ifaces = get_lan_interfaces();
    SOCKET s = create_multicast_mdns_socket(ifaces);
    if (s == INVALID_SOCKET) return false;
    DWORD rto = 250;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rto, sizeof(rto));
    sock_ = s;
    stop_.store(false);
    last_mcast_reply_ = std::chrono::steady_clock::now() - std::chrono::seconds(2);
    register_mdns_responder(this);
    thread_ = std::thread(&MdnsDiscoveryResponder::loop, this);
    return true;
}

void MdnsDiscoveryResponder::send_announce(uint32_t ttl, const sockaddr_in* unicast_to,
                                           uint16_t txid, bool clear_cache_flush) {
    std::lock_guard<std::mutex> lk(reply_mtx_);
    if (sock_ == INVALID_SOCKET) return;
    auto ifaces = get_lan_interfaces();
    auto ips = get_preferred_lan_ipv4_addresses();
    if (ips.empty()) return;

    auto mcast_pkt = build_mdns_announce(tcp_port_, device_name_, fingerprint_, device_type_, ips, ttl, 0, false);
    send_mdns_on_interfaces(sock_, mcast_pkt, ifaces);

    if (unicast_to != nullptr && ttl > 0) {
        auto ucast_pkt = (txid == 0 && !clear_cache_flush)
            ? mcast_pkt
            : build_mdns_announce(tcp_port_, device_name_, fingerprint_, device_type_, ips, ttl, txid, clear_cache_flush);
        sendto(sock_, (const char*)ucast_pkt.data(), (int)ucast_pkt.size(), 0,
               (const sockaddr*)unicast_to, sizeof(sockaddr_in));
    }
}

void MdnsDiscoveryResponder::handle_query(const uint8_t* buf, size_t n, const sockaddr_in& from) {
    if (stop_.load() || n < 12) return;
    uint16_t txid = get_be16(buf);
    uint16_t flags = get_be16(buf + 2);
    if (flags & 0x8000u) return; // response, not a query

    uint16_t qd = get_be16(buf + 4);
    size_t off = 12;
    bool matched = false;
    bool qu_requested = false;
    std::string suffix = std::string(".") + MDNS_SERVICE_TYPE;

    for (uint16_t i = 0; i < qd; ++i) {
        std::string qn;
        if (!dns_decode_name(buf, n, off, qn) || off + 4 > n) break;
        uint16_t qclass = get_be16(buf + off + 2);
        off += 4;
        std::string lq = to_lower_ascii(qn);
        if (lq == MDNS_SERVICE_TYPE ||
            lq == "_services._dns-sd._udp.local." ||
            lq == instance_lower_ ||
            lq == host_lower_ ||
            (lq.size() > suffix.size() && lq.compare(lq.size() - suffix.size(), suffix.size(), suffix) == 0)) {
            matched = true;
            if ((qclass & 0x8000u) != 0) qu_requested = true;
        }
    }
    if (!matched) return;

    char ipStr[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &from.sin_addr, ipStr, sizeof(ipStr));
    if (!is_allowed_lan_address(ipStr)) return;

    bool legacy_port = (ntohs(from.sin_port) != MDNS_PORT);
    bool do_unicast = qu_requested || legacy_port || true; // Also unicast-reply to beat AP multicast filtering

    auto now = std::chrono::steady_clock::now();
    bool do_mcast = false;
    {
        std::lock_guard<std::mutex> lk(reply_mtx_);
        if (now - last_mcast_reply_ >= std::chrono::milliseconds(150)) {
            last_mcast_reply_ = now;
            do_mcast = true;
        }
    }

    if (do_mcast) {
        send_announce(120, do_unicast ? &from : nullptr, legacy_port ? txid : 0, legacy_port);
    } else if (do_unicast) {
        std::lock_guard<std::mutex> lk(reply_mtx_);
        if (sock_ == INVALID_SOCKET) return;
        auto ips = get_preferred_lan_ipv4_addresses();
        if (ips.empty()) return;
        auto pkt = build_mdns_announce(tcp_port_, device_name_, fingerprint_, device_type_,
                                       ips, 120, legacy_port ? txid : 0, legacy_port);
        sendto(sock_, (const char*)pkt.data(), (int)pkt.size(), 0,
               (const sockaddr*)&from, sizeof(sockaddr_in));
    }
}

void MdnsDiscoveryResponder::loop() {
    // RFC 6762 startup bursts (0ms, +350ms, +1100ms) + periodic 4s proactive re-announce
    auto start_t = std::chrono::steady_clock::now();
    send_announce(120);
    int startup_stage = 0; // 0 -> +350ms, 1 -> +1100ms, 2 -> every 4000ms
    auto next_announce = start_t + std::chrono::milliseconds(350);

    uint8_t buf[4096];
    while (!stop_.load()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= next_announce) {
            send_announce(120);
            if (startup_stage == 0) {
                startup_stage = 1;
                next_announce = now + std::chrono::milliseconds(750);
            } else {
                startup_stage = 2;
                next_announce = now + std::chrono::milliseconds(4000);
            }
        }
        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(sock_, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
        if (n >= 12) {
            handle_query(buf, (size_t)n, from);
        }
    }
}

void MdnsDiscoveryResponder::stop() {
    stop_.store(true);
    unregister_mdns_responder(this);
    {
        std::lock_guard<std::mutex> lk(reply_mtx_);
        if (sock_ != INVALID_SOCKET) {
            auto ifaces = get_lan_interfaces();
            auto ips = get_preferred_lan_ipv4_addresses();
            if (!ips.empty()) {
                auto pkt = build_mdns_announce(tcp_port_, device_name_, fingerprint_, device_type_, ips, 0, 0, false);
                send_mdns_on_interfaces(sock_, pkt, ifaces);
            }
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
    }
    if (thread_.joinable()) thread_.join();
}

// ---------------------------------------------------------------------------
// Unified Multi-NIC LAN Peer Scanner (Bypasses Clash/Mihomo TUN!)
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

    auto ifaces = get_lan_interfaces();
    std::vector<NicUdpSocket> udp_socks;

    // 1. Bind a dedicated UDP socket to EACH LAN interface so broadcasts & ARP unicasts
    //    bypass Clash/Mihomo TUN (198.18.0.1) and exit the actual Wi-Fi / Ethernet NIC!
    for (const auto& iface : ifaces) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) continue;
        disable_udp_connreset(s);
        BOOL bcast = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));
        sockaddr_in b{};
        b.sin_family = AF_INET;
        b.sin_port = 0;
        if (inet_pton(AF_INET, iface.ip.c_str(), &b.sin_addr) != 1 ||
            bind(s, (sockaddr*)&b, sizeof(b)) != 0) {
            closesocket(s);
            continue;
        }
        NicUdpSocket ns;
        ns.sock = s;
        ns.iface = iface;
        if (!iface.broadcast.empty()) ns.targets.push_back(iface.broadcast);
        ns.targets.push_back("255.255.255.255");
        // For real physical NICs (Wi-Fi / Ethernet), also send unicast to active ARP neighbors
        // (beats routers/APs that drop broadcast frames!)
        if (!iface.is_virtual) {
            auto neighbors = get_lan_arp_neighbors(iface.if_index);
            for (const auto& nb : neighbors) {
                if (nb != iface.ip) ns.targets.push_back(nb);
            }
        }
        udp_socks.push_back(std::move(ns));
    }

    // 2. Always include a dedicated 127.0.0.1 loopback socket so local Python/C++ receivers are found immediately!
    {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s != INVALID_SOCKET) {
            disable_udp_connreset(s);
            sockaddr_in b{};
            b.sin_family = AF_INET;
            b.sin_port = 0;
            inet_pton(AF_INET, "127.0.0.1", &b.sin_addr);
            if (bind(s, (sockaddr*)&b, sizeof(b)) == 0) {
                NicUdpSocket ns;
                ns.sock = s;
                ns.iface.ip = "127.0.0.1";
                ns.targets.push_back("127.0.0.1");
                udp_socks.push_back(std::move(ns));
            } else {
                closesocket(s);
            }
        }
    }

    // 3. Extra explicit targets on INADDR_ANY socket
    if (!extra_targets.empty()) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s != INVALID_SOCKET) {
            disable_udp_connreset(s);
            BOOL bcast = TRUE;
            setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));
            sockaddr_in b{};
            b.sin_family = AF_INET;
            b.sin_addr.S_un.S_addr = INADDR_ANY;
            b.sin_port = 0;
            if (bind(s, (sockaddr*)&b, sizeof(b)) == 0) {
                NicUdpSocket ns;
                ns.sock = s;
                ns.targets = extra_targets;
                udp_socks.push_back(std::move(ns));
            } else {
                closesocket(s);
            }
        }
    }

    SOCKET mdns = use_mdns ? create_multicast_mdns_socket(ifaces) : INVALID_SOCKET;

    auto send_burst = [&]() {
        for (const auto& ns : udp_socks) {
            for (const auto& dst_ip : ns.targets) {
                send_udp_probe_ports(ns.sock, probe, dst_ip);
            }
        }
        if (mdns != INVALID_SOCKET) {
            send_mdns_on_interfaces(mdns, build_mdns_query(false), ifaces);
            send_mdns_on_interfaces(mdns, build_mdns_query(true), ifaces);
        }
    };

    send_burst();
    auto start = std::chrono::steady_clock::now();
    auto deadline = start + std::chrono::milliseconds(timeout_ms);
    auto second_at = start + std::chrono::milliseconds(std::min(500, timeout_ms / 2));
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
        for (const auto& ns : udp_socks) FD_SET(ns.sock, &rfds);
        if (mdns != INVALID_SOCKET) FD_SET(mdns, &rfds);
        timeval tv{ 0, 50000 }; // 50ms
        int sel = select(0, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        for (const auto& ns : udp_socks) {
            if (!FD_ISSET(ns.sock, &rfds)) continue;
            sockaddr_in from{};
            int fromLen = sizeof(from);
            int n = recvfrom(ns.sock, (char*)buf, 513, 0, (sockaddr*)&from, &fromLen);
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

    for (auto& ns : udp_socks) closesocket(ns.sock);
    if (mdns != INVALID_SOCKET) closesocket(mdns);

    // Prefer physical LAN IP > other LAN > virtual WSL/VMware IP > loopback 127.0.0.1
    std::vector<PeerEndpoint> ordered;
    ordered.reserve(found.size());
    for (auto& [k, ep] : found) ordered.push_back(std::move(ep));
    std::sort(ordered.begin(), ordered.end(), [&](const PeerEndpoint& a, const PeerEndpoint& b) {
        int ra = ip_preference_rank(a.host, ifaces);
        int rb = ip_preference_rank(b.host, ifaces);
        if (ra != rb) return ra < rb;
        return a.source == "udp" && b.source != "udp";
    });

    std::vector<PeerEndpoint> results;
    std::set<std::string> seen_fps;
    for (auto& ep : ordered) {
        if (cancel && cancel->load()) break;
        if (seen_fps.count(ep.fingerprint)) continue;
        if (verify_tls && identity) {
            std::string actual_fp;
            if (!probe_peer_tls(identity, ep.host, ep.port, ep.fingerprint, actual_fp, 1000)) {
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

// ---------------------------------------------------------------------------
// ContinuousPeerMonitor (24/7 Passive mDNS + Fast Per-NIC UDP/ARP Heartbeat)
// ---------------------------------------------------------------------------

ContinuousPeerMonitor::ContinuousPeerMonitor(std::shared_ptr<TransferIdentity> identity)
    : identity_(std::move(identity)) {}

ContinuousPeerMonitor::~ContinuousPeerMonitor() {
    stop();
}

void ContinuousPeerMonitor::set_on_updated(UpdatedCallback cb) {
    std::lock_guard<std::mutex> lk(mtx_);
    on_updated_ = std::move(cb);
}

void ContinuousPeerMonitor::start() {
    if (!stop_.exchange(false) && probe_thread_.joinable()) return;
    stop_ = false;
    mdns_thread_ = std::thread(&ContinuousPeerMonitor::passive_mdns_loop, this);
    probe_thread_ = std::thread(&ContinuousPeerMonitor::active_probe_loop, this);
    trigger_burst();
}

void ContinuousPeerMonitor::stop() {
    if (stop_.exchange(true)) return;
    cv_.notify_all();
    if (probe_thread_.joinable()) probe_thread_.join();
    if (mdns_thread_.joinable()) mdns_thread_.join();
}

void ContinuousPeerMonitor::trigger_burst() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ++burst_gen_;
    }
    cv_.notify_all();
}

void ContinuousPeerMonitor::set_fast_mode(bool fast) {
    bool prev = fast_mode_.exchange(fast);
    if (fast && !prev) {
        trigger_burst();
    } else if (fast != prev) {
        cv_.notify_all();
    }
}

std::vector<PeerEndpoint> ContinuousPeerMonitor::get_peers() const {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<PeerEndpoint> out;
    auto now = std::chrono::steady_clock::now();
    for (const auto& [k, tp] : peers_) {
        if (tp.expires_at > now) out.push_back(tp.ep);
    }
    return out;
}

void ContinuousPeerMonitor::remove_by_prefix_or_fp(const std::string& fp_prefix) {
    if (fp_prefix.empty()) return;
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto it = peers_.begin(); it != peers_.end(); ) {
            const std::string& fp = it->second.ep.fingerprint;
            if (!fp.empty() && fp.rfind(fp_prefix, 0) == 0) {
                it = peers_.erase(it);
                removed = true;
            } else {
                ++it;
            }
        }
    }
    if (removed) notify_if_changed(true);
}

// Fast parallel TCP liveness verification for tracked peers:
// - Closed app on LAN responds with TCP RST in ~1-3ms -> removed INSTANTLY!
// - Disconnected/sleeping device times out in tcp_timeout_ms -> removed immediately!
void ContinuousPeerMonitor::verify_tracked_peers_parallel(int tcp_timeout_ms, const std::set<std::string>* skip_fps) {
    std::vector<std::pair<std::string, PeerEndpoint>> snapshot;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& [k, tp] : peers_) {
            if (skip_fps && !tp.ep.fingerprint.empty() && skip_fps->count(tp.ep.fingerprint)) {
                continue;
            }
            snapshot.emplace_back(k, tp.ep);
        }
    }
    if (snapshot.empty()) return;

    std::vector<uint8_t> alive(snapshot.size(), 0);
    std::vector<std::thread> workers;
    workers.reserve(snapshot.size());
    for (size_t i = 0; i < snapshot.size(); ++i) {
        workers.emplace_back([&, i]() {
            const auto& ep = snapshot[i].second;
            SOCKET raw = tcp_connect_timeout(ep.host, ep.port, tcp_timeout_ms, &stop_);
            if (raw != INVALID_SOCKET) {
                closesocket(raw);
                alive[i] = 1;
            }
        });
    }
    for (auto& w : workers) {
        if (w.joinable()) w.join();
    }

    auto now = std::chrono::steady_clock::now();
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (size_t i = 0; i < snapshot.size(); ++i) {
            auto it = peers_.find(snapshot[i].first);
            if (it == peers_.end()) continue;
            // Only remove if host:port still matches what we probed
            if (it->second.ep.host != snapshot[i].second.host ||
                it->second.ep.port != snapshot[i].second.port) {
                continue;
            }
            if (!alive[i]) {
                peers_.erase(it);
                removed = true;
            } else {
                it->second.expires_at = std::max(it->second.expires_at, now + std::chrono::seconds(6));
            }
        }
    }
    if (removed) notify_if_changed(true);
}

std::vector<PeerEndpoint> ContinuousPeerMonitor::verify_and_get_fast(int max_wait_ms) {
    // Immediately verify all tracked peers in parallel (~2ms for LAN alive or TCP RST!)
    verify_tracked_peers_parallel(max_wait_ms, nullptr);
    prune_expired();
    return get_peers();
}

std::vector<PeerEndpoint> ContinuousPeerMonitor::refresh_and_get(int max_wait_ms, int stale_ms) {
    // 1. Immediately verify already-known peers so offline/closed ones disappear in milliseconds!
    verify_tracked_peers_parallel(std::min(220, max_wait_ms), nullptr);

    uint64_t wait_target = 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto now = std::chrono::steady_clock::now();
        bool has_live = false;
        for (const auto& [k, tp] : peers_) {
            if (tp.expires_at > now) { has_live = true; break; }
        }
        auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_burst_).count();
        if (has_live && age_ms < stale_ms) {
            if (age_ms > stale_ms / 2) {
                ++burst_gen_;
                cv_.notify_all();
            }
            std::vector<PeerEndpoint> out;
            for (const auto& [k, tp] : peers_) {
                if (tp.expires_at > now) out.push_back(tp.ep);
            }
            return out;
        }
        wait_target = ++burst_gen_;
    }
    cv_.notify_all();

    std::unique_lock<std::mutex> lk(mtx_);
    cv_.wait_for(lk, std::chrono::milliseconds(max_wait_ms), [&]() {
        return stop_.load() || done_gen_ >= wait_target;
    });
    auto now = std::chrono::steady_clock::now();
    std::vector<PeerEndpoint> out;
    for (const auto& [k, tp] : peers_) {
        if (tp.expires_at > now) out.push_back(tp.ep);
    }
    return out;
}

void ContinuousPeerMonitor::upsert_peer(const PeerEndpoint& ep, int ttl_seconds) {
    PeerEndpoint copy = ep;
    if (identity_ && !copy.fingerprint.empty() && copy.pairing_code.empty()) {
        copy.pairing_code = compute_verification_code(identity_->fingerprint(), copy.fingerprint);
    }
    std::string key = !copy.fingerprint.empty()
                          ? copy.fingerprint
                          : (copy.host + ":" + std::to_string(copy.port));
    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(mtx_);
        peers_[key] = { copy, now, now + std::chrono::seconds(ttl_seconds) };
    }
    notify_if_changed(true);
}

void ContinuousPeerMonitor::record_candidate(PeerEndpoint ep, bool verify_tls_if_new) {
    if (identity_ && !ep.fingerprint.empty() && ep.fingerprint == identity_->fingerprint()) return;
    std::string key = !ep.fingerprint.empty()
                          ? ep.fingerprint
                          : (ep.host + ":" + std::to_string(ep.port));

    bool already_verified = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = peers_.find(key);
        if (it != peers_.end() && it->second.ep.host == ep.host && it->second.ep.port == ep.port) {
            already_verified = true;
        }
    }

    if (verify_tls_if_new && !already_verified && identity_) {
        std::string actual_fp;
        if (!probe_peer_tls(identity_, ep.host, ep.port, ep.fingerprint, actual_fp, 900)) {
            return;
        }
        if (ep.fingerprint.empty()) ep.fingerprint = actual_fp;
    }

    if (identity_ && !ep.fingerprint.empty()) {
        ep.pairing_code = compute_verification_code(identity_->fingerprint(), ep.fingerprint);
    }

    auto now = std::chrono::steady_clock::now();
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = peers_.find(key);
        if (it == peers_.end()) {
            peers_[key] = { ep, now, now + std::chrono::seconds(6) };
            changed = true;
        } else {
            // Keep higher-priority physical LAN IP over virtual/loopback IPs if seen recently
            auto cur_ifaces = get_lan_interfaces();
            int old_rank = ip_preference_rank(it->second.ep.host, cur_ifaces);
            int new_rank = ip_preference_rank(ep.host, cur_ifaces);
            if (new_rank > old_rank && (now - it->second.last_seen) < std::chrono::seconds(5)) {
                it->second.expires_at = now + std::chrono::seconds(6);
            } else {
                if (it->second.ep.name != ep.name || it->second.ep.host != ep.host ||
                    it->second.ep.port != ep.port) {
                    changed = true;
                }
                it->second.ep = ep;
                it->second.last_seen = now;
                it->second.expires_at = now + std::chrono::seconds(6);
            }
        }
    }
    if (changed) notify_if_changed(true);
}

void ContinuousPeerMonitor::prune_expired() {
    auto now = std::chrono::steady_clock::now();
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto it = peers_.begin(); it != peers_.end(); ) {
            if (it->second.expires_at <= now) {
                it = peers_.erase(it);
                removed = true;
            } else {
                ++it;
            }
        }
    }
    if (removed) notify_if_changed(true);
}

void ContinuousPeerMonitor::notify_if_changed(bool force) {
    if (!force) return;
    std::vector<PeerEndpoint> snap;
    UpdatedCallback cb;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto now = std::chrono::steady_clock::now();
        for (const auto& [k, tp] : peers_) {
            if (tp.expires_at > now) snap.push_back(tp.ep);
        }
        cb = on_updated_;
    }
    save_peers_cache(snap);
    if (cb) cb(snap);
}

void ContinuousPeerMonitor::passive_mdns_loop() {
    ensure_winsock_init();
    auto ifaces = get_lan_interfaces();
    SOCKET s = create_multicast_mdns_socket(ifaces);
    if (s == INVALID_SOCKET) return;
    DWORD rto = 300;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rto, sizeof(rto));

    uint8_t buf[4096];
    while (!stop_.load()) {
        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(s, (char*)buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
        if (n < 12) continue;
        uint16_t flags = get_be16(buf + 2);
        if ((flags & 0x8000u) == 0) {
            // Forward incoming mDNS queries to our active receiver responders so Winsock port-5353 sharing never starves them
            dispatch_mdns_query_to_responders(buf, (size_t)n, from);
            continue;
        }
        char ipStr[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &from.sin_addr, ipStr, sizeof(ipStr));
        std::vector<std::string> goodbyes;
        auto found = parse_mdns_response(buf, (size_t)n, ipStr, &goodbyes);
        // Handle mDNS Goodbye (TTL=0) FIRST -> instant offline removal (<10ms)!
        for (const auto& pref : goodbyes) {
            remove_by_prefix_or_fp(pref);
        }
        for (auto& ep : found) {
            record_candidate(std::move(ep), true);
        }
    }
    closesocket(s);
}

void ContinuousPeerMonitor::active_probe_loop() {
    while (!stop_.load()) {
        uint64_t cur_gen = 0;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            int interval_ms = fast_mode_.load() ? 1100 : 2400;
            cv_.wait_for(lk, std::chrono::milliseconds(interval_ms), [&]() {
                return stop_.load() || burst_gen_ > done_gen_;
            });
            if (stop_.load()) break;
            cur_gen = std::max(burst_gen_, done_gen_ + 1);
        }

        // Fast 380ms per-NIC UDP + ARP + loopback + mDNS burst
        auto found = scan_lan_peers(identity_, 380, {}, true, true, &stop_);
        if (stop_.load()) break;

        std::set<std::string> replied_fps;
        for (auto& ep : found) {
            if (!ep.fingerprint.empty()) replied_fps.insert(ep.fingerprint);
            record_candidate(std::move(ep), false); // already TLS-verified by scan_lan_peers
        }

        // IMMEDIATELY verify any previously tracked peer that did NOT reply to this burst!
        // Closed receiver -> TCP RST in ~2ms -> evicted on the spot (zero ghost device lag!)
        verify_tracked_peers_parallel(450, &replied_fps);
        prune_expired();

        {
            std::lock_guard<std::mutex> lk(mtx_);
            last_burst_ = std::chrono::steady_clock::now();
            done_gen_ = std::max(done_gen_, cur_gen);
        }
        cv_.notify_all();
    }
}

// Score IP preference: physical LAN subnet > other LAN > virtual adapter (WSL/VMware) > loopback
int ip_preference_rank(const std::string& ip, const std::vector<LanInterface>& ifaces) {
    if (ip == "127.0.0.1") return 3;
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return 2;
    uint32_t h = ntohl(a.S_un.S_addr);
    for (const auto& iface : ifaces) {
        in_addr ia{};
        if (inet_pton(AF_INET, iface.ip.c_str(), &ia) != 1) continue;
        uint32_t ih = ntohl(ia.S_un.S_addr);
        // Check exact IP or same /24 subnet
        if (h == ih || (h >> 8) == (ih >> 8)) {
            return iface.is_virtual ? 2 : 0;
        }
    }
    return 1;
}

} // namespace mtqt
