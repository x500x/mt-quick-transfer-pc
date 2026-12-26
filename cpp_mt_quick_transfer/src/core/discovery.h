#pragma once

#include "core/protocol.h"
#include "core/schannel_tls.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace mtqt {

// TLSv1.2 mTLS liveness/identity probe (connect, handshake, verify fp, immediately close)
bool probe_peer_tls(const std::shared_ptr<TransferIdentity>& identity,
                    const std::string& host, uint16_t port,
                    const std::string& expected_fp,
                    std::string& out_actual_fp,
                    int timeout_ms = 1200);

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

// Pure-Win32 multi-NIC mDNS responder (_mtquick._tcp.local. on 224.0.0.251:5353)
class MdnsDiscoveryResponder {
public:
    MdnsDiscoveryResponder(uint16_t tcp_port, std::string device_name, std::string fingerprint,
                           std::string device_type = "unknown");
    ~MdnsDiscoveryResponder();

    bool start();
    void stop();
    void handle_query(const uint8_t* pkt, size_t len, const sockaddr_in& from);

private:
    void send_announce(uint32_t ttl, const sockaddr_in* unicast_to = nullptr,
                       uint16_t txid = 0, bool clear_cache_flush = false);
    void loop();

    uint16_t          tcp_port_ = 0;
    std::string       device_name_;
    std::string       fingerprint_;
    std::string       device_type_;
    std::string       instance_lower_;
    std::string       host_lower_;
    SOCKET            sock_ = INVALID_SOCKET;
    std::mutex        reply_mtx_;
    std::chrono::steady_clock::time_point last_mcast_reply_{};
    std::atomic<bool> stop_{ false };
    std::thread       thread_;
};

// Scan LAN for online MT Manager / Python / C++ Quick Transfer receivers
// Uses per-NIC bound UDP sockets (bypassing Clash/Mihomo TUN), ARP neighbor unicast,
// localhost loopback probe, and true port-5353 multicast mDNS.
std::vector<PeerEndpoint> scan_lan_peers(
    const std::shared_ptr<TransferIdentity>& identity,
    int timeout_ms = 1800,
    const std::vector<std::string>& extra_targets = {},
    bool verify_tls = true,
    bool use_mdns = true,
    std::atomic<bool>* cancel = nullptr);

// Continuous real-time peer monitor:
// - Passive 24/7 multicast mDNS listener (spots Android MT Manager announcements in <50ms)
// - Periodic lightweight per-NIC UDP + ARP + loopback probe (every 3.5s)
// - Instant on-demand burst for right-click dynamic takeover
class ContinuousPeerMonitor {
public:
    using UpdatedCallback = std::function<void(const std::vector<PeerEndpoint>&)>;

    explicit ContinuousPeerMonitor(std::shared_ptr<TransferIdentity> identity);
    ~ContinuousPeerMonitor();

    void set_on_updated(UpdatedCallback cb);
    void start();
    void stop();

    // Immediately trigger a fast discovery burst (non-blocking)
    void trigger_burst();

    // Switch between fast live-UI cadence (1.2s) and light background cadence (2.5s)
    void set_fast_mode(bool fast);

    // Instant snapshot of currently live peers
    std::vector<PeerEndpoint> get_peers() const;

    // Quickly verify all currently tracked peers via parallel TCP check (<= max_wait_ms, ~3ms for TCP RST)
    // and prune any offline peers immediately before returning.
    std::vector<PeerEndpoint> verify_and_get_fast(int max_wait_ms = 180);

    // Verify known peers + trigger an immediate probe if empty or stale (> stale_ms) and wait up to max_wait_ms
    std::vector<PeerEndpoint> refresh_and_get(int max_wait_ms = 450, int stale_ms = 1200);

    // Inject a QR-scanned or manually discovered peer into the live table
    void upsert_peer(const PeerEndpoint& ep, int ttl_seconds = 60);

private:
    struct TrackedPeer {
        PeerEndpoint                          ep;
        std::chrono::steady_clock::time_point last_seen;
        std::chrono::steady_clock::time_point expires_at;
    };

    void passive_mdns_loop();
    void active_probe_loop();
    void record_candidate(PeerEndpoint ep, bool verify_tls_if_new);
    void remove_by_prefix_or_fp(const std::string& fp_prefix);
    void verify_tracked_peers_parallel(int tcp_timeout_ms, const std::set<std::string>* skip_fps = nullptr);
    void prune_expired();
    void notify_if_changed(bool force = false);

    std::shared_ptr<TransferIdentity>     identity_;
    mutable std::mutex                    mtx_;
    std::map<std::string, TrackedPeer>    peers_; // keyed by fingerprint (or host:port)
    std::chrono::steady_clock::time_point last_burst_{};
    uint64_t                              burst_gen_ = 0;
    uint64_t                              done_gen_ = 0;
    std::atomic<bool>                     fast_mode_{ false };
    std::condition_variable               cv_;
    UpdatedCallback                       on_updated_;
    std::atomic<bool>                     stop_{ false };
    std::thread                           mdns_thread_;
    std::thread                           probe_thread_;
};

} // namespace mtqt
