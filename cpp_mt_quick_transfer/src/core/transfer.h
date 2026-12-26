#pragma once

#include "core/discovery.h"
#include "core/protocol.h"
#include "core/schannel_tls.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace mtqt {

struct SendResult {
    bool        ok = false;
    std::string error;
    std::string transfer_id;
    std::string peer_name;
    std::string peer_fingerprint;
    std::string peer_device_type;
    std::string verification_code;
    int32_t     entry_count = 0;
    int64_t     total_bytes = 0;
    double      elapsed_seconds = 0.0;
};

struct ReceiveResult {
    TransferOffer            offer;
    bool                     accepted = false;
    bool                     ok = false;
    std::string              error;
    std::vector<std::wstring> saved_top_paths;
    std::string              received_text;
    int64_t                  bytes_transferred = 0;
    int32_t                  skipped_count = 0;
    double                   elapsed_seconds = 0.0;
};

using WaitingCallback  = std::function<void(const std::string& verification_code, const std::string& peer_fp, const PeerEndpoint& ep)>;
using ProgressCallback = std::function<void(int64_t bytes_done, int64_t total_bytes, const std::string& current_item)>;
using StageCallback    = std::function<void(const std::string& stage_text)>;

// Collect Windows files & directories recursively into an MTQ5 manifest + summary (+ optional WIC thumbnail)
bool collect_manifest_entries(const std::vector<std::wstring>& paths,
                              std::vector<ManifestEntry>& out_entries,
                              FileSummary& out_summary,
                              std::string& out_title,
                              int64_t& out_total_bytes,
                              bool generate_thumbnail = true,
                              std::string* err = nullptr);

// Generate <= 128x128 PNG/JPEG thumbnail bytes via Windows Imaging Component (WIC)
std::vector<uint8_t> generate_wic_thumbnail(const std::wstring& file_path);

// MT Quick Transfer Sender (supports MTQ5 multi-file/folder 4-lane parallel & MTT2 GZIP text)
class QuickTransferSender {
public:
    QuickTransferSender(std::shared_ptr<TransferIdentity> identity,
                        std::string device_name = "",
                        std::string device_type = "unknown");

    SendResult send_files(const std::vector<PeerEndpoint>& endpoints,
                          const std::vector<std::wstring>& paths,
                          bool generate_thumbnail = true,
                          WaitingCallback on_waiting = nullptr,
                          ProgressCallback on_progress = nullptr,
                          StageCallback on_stage = nullptr,
                          std::atomic<bool>* cancel = nullptr);

    SendResult send_text(const std::vector<PeerEndpoint>& endpoints,
                         const std::string& utf8_text,
                         const std::string& syntax = "Text",
                         WaitingCallback on_waiting = nullptr,
                         ProgressCallback on_progress = nullptr,
                         StageCallback on_stage = nullptr,
                         std::atomic<bool>* cancel = nullptr);

private:
    std::unique_ptr<SchannelSocket> connect_peer(const std::vector<PeerEndpoint>& endpoints,
                                                 PeerEndpoint& out_chosen,
                                                 std::atomic<bool>* cancel,
                                                 std::string& out_err);

    bool serve_parallel_data(SchannelSocket& ctrl_sock,
                             DataStream& ctrl_stream,
                             const std::string& peer_fp,
                             uint16_t data_port,
                             const std::string& data_token,
                             std::vector<ManifestEntry>& entries,
                             int64_t total_bytes,
                             ProgressCallback on_progress,
                             std::atomic<bool>* cancel,
                             std::string& out_err);

    std::shared_ptr<TransferIdentity> identity_;
    std::string                       device_name_;
    std::string                       device_type_;
};

// MT Quick Transfer Receiver (supports MTQ5 4-lane parallel & MTT2 text + UDP/mDNS discovery)
class QuickTransferReceiver {
public:
    using OfferCallback    = std::function<bool(const TransferOffer&)>;
    using CompleteCallback = std::function<void(const ReceiveResult&)>;

    QuickTransferReceiver(std::shared_ptr<TransferIdentity> identity,
                          std::wstring save_dir,
                          std::string device_name = "",
                          std::string device_type = "unknown",
                          uint16_t port = 0,
                          bool enable_udp = true,
                          bool enable_mdns = true);
    ~QuickTransferReceiver();

    void set_on_offer(OfferCallback cb) { on_offer_ = std::move(cb); }
    void set_on_progress(ProgressCallback cb) { on_progress_ = std::move(cb); }
    void set_on_complete(CompleteCallback cb) { on_complete_ = std::move(cb); }

    void           set_save_dir(const std::wstring& dir);
    std::wstring   save_dir() const;
    void           set_conflict_policy(ConflictPolicy policy) { conflict_policy_.store(static_cast<int>(policy)); }
    ConflictPolicy conflict_policy() const { return static_cast<ConflictPolicy>(conflict_policy_.load()); }

    uint16_t    start(std::string* err = nullptr);
    void        stop();
    bool        is_running() const { return running_.load(); }
    uint16_t    listen_port() const { return listen_port_; }
    uint16_t    udp_port() const { return udp_port_; }
    std::string get_qr_payload() const;

private:
    void accept_loop();
    void handle_connection(SOCKET raw, std::string peer_ip, uint16_t peer_port);
    ReceiveResult handle_transfer(SchannelSocket& conn, DataStream& stream, bool is_text);
    bool receive_manifest_and_files(SchannelSocket& ctrl_conn, DataStream& ctrl_stream,
                                    const TransferOffer& offer, std::vector<ManifestEntry>& entries,
                                    std::string& out_err);
    bool receive_parallel_data(SchannelSocket& ctrl_conn, DataStream& ctrl_stream,
                               const TransferOffer& offer, std::vector<ManifestEntry>& entries,
                               std::string& out_err);

    std::shared_ptr<TransferIdentity>      identity_;
    mutable std::mutex                     save_dir_mtx_;
    std::wstring                           save_dir_;
    std::atomic<int>                       conflict_policy_{ static_cast<int>(ConflictPolicy::AutoRename) };
    std::string                            device_name_;
    std::string                            device_type_;
    uint16_t                               req_port_ = 0;
    bool                                   enable_udp_ = true;
    bool                                   enable_mdns_ = true;

    SOCKET                                 srv_sock_ = INVALID_SOCKET;
    uint16_t                               listen_port_ = 0;
    uint16_t                               udp_port_ = 0;
    std::unique_ptr<UdpDiscoveryResponder> udp_resp_;
    std::unique_ptr<MdnsDiscoveryResponder> mdns_resp_;
    std::atomic<bool>                      running_{ false };
    std::atomic<bool>                      stop_{ false };
    std::thread                            accept_thread_;

    std::mutex                             busy_mtx_;
    std::mutex                             active_conn_mtx_;
    std::condition_variable                active_conn_cv_;
    int                                    active_conns_ = 0;
    std::set<std::string>                  seen_ids_;
    std::mutex                             seen_mtx_;

    OfferCallback                          on_offer_;
    ProgressCallback                       on_progress_;
    CompleteCallback                       on_complete_;
};

} // namespace mtqt
