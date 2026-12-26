#pragma once

#include "core/protocol.h"
#include "core/schannel_tls.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace mtqt {

// TLSv1.2 mTLS liveness/identity probe (connect, handshake, verify fp, immediately close)
bool probe_peer_tls(const std::shared_ptr<TransferIdentity>& identity,
                    const std::string& host, uint16_t port,
                    const std::string& expected_fp,
                    std::string& out_actual_fp,
                    int timeout_ms = 1500);

// UDP Broadcast responder on 54871..54878 (MTQD v1 LE)
class UdpDiscoveryResponder {
public:
    UdpDiscoveryResponder(uint16_t tcp_port, std::string device_name, std::string fingerprint,
                          std::string device_type = "unknown");
    ~UdpDiscoveryResponder();

    uint16_t start();
    void     stop();
    uint16_t bound_port() const { return bound_port_; }

private:
    void loop();

    uint16_t          tcp_port_ = 0;
    std::string       device_name_;
    std::string       fingerprint_;
    std::string       device_type_;
    SOCKET            sock_ = INVALID_SOCKET;
    uint16_t          bound_port_ = 0;
    std::atomic<bool> stop_{ false };
    std::thread       thread_;
};

// Pure-Win32 mDNS responder (_mtquick._tcp.local. on 224.0.0.251:5353)
class MdnsDiscoveryResponder {
public:
    MdnsDiscoveryResponder(uint16_t tcp_port, std::string device_name, std::string fingerprint,
                           std::string device_type = "unknown");
    ~MdnsDiscoveryResponder();

    bool start();
    void stop();

private:
    void send_announce(uint32_t ttl);
    void loop();

    uint16_t          tcp_port_ = 0;
    std::string       device_name_;
    std::string       fingerprint_;
    std::string       device_type_;
    SOCKET            sock_ = INVALID_SOCKET;
    std::atomic<bool> stop_{ false };
    std::thread       thread_;
};

// Scan LAN for online MT Manager / Python / C++ Quick Transfer receivers
std::vector<PeerEndpoint> scan_lan_peers(
    const std::shared_ptr<TransferIdentity>& identity,
    int timeout_ms = 2000,
    const std::vector<std::string>& extra_targets = {},
    bool verify_tls = true,
    bool use_mdns = true,
    std::atomic<bool>* cancel = nullptr);

} // namespace mtqt
