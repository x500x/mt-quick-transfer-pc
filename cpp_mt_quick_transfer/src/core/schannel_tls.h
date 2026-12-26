#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <security.h>
#include <schannel.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mtqt {

class TransferIdentity {
public:
    TransferIdentity() = default;
    ~TransferIdentity();
    TransferIdentity(const TransferIdentity&) = delete;
    TransferIdentity& operator=(const TransferIdentity&) = delete;
    TransferIdentity(TransferIdentity&& other) noexcept;
    TransferIdentity& operator=(TransferIdentity&& other) noexcept;

    static std::shared_ptr<TransferIdentity> load_or_create(const std::wstring& pfx_path, std::string* err = nullptr);
    static std::shared_ptr<TransferIdentity> generate_ephemeral(std::string* err = nullptr);
    static std::wstring default_identity_path();

    const std::string& fingerprint() const { return fingerprint_; }
    PCCERT_CONTEXT     cert_context() const { return cert_; }
    bool               valid() const { return cert_ != nullptr && !fingerprint_.empty(); }

private:
    HCERTSTORE     store_ = nullptr;
    PCCERT_CONTEXT cert_ = nullptr;
    std::string    fingerprint_;
    std::wstring   ephemeral_key_name_;
};

class SchannelSocket {
public:
    SchannelSocket(SOCKET sock, std::shared_ptr<TransferIdentity> identity, bool server_side);
    ~SchannelSocket();
    SchannelSocket(const SchannelSocket&) = delete;
    SchannelSocket& operator=(const SchannelSocket&) = delete;

    void set_timeout_ms(int ms) { timeout_ms_ = ms; }
    int  timeout_ms() const { return timeout_ms_; }
    void set_cancel_flag(std::atomic<bool>* flag) { cancel_flag_ = flag; }

    bool handshake(int timeout_ms = 10000, std::string* err = nullptr);
    const std::string& peer_fingerprint() const { return peer_fp_; }

    std::string peer_ip() const;
    uint16_t    peer_port() const;
    std::string local_ip() const;
    uint16_t    local_port() const;

    // Returns >0 bytes read, 0 on clean EOF, -1 on timeout, -2 on error/cancel
    int  recv_some(uint8_t* dst, size_t max_len, int override_timeout_ms = -1, std::string* err = nullptr);
    bool send_all(const uint8_t* data, size_t len, int override_timeout_ms = -1, std::string* err = nullptr);

    // Non-blocking check for unexpected bytes or peer disconnect (matches Ll/ۘ۫ܰ;->᩹())
    // Returns true if idle; false if EOF or unexpected data (sets err)
    bool check_idle(int wait_ms, std::string* err = nullptr);

    void close();
    bool is_closed() const { return sock_ == INVALID_SOCKET; }

private:
    bool raw_recv_append(int wait_ms, bool& eof, bool& timed_out, std::string* err);
    bool raw_send_all(const uint8_t* data, size_t len, int wait_ms, std::string* err);
    bool verify_peer_cert(std::string* err);

    SOCKET                            sock_ = INVALID_SOCKET;
    std::shared_ptr<TransferIdentity> identity_;
    bool                              server_side_ = false;
    int                               timeout_ms_ = 10000;
    std::atomic<bool>*                cancel_flag_ = nullptr;

    CredHandle                        cred_{};
    bool                              has_cred_ = false;
    CtxtHandle                        ctx_{};
    bool                              has_ctx_ = false;
    SecPkgContext_StreamSizes         sizes_{};
    std::string                       peer_fp_;

    std::vector<uint8_t>              enc_buf_;   // encrypted bytes read from wire
    std::vector<uint8_t>              dec_buf_;   // decrypted plaintext bytes ready to consume
    size_t                            dec_pos_ = 0;
};

// Big-endian Java DataInputStream / DataOutputStream over SchannelSocket
class DataStream {
public:
    explicit DataStream(SchannelSocket& sock);

    // Return false on EOF/error/timeout (check was_eof() / was_timeout())
    bool read_exact(uint8_t* dst, size_t n, int override_timeout_ms = -1);
    int  read_some(uint8_t* dst, size_t max_len, int override_timeout_ms = -1);
    bool read_bool(bool& out, int override_timeout_ms = -1);
    bool read_ubyte(uint8_t& out, int override_timeout_ms = -1);
    bool read_int(int32_t& out, int override_timeout_ms = -1);
    bool read_long(int64_t& out, int override_timeout_ms = -1);
    bool read_utf(std::string& out, int override_timeout_ms = -1);

    bool write_raw(const uint8_t* data, size_t len);
    void write_bool(bool v);
    void write_byte(uint8_t v);
    void write_int(int32_t v);
    void write_long(int64_t v);
    bool write_utf(const std::string& utf8);
    bool flush(int override_timeout_ms = -1);

    bool check_idle(int wait_ms, std::string* err = nullptr);

    bool               was_eof() const { return eof_; }
    bool               was_timeout() const { return timed_out_; }
    const std::string& last_error() const { return last_err_; }
    SchannelSocket&    socket_ref() { return sock_; }

private:
    SchannelSocket&      sock_;
    std::vector<uint8_t> rbuf_;
    size_t               rpos_ = 0;
    std::vector<uint8_t> wbuf_;
    bool                 eof_ = false;
    bool                 timed_out_ = false;
    bool                 write_failed_ = false;
    std::string          last_err_;
};

// Helper to ensure WSAStartup is called once
void ensure_winsock_init();

// TCP connect with explicit timeout (ms)
SOCKET tcp_connect_timeout(const std::string& ip, uint16_t port, int timeout_ms, std::atomic<bool>* cancel = nullptr);

} // namespace mtqt
