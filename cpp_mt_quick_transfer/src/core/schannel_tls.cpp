#include "core/schannel_tls.h"
#include "core/protocol.h"

#include <ncrypt.h>
#include <bcrypt.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>

namespace mtqt {

void ensure_winsock_init() {
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}

// ---------------------------------------------------------------------------
// TransferIdentity (RSA-2048 self-signed X.509 + PFX persistence)
// ---------------------------------------------------------------------------

TransferIdentity::~TransferIdentity() {
    if (cert_) {
        CertFreeCertificateContext(cert_);
        cert_ = nullptr;
    }
    if (store_) {
        CertCloseStore(store_, 0);
        store_ = nullptr;
    }
    if (!ephemeral_key_name_.empty()) {
        NCRYPT_PROV_HANDLE hProv = 0;
        if (NCryptOpenStorageProvider(&hProv, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS) {
            NCRYPT_KEY_HANDLE hKey = 0;
            if (NCryptOpenKey(hProv, &hKey, ephemeral_key_name_.c_str(), 0, 0) == ERROR_SUCCESS) {
                NCryptDeleteKey(hKey, 0);
            }
            NCryptFreeObject(hProv);
        }
        ephemeral_key_name_.clear();
    }
}

TransferIdentity::TransferIdentity(TransferIdentity&& other) noexcept
    : store_(other.store_), cert_(other.cert_),
      fingerprint_(std::move(other.fingerprint_)),
      ephemeral_key_name_(std::move(other.ephemeral_key_name_)) {
    other.store_ = nullptr;
    other.cert_ = nullptr;
}

TransferIdentity& TransferIdentity::operator=(TransferIdentity&& other) noexcept {
    if (this != &other) {
        if (cert_) { CertFreeCertificateContext(cert_); cert_ = nullptr; }
        if (store_) { CertCloseStore(store_, 0); store_ = nullptr; }
        store_ = other.store_;
        cert_ = other.cert_;
        fingerprint_ = std::move(other.fingerprint_);
        ephemeral_key_name_ = std::move(other.ephemeral_key_name_);
        other.store_ = nullptr;
        other.cert_ = nullptr;
    }
    return *this;
}

std::wstring TransferIdentity::default_identity_path() {
    PWSTR appData = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::wstring(appData) + L"\\MTQuickTransfer";
        CoTaskMemFree(appData);
    } else {
        dir = L".";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\quick-transfer.cer";
}

// Create an RSA-2048 self-signed X.509 certificate backed by a CNG KSP key container
// (CNG KSP container is required so Windows lsass.exe/Schannel can sign TLSv1.2 mTLS handshakes).
static bool create_cng_self_signed(const std::wstring& key_name,
                                   HCERTSTORE& out_store,
                                   PCCERT_CONTEXT& out_cert,
                                   std::string* err) {
    NCRYPT_PROV_HANDLE hProv = 0;
    NCRYPT_KEY_HANDLE hKey = 0;
    SECURITY_STATUS st = NCryptOpenStorageProvider(&hProv, MS_KEY_STORAGE_PROVIDER, 0);
    if (st != ERROR_SUCCESS) {
        if (err) *err = "NCryptOpenStorageProvider failed";
        return false;
    }

    st = NCryptCreatePersistedKey(hProv, &hKey, BCRYPT_RSA_ALGORITHM, key_name.c_str(), 0, NCRYPT_OVERWRITE_KEY_FLAG);
    if (st != ERROR_SUCCESS) {
        NCryptFreeObject(hProv);
        if (err) *err = "NCryptCreatePersistedKey failed";
        return false;
    }

    DWORD keyLen = 2048;
    NCryptSetProperty(hKey, NCRYPT_LENGTH_PROPERTY, (PBYTE)&keyLen, sizeof(keyLen), 0);
    DWORD exportPol = NCRYPT_ALLOW_EXPORT_FLAG | NCRYPT_ALLOW_PLAINTEXT_EXPORT_FLAG;
    NCryptSetProperty(hKey, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&exportPol, sizeof(exportPol), 0);
    st = NCryptFinalizeKey(hKey, 0);
    if (st != ERROR_SUCCESS) {
        NCryptDeleteKey(hKey, 0);
        NCryptFreeObject(hProv);
        if (err) *err = "NCryptFinalizeKey failed";
        return false;
    }

    BYTE subjectBuf[256] = {};
    DWORD subjectLen = sizeof(subjectBuf);
    if (!CertStrToNameW(X509_ASN_ENCODING, L"CN=MT Quick Transfer", CERT_X500_NAME_STR, nullptr,
                        subjectBuf, &subjectLen, nullptr)) {
        NCryptDeleteKey(hKey, 0);
        NCryptFreeObject(hProv);
        if (err) *err = "CertStrToNameW failed";
        return false;
    }

    CERT_NAME_BLOB subjectBlob{ subjectLen, subjectBuf };
    CRYPT_ALGORITHM_IDENTIFIER sigAlg{};
    sigAlg.pszObjId = (LPSTR)szOID_RSA_SHA256RSA;

    SYSTEMTIME stFrom{}, stTo{};
    stFrom.wYear = 1970; stFrom.wMonth = 1; stFrom.wDay = 1;
    stTo.wYear = 2099; stTo.wMonth = 12; stTo.wDay = 31;

    CRYPT_KEY_PROV_INFO kpi{};
    kpi.pwszContainerName = (LPWSTR)key_name.c_str();
    kpi.pwszProvName = (LPWSTR)MS_KEY_STORAGE_PROVIDER;
    kpi.dwProvType = 0;
    kpi.dwKeySpec = 0;

    PCCERT_CONTEXT cert = CertCreateSelfSignCertificate(hKey, &subjectBlob, 0, &kpi, &sigAlg, &stFrom, &stTo, nullptr);
    NCryptFreeObject(hKey);
    NCryptFreeObject(hProv);
    if (!cert) {
        if (err) *err = "CertCreateSelfSignCertificate failed";
        return false;
    }

    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    PCCERT_CONTEXT storeCert = nullptr;
    if (!store || !CertAddCertificateContextToStore(store, cert, CERT_STORE_ADD_ALWAYS, &storeCert)) {
        CertFreeCertificateContext(cert);
        if (store) CertCloseStore(store, 0);
        if (err) *err = "CertAddCertificateContextToStore failed";
        return false;
    }
    CertFreeCertificateContext(cert);
    out_store = store;
    out_cert = storeCert;
    return true;
}

static bool load_cng_persisted(const std::wstring& cert_path,
                               const std::wstring& key_name,
                               HCERTSTORE& out_store,
                               PCCERT_CONTEXT& out_cert) {
    std::ifstream fin(cert_path, std::ios::binary | std::ios::ate);
    if (!fin.is_open()) return false;
    auto sz = fin.tellg();
    if (sz <= 0 || sz > 65536) return false;
    std::vector<uint8_t> der((size_t)sz);
    fin.seekg(0);
    if (!fin.read((char*)der.data(), sz)) return false;

    NCRYPT_PROV_HANDLE hProv = 0;
    NCRYPT_KEY_HANDLE hKey = 0;
    if (NCryptOpenStorageProvider(&hProv, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return false;
    SECURITY_STATUS st = NCryptOpenKey(hProv, &hKey, key_name.c_str(), 0, 0);
    if (st == ERROR_SUCCESS) NCryptFreeObject(hKey);
    NCryptFreeObject(hProv);
    if (st != ERROR_SUCCESS) return false;

    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    if (!store) return false;
    PCCERT_CONTEXT cert = nullptr;
    if (!CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, der.data(), (DWORD)der.size(),
                                          CERT_STORE_ADD_ALWAYS, &cert)) {
        CertCloseStore(store, 0);
        return false;
    }

    CRYPT_KEY_PROV_INFO kpi{};
    kpi.pwszContainerName = (LPWSTR)key_name.c_str();
    kpi.pwszProvName = (LPWSTR)MS_KEY_STORAGE_PROVIDER;
    kpi.dwProvType = 0;
    kpi.dwKeySpec = 0;
    if (!CertSetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, 0, &kpi)) {
        CertFreeCertificateContext(cert);
        CertCloseStore(store, 0);
        return false;
    }
    out_store = store;
    out_cert = cert;
    return true;
}

std::shared_ptr<TransferIdentity> TransferIdentity::generate_ephemeral(std::string* err) {
    auto id = std::make_shared<TransferIdentity>();
    std::wstring key_name = L"MTQT_Eph_" + utf8_to_wide(generate_uuid_v4());
    if (!create_cng_self_signed(key_name, id->store_, id->cert_, err)) {
        return nullptr;
    }
    id->ephemeral_key_name_ = std::move(key_name);
    id->fingerprint_ = sha256_hex(id->cert_->pbCertEncoded, id->cert_->cbCertEncoded);
    return id;
}

std::shared_ptr<TransferIdentity> TransferIdentity::load_or_create(const std::wstring& cert_path, std::string* err) {
    const std::wstring kFixedKeyName = L"MTQuickTransfer_Identity_v1";

    {
        auto id = std::make_shared<TransferIdentity>();
        if (load_cng_persisted(cert_path, kFixedKeyName, id->store_, id->cert_)) {
            id->fingerprint_ = sha256_hex(id->cert_->pbCertEncoded, id->cert_->cbCertEncoded);
            return id;
        }
    }

    auto id = std::make_shared<TransferIdentity>();
    if (!create_cng_self_signed(kFixedKeyName, id->store_, id->cert_, err)) {
        return nullptr;
    }
    id->fingerprint_ = sha256_hex(id->cert_->pbCertEncoded, id->cert_->cbCertEncoded);

    size_t slash = cert_path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        std::wstring parent = cert_path.substr(0, slash);
        SHCreateDirectoryExW(nullptr, parent.c_str(), nullptr);
    }
    std::wstring tmpPath = cert_path + L".tmp";
    {
        std::ofstream fout(tmpPath, std::ios::binary | std::ios::trunc);
        if (fout.is_open()) {
            fout.write((const char*)id->cert_->pbCertEncoded, (std::streamsize)id->cert_->cbCertEncoded);
            fout.close();
            MoveFileExW(tmpPath.c_str(), cert_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    return id;
}

// ---------------------------------------------------------------------------
// TCP Connect with timeout
// ---------------------------------------------------------------------------

SOCKET tcp_connect_timeout(const std::string& ip, uint16_t port, int timeout_ms, std::atomic<bool>* cancel) {
    ensure_winsock_init();
    sockaddr_storage ss{};
    int sslen = 0;
    int family = AF_INET;
    in_addr v4{};
    if (inet_pton(AF_INET, ip.c_str(), &v4) == 1) {
        auto* sin = (sockaddr_in*)&ss;
        sin->sin_family = AF_INET;
        sin->sin_port = htons(port);
        sin->sin_addr = v4;
        sslen = sizeof(sockaddr_in);
    } else {
        in6_addr v6{};
        if (inet_pton(AF_INET6, ip.c_str(), &v6) != 1) return INVALID_SOCKET;
        family = AF_INET6;
        auto* sin6 = (sockaddr_in6*)&ss;
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons(port);
        sin6->sin6_addr = v6;
        sslen = sizeof(sockaddr_in6);
    }

    SOCKET s = socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    int r = connect(s, (const sockaddr*)&ss, sslen);
    if (r == SOCKET_ERROR) {
        int werr = WSAGetLastError();
        if (werr != WSAEWOULDBLOCK && werr != WSAEINPROGRESS) {
            closesocket(s);
            return INVALID_SOCKET;
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        bool connected = false;
        while (true) {
            if (cancel && cancel->load()) {
                closesocket(s);
                return INVALID_SOCKET;
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            long slice_ms = (long)std::min<long long>(rem_ms, 100);
            fd_set wfds, efds;
            FD_ZERO(&wfds); FD_ZERO(&efds);
            FD_SET(s, &wfds); FD_SET(s, &efds);
            timeval tv{ slice_ms / 1000, (slice_ms % 1000) * 1000 };
            int sel = select(0, nullptr, &wfds, &efds, &tv);
            if (sel > 0) {
                int so_err = 0;
                int optlen = sizeof(so_err);
                getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&so_err, &optlen);
                connected = (so_err == 0 && FD_ISSET(s, &wfds));
                break;
            }
            if (sel < 0) break;
        }
        if (!connected) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }

    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    return s;
}

// ---------------------------------------------------------------------------
// SchannelSocket (TLSv1.2 mTLS)
// ---------------------------------------------------------------------------

SchannelSocket::SchannelSocket(SOCKET sock, std::shared_ptr<TransferIdentity> identity, bool server_side)
    : sock_(sock), identity_(std::move(identity)), server_side_(server_side) {
    if (sock_ != INVALID_SOCKET) {
        BOOL nodelay = TRUE;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    }
}

SchannelSocket::~SchannelSocket() {
    close();
}

void SchannelSocket::close() {
    if (has_ctx_) {
        // Best-effort TLS close_notify
        if (sock_ != INVALID_SOCKET) {
            DWORD type = SCHANNEL_SHUTDOWN;
            SecBuffer sb{ sizeof(type), SECBUFFER_TOKEN, &type };
            SecBufferDesc sbd{ SECBUFFER_VERSION, 1, &sb };
            if (ApplyControlToken(&ctx_, &sbd) == SEC_E_OK) {
                SecBuffer outBuf{ 0, SECBUFFER_TOKEN, nullptr };
                SecBufferDesc outDesc{ SECBUFFER_VERSION, 1, &outBuf };
                DWORD outFlags = 0;
                TimeStamp ts{};
                SECURITY_STATUS st;
                if (server_side_) {
                    st = AcceptSecurityContext(&cred_, &ctx_, nullptr,
                                               ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM, 0,
                                               nullptr, &outDesc, &outFlags, &ts);
                } else {
                    st = InitializeSecurityContextW(&cred_, &ctx_, nullptr,
                                                    ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM, 0, 0,
                                                    nullptr, 0, nullptr, &outDesc, &outFlags, &ts);
                }
                if ((st == SEC_E_OK || st == SEC_I_CONTEXT_EXPIRED) && outBuf.pvBuffer && outBuf.cbBuffer > 0) {
                    send(sock_, (const char*)outBuf.pvBuffer, (int)outBuf.cbBuffer, 0);
                    FreeContextBuffer(outBuf.pvBuffer);
                }
            }
        }
        DeleteSecurityContext(&ctx_);
        has_ctx_ = false;
    }
    if (has_cred_) {
        FreeCredentialsHandle(&cred_);
        has_cred_ = false;
    }
    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
}

std::string SchannelSocket::peer_ip() const {
    if (sock_ == INVALID_SOCKET) return {};
    sockaddr_storage ss{};
    int len = sizeof(ss);
    if (getpeername(sock_, (sockaddr*)&ss, &len) != 0) return {};
    char buf[INET6_ADDRSTRLEN]{};
    if (ss.ss_family == AF_INET) {
        inet_ntop(AF_INET, &((sockaddr_in*)&ss)->sin_addr, buf, sizeof(buf));
    } else if (ss.ss_family == AF_INET6) {
        inet_ntop(AF_INET6, &((sockaddr_in6*)&ss)->sin6_addr, buf, sizeof(buf));
    }
    return buf;
}

uint16_t SchannelSocket::peer_port() const {
    if (sock_ == INVALID_SOCKET) return 0;
    sockaddr_storage ss{};
    int len = sizeof(ss);
    if (getpeername(sock_, (sockaddr*)&ss, &len) != 0) return 0;
    if (ss.ss_family == AF_INET) return ntohs(((sockaddr_in*)&ss)->sin_port);
    if (ss.ss_family == AF_INET6) return ntohs(((sockaddr_in6*)&ss)->sin6_port);
    return 0;
}

std::string SchannelSocket::local_ip() const {
    if (sock_ == INVALID_SOCKET) return {};
    sockaddr_storage ss{};
    int len = sizeof(ss);
    if (getsockname(sock_, (sockaddr*)&ss, &len) != 0) return {};
    char buf[INET6_ADDRSTRLEN]{};
    if (ss.ss_family == AF_INET) {
        inet_ntop(AF_INET, &((sockaddr_in*)&ss)->sin_addr, buf, sizeof(buf));
    } else if (ss.ss_family == AF_INET6) {
        inet_ntop(AF_INET6, &((sockaddr_in6*)&ss)->sin6_addr, buf, sizeof(buf));
    }
    return buf;
}

uint16_t SchannelSocket::local_port() const {
    if (sock_ == INVALID_SOCKET) return 0;
    sockaddr_storage ss{};
    int len = sizeof(ss);
    if (getsockname(sock_, (sockaddr*)&ss, &len) != 0) return 0;
    if (ss.ss_family == AF_INET) return ntohs(((sockaddr_in*)&ss)->sin_port);
    if (ss.ss_family == AF_INET6) return ntohs(((sockaddr_in6*)&ss)->sin6_port);
    return 0;
}

bool SchannelSocket::raw_recv_append(int wait_ms, bool& eof, bool& timed_out, std::string* err) {
    eof = false;
    timed_out = false;
    if (sock_ == INVALID_SOCKET) {
        if (err) *err = "Socket closed";
        return false;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    while (true) {
        if (cancel_flag_ && cancel_flag_->load()) {
            if (err) *err = "Transfer canceled";
            return false;
        }
        auto now = std::chrono::steady_clock::now();
        long long rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (rem <= 0) {
            timed_out = true;
            return false;
        }
        long slice = (long)std::min<long long>(rem, 100);
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock_, &rfds);
        timeval tv{ slice / 1000, (slice % 1000) * 1000 };
        int sel = select(0, &rfds, nullptr, nullptr, &tv);
        if (sel > 0) {
            uint8_t tmp[32768];
            int n = recv(sock_, (char*)tmp, sizeof(tmp), 0);
            if (n > 0) {
                enc_buf_.insert(enc_buf_.end(), tmp, tmp + n);
                return true;
            }
            if (n == 0) {
                eof = true;
                return false;
            }
            if (err) *err = "Socket recv error: " + std::to_string(WSAGetLastError());
            return false;
        }
        if (sel < 0) {
            if (err) *err = "Socket select error";
            return false;
        }
    }
}

bool SchannelSocket::raw_send_all(const uint8_t* data, size_t len, int wait_ms, std::string* err) {
    if (sock_ == INVALID_SOCKET) {
        if (err) *err = "Socket closed";
        return false;
    }
    size_t sent = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    while (sent < len) {
        if (cancel_flag_ && cancel_flag_->load()) {
            if (err) *err = "Transfer canceled";
            return false;
        }
        auto now = std::chrono::steady_clock::now();
        long long rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (rem <= 0) {
            if (err) *err = "Socket send timed out";
            return false;
        }
        long slice = (long)std::min<long long>(rem, 100);
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock_, &wfds);
        timeval tv{ slice / 1000, (slice % 1000) * 1000 };
        int sel = select(0, nullptr, &wfds, nullptr, &tv);
        if (sel > 0) {
            int to_send = (int)std::min<size_t>(len - sent, 65536);
            int n = send(sock_, (const char*)(data + sent), to_send, 0);
            if (n <= 0) {
                if (err) *err = "Socket send error: " + std::to_string(WSAGetLastError());
                return false;
            }
            sent += (size_t)n;
        } else if (sel < 0) {
            if (err) *err = "Socket select write error";
            return false;
        }
    }
    return true;
}

bool SchannelSocket::verify_peer_cert(std::string* err) {
    PCCERT_CONTEXT peerCert = nullptr;
    SECURITY_STATUS st = QueryContextAttributesW(&ctx_, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &peerCert);
    if (st != SEC_E_OK || !peerCert) {
        if (err) *err = "Missing peer certificate";
        return false;
    }
    bool ok = false;
    do {
        // 1. Verify RSA public key >= 2048 bits (exact match with Ll/ۢܿܰ;)
        const char* algOid = peerCert->pCertInfo->SubjectPublicKeyInfo.Algorithm.pszObjId;
        if (!algOid || std::strcmp(algOid, szOID_RSA_RSA) != 0) {
            if (err) *err = "Unsupported transfer identity key";
            break;
        }
        DWORD bitLen = CertGetPublicKeyLength(X509_ASN_ENCODING, &peerCert->pCertInfo->SubjectPublicKeyInfo);
        if (bitLen < 2048) {
            if (err) *err = "Unsupported transfer identity key (< 2048-bit RSA)";
            break;
        }
        // 2. Check certificate time validity
        if (CertVerifyTimeValidity(nullptr, peerCert->pCertInfo) != 0) {
            if (err) *err = "Peer transfer certificate expired or not yet valid";
            break;
        }
        // 3. Verify self-signed signature
        if (!CryptVerifyCertificateSignatureEx(0, X509_ASN_ENCODING,
                                               CRYPT_VERIFY_CERT_SIGN_SUBJECT_CERT, (void*)peerCert,
                                               CRYPT_VERIFY_CERT_SIGN_ISSUER_CERT, (void*)peerCert,
                                               0, nullptr)) {
            if (err) *err = "Invalid self-signed transfer certificate signature";
            break;
        }
        peer_fp_ = sha256_hex(peerCert->pbCertEncoded, peerCert->cbCertEncoded);
        ok = true;
    } while (false);

    CertFreeCertificateContext(peerCert);
    return ok;
}

bool SchannelSocket::handshake(int hs_timeout_ms, std::string* err) {
    if (!identity_ || !identity_->valid() || sock_ == INVALID_SOCKET) {
        if (err) *err = "Invalid identity or socket";
        return false;
    }

    PCCERT_CONTEXT myCert = identity_->cert_context();
    SCHANNEL_CRED cred{};
    cred.dwVersion = SCHANNEL_CRED_VERSION;
    cred.cCreds = 1;
    cred.paCred = &myCert;
    if (server_side_) {
        cred.grbitEnabledProtocols = SP_PROT_TLS1_2_SERVER;
        cred.dwFlags = SCH_CRED_NO_SYSTEM_MAPPER | SCH_CRED_IGNORE_NO_REVOCATION_CHECK | SCH_USE_STRONG_CRYPTO;
    } else {
        cred.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
        cred.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
    }

    TimeStamp ts{};
    SECURITY_STATUS st = AcquireCredentialsHandleW(
        nullptr, (LPWSTR)UNISP_NAME_W,
        server_side_ ? SECPKG_CRED_INBOUND : SECPKG_CRED_OUTBOUND,
        nullptr, &cred, nullptr, nullptr, &cred_, &ts);
    if (st != SEC_E_OK) {
        if (err) *err = "AcquireCredentialsHandleW failed";
        return false;
    }
    has_cred_ = true;

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(hs_timeout_ms);
    auto remaining_ms = [&]() -> int {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        return rem > 0 ? (int)rem : 0;
    };

    DWORD outFlags = 0;
    if (!server_side_) {
        DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                      ISC_REQ_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_USE_SUPPLIED_CREDS;
        SecBuffer outBuf{ 0, SECBUFFER_TOKEN, nullptr };
        SecBufferDesc outDesc{ SECBUFFER_VERSION, 1, &outBuf };
        st = InitializeSecurityContextW(&cred_, nullptr, (SEC_WCHAR*)L"MT Quick Transfer",
                                        flags, 0, 0, nullptr, 0, &ctx_, &outDesc, &outFlags, &ts);
        if (st != SEC_I_CONTINUE_NEEDED) {
            if (err) *err = "TLS ClientHello init failed";
            return false;
        }
        has_ctx_ = true;
        if (outBuf.cbBuffer > 0 && outBuf.pvBuffer) {
            bool ok = raw_send_all((const uint8_t*)outBuf.pvBuffer, outBuf.cbBuffer, remaining_ms(), err);
            FreeContextBuffer(outBuf.pvBuffer);
            if (!ok) return false;
        }

        while (st == SEC_I_CONTINUE_NEEDED || st == SEC_E_INCOMPLETE_MESSAGE || st == SEC_I_INCOMPLETE_CREDENTIALS) {
            if (enc_buf_.empty() || st == SEC_E_INCOMPLETE_MESSAGE) {
                bool eof = false, to = false;
                if (!raw_recv_append(remaining_ms(), eof, to, err)) {
                    if (err && err->empty()) *err = eof ? "EOF during TLS handshake" : "TLS handshake timed out";
                    return false;
                }
            }
            SecBuffer inBufs[2] = {
                { (ULONG)enc_buf_.size(), SECBUFFER_TOKEN, enc_buf_.data() },
                { 0, SECBUFFER_EMPTY, nullptr }
            };
            SecBufferDesc inDesc{ SECBUFFER_VERSION, 2, inBufs };
            outBuf = { 0, SECBUFFER_TOKEN, nullptr };
            outDesc = { SECBUFFER_VERSION, 1, &outBuf };
            st = InitializeSecurityContextW(&cred_, &ctx_, (SEC_WCHAR*)L"MT Quick Transfer",
                                            flags, 0, 0, &inDesc, 0, nullptr, &outDesc, &outFlags, &ts);
            if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
                if (outBuf.cbBuffer > 0 && outBuf.pvBuffer) {
                    bool ok = raw_send_all((const uint8_t*)outBuf.pvBuffer, outBuf.cbBuffer, remaining_ms(), err);
                    FreeContextBuffer(outBuf.pvBuffer);
                    if (!ok) return false;
                }
                if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0) {
                    size_t extra = inBufs[1].cbBuffer;
                    std::memmove(enc_buf_.data(), enc_buf_.data() + (enc_buf_.size() - extra), extra);
                    enc_buf_.resize(extra);
                } else {
                    enc_buf_.clear();
                }
            } else if (st == SEC_E_INCOMPLETE_MESSAGE) {
                continue;
            } else {
                if (err) *err = "TLS client handshake failed";
                return false;
            }
        }
    } else {
        DWORD flags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY |
                      ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM | ASC_REQ_MUTUAL_AUTH;
        bool first = true;
        st = SEC_E_INCOMPLETE_MESSAGE;
        while (st == SEC_I_CONTINUE_NEEDED || st == SEC_E_INCOMPLETE_MESSAGE) {
            if (enc_buf_.empty() || st == SEC_E_INCOMPLETE_MESSAGE) {
                bool eof = false, to = false;
                if (!raw_recv_append(remaining_ms(), eof, to, err)) {
                    if (err && err->empty()) *err = eof ? "EOF during TLS handshake" : "TLS handshake timed out";
                    return false;
                }
            }
            SecBuffer inBufs[2] = {
                { (ULONG)enc_buf_.size(), SECBUFFER_TOKEN, enc_buf_.data() },
                { 0, SECBUFFER_EMPTY, nullptr }
            };
            SecBufferDesc inDesc{ SECBUFFER_VERSION, 2, inBufs };
            SecBuffer outBuf{ 0, SECBUFFER_TOKEN, nullptr };
            SecBufferDesc outDesc{ SECBUFFER_VERSION, 1, &outBuf };
            st = AcceptSecurityContext(&cred_, first ? nullptr : &ctx_, &inDesc, flags, 0,
                                       first ? &ctx_ : nullptr, &outDesc, &outFlags, &ts);
            if (first && (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED)) {
                has_ctx_ = true;
                first = false;
            }
            if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
                if (outBuf.cbBuffer > 0 && outBuf.pvBuffer) {
                    bool ok = raw_send_all((const uint8_t*)outBuf.pvBuffer, outBuf.cbBuffer, remaining_ms(), err);
                    FreeContextBuffer(outBuf.pvBuffer);
                    if (!ok) return false;
                }
                if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0) {
                    size_t extra = inBufs[1].cbBuffer;
                    std::memmove(enc_buf_.data(), enc_buf_.data() + (enc_buf_.size() - extra), extra);
                    enc_buf_.resize(extra);
                } else {
                    enc_buf_.clear();
                }
            } else if (st == SEC_E_INCOMPLETE_MESSAGE) {
                continue;
            } else {
                if (err) *err = "TLS server handshake failed";
                return false;
            }
        }
    }

    if (QueryContextAttributesW(&ctx_, SECPKG_ATTR_STREAM_SIZES, &sizes_) != SEC_E_OK) {
        if (err) *err = "QueryContextAttributes(STREAM_SIZES) failed";
        return false;
    }
    return verify_peer_cert(err);
}

int SchannelSocket::recv_some(uint8_t* dst, size_t max_len, int override_timeout_ms, std::string* err) {
    if (max_len == 0) return 0;
    if (dec_pos_ < dec_buf_.size()) {
        size_t take = std::min(max_len, dec_buf_.size() - dec_pos_);
        std::memcpy(dst, dec_buf_.data() + dec_pos_, take);
        dec_pos_ += take;
        if (dec_pos_ == dec_buf_.size()) {
            dec_buf_.clear();
            dec_pos_ = 0;
        }
        return (int)take;
    }

    int wait_ms = (override_timeout_ms >= 0) ? override_timeout_ms : timeout_ms_;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);

    while (true) {
        if (!enc_buf_.empty()) {
            SecBuffer bufs[4] = {
                { (ULONG)enc_buf_.size(), SECBUFFER_DATA, enc_buf_.data() },
                { 0, SECBUFFER_EMPTY, nullptr },
                { 0, SECBUFFER_EMPTY, nullptr },
                { 0, SECBUFFER_EMPTY, nullptr }
            };
            SecBufferDesc desc{ SECBUFFER_VERSION, 4, bufs };
            SECURITY_STATUS st = DecryptMessage(&ctx_, &desc, 0, nullptr);
            if (st == SEC_E_OK) {
                SecBuffer* dataBuf = nullptr;
                SecBuffer* extraBuf = nullptr;
                for (int i = 0; i < 4; ++i) {
                    if (bufs[i].BufferType == SECBUFFER_DATA) dataBuf = &bufs[i];
                    else if (bufs[i].BufferType == SECBUFFER_EXTRA) extraBuf = &bufs[i];
                }
                if (dataBuf && dataBuf->cbBuffer > 0) {
                    dec_buf_.assign((const uint8_t*)dataBuf->pvBuffer,
                                    (const uint8_t*)dataBuf->pvBuffer + dataBuf->cbBuffer);
                    dec_pos_ = 0;
                }
                if (extraBuf && extraBuf->cbBuffer > 0) {
                    size_t extra = extraBuf->cbBuffer;
                    std::memmove(enc_buf_.data(), extraBuf->pvBuffer, extra);
                    enc_buf_.resize(extra);
                } else {
                    enc_buf_.clear();
                }
                if (dec_pos_ < dec_buf_.size()) {
                    size_t take = std::min(max_len, dec_buf_.size() - dec_pos_);
                    std::memcpy(dst, dec_buf_.data() + dec_pos_, take);
                    dec_pos_ += take;
                    if (dec_pos_ == dec_buf_.size()) {
                        dec_buf_.clear();
                        dec_pos_ = 0;
                    }
                    return (int)take;
                }
                continue;
            } else if (st == SEC_I_CONTEXT_EXPIRED) {
                enc_buf_.clear();
                return 0; // clean TLS EOF
            } else if (st != SEC_E_INCOMPLETE_MESSAGE) {
                if (err) *err = "DecryptMessage failed";
                return -2;
            }
        }

        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (rem <= 0) return -1; // timeout
        bool eof = false, to = false;
        if (!raw_recv_append((int)rem, eof, to, err)) {
            if (eof) return 0;
            if (to) return -1;
            return -2;
        }
    }
}

bool SchannelSocket::send_all(const uint8_t* data, size_t len, int override_timeout_ms, std::string* err) {
    if (len == 0) return true;
    int wait_ms = (override_timeout_ms >= 0) ? override_timeout_ms : timeout_ms_;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    std::vector<uint8_t> pkt(sizes_.cbHeader + sizes_.cbMaximumMessage + sizes_.cbTrailer);

    size_t sent = 0;
    while (sent < len) {
        size_t chunk = std::min<size_t>(len - sent, sizes_.cbMaximumMessage);
        std::memcpy(pkt.data() + sizes_.cbHeader, data + sent, chunk);
        SecBuffer bufs[4] = {
            { sizes_.cbHeader, SECBUFFER_STREAM_HEADER, pkt.data() },
            { (ULONG)chunk, SECBUFFER_DATA, pkt.data() + sizes_.cbHeader },
            { sizes_.cbTrailer, SECBUFFER_STREAM_TRAILER, pkt.data() + sizes_.cbHeader + chunk },
            { 0, SECBUFFER_EMPTY, nullptr }
        };
        SecBufferDesc desc{ SECBUFFER_VERSION, 4, bufs };
        SECURITY_STATUS st = EncryptMessage(&ctx_, 0, &desc, 0);
        if (st != SEC_E_OK) {
            if (err) *err = "EncryptMessage failed";
            return false;
        }
        size_t wireLen = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (rem <= 0) {
            if (err) *err = "TLS send timed out";
            return false;
        }
        if (!raw_send_all(pkt.data(), wireLen, (int)rem, err)) return false;
        sent += chunk;
    }
    return true;
}

bool SchannelSocket::check_idle(int wait_ms, std::string* err) {
    uint8_t b = 0;
    std::string rerr;
    int r = recv_some(&b, 1, wait_ms, &rerr);
    if (r == -1) return true; // timeout = idle
    if (r == 0) {
        if (err) *err = "Peer disconnected during transfer";
        return false;
    }
    if (r > 0) {
        if (err) *err = "Unexpected control data during transfer";
        return false;
    }
    if (err) *err = rerr.empty() ? "Control socket error" : rerr;
    return false;
}

// ---------------------------------------------------------------------------
// DataStream (Big-Endian Java DataInputStream / DataOutputStream)
// ---------------------------------------------------------------------------

DataStream::DataStream(SchannelSocket& sock) : sock_(sock) {
    wbuf_.reserve(65536);
}

bool DataStream::read_exact(uint8_t* dst, size_t n, int override_timeout_ms) {
    eof_ = false;
    timed_out_ = false;
    size_t got = 0;
    if (rpos_ < rbuf_.size()) {
        size_t take = std::min(n, rbuf_.size() - rpos_);
        std::memcpy(dst, rbuf_.data() + rpos_, take);
        rpos_ += take;
        got += take;
        if (rpos_ == rbuf_.size()) {
            rbuf_.clear();
            rpos_ = 0;
        }
    }
    while (got < n) {
        uint8_t tmp[32768];
        int r = sock_.recv_some(tmp, sizeof(tmp), override_timeout_ms, &last_err_);
        if (r > 0) {
            size_t need = n - got;
            size_t take = std::min<size_t>((size_t)r, need);
            std::memcpy(dst + got, tmp, take);
            got += take;
            if ((size_t)r > take) {
                rbuf_.assign(tmp + take, tmp + r);
                rpos_ = 0;
            }
        } else if (r == 0) {
            eof_ = true;
            last_err_ = "Unexpected EOF";
            return false;
        } else if (r == -1) {
            timed_out_ = true;
            last_err_ = "Read timed out";
            return false;
        } else {
            return false;
        }
    }
    return true;
}

int DataStream::read_some(uint8_t* dst, size_t max_len, int override_timeout_ms) {
    eof_ = false;
    timed_out_ = false;
    if (rpos_ < rbuf_.size()) {
        size_t take = std::min(max_len, rbuf_.size() - rpos_);
        std::memcpy(dst, rbuf_.data() + rpos_, take);
        rpos_ += take;
        if (rpos_ == rbuf_.size()) {
            rbuf_.clear();
            rpos_ = 0;
        }
        return (int)take;
    }
    int r = sock_.recv_some(dst, max_len, override_timeout_ms, &last_err_);
    if (r == 0) eof_ = true;
    else if (r == -1) timed_out_ = true;
    return r;
}

bool DataStream::read_bool(bool& out, int override_timeout_ms) {
    uint8_t b = 0;
    if (!read_exact(&b, 1, override_timeout_ms)) return false;
    out = (b != 0);
    return true;
}

bool DataStream::read_ubyte(uint8_t& out, int override_timeout_ms) {
    return read_exact(&out, 1, override_timeout_ms);
}

bool DataStream::read_int(int32_t& out, int override_timeout_ms) {
    uint8_t b[4];
    if (!read_exact(b, 4, override_timeout_ms)) return false;
    uint32_t u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
    out = (int32_t)u;
    return true;
}

bool DataStream::read_long(int64_t& out, int override_timeout_ms) {
    uint8_t b[8];
    if (!read_exact(b, 8, override_timeout_ms)) return false;
    uint64_t u = 0;
    for (int i = 0; i < 8; ++i) u = (u << 8) | b[i];
    out = (int64_t)u;
    return true;
}

bool DataStream::read_utf(std::string& out, int override_timeout_ms) {
    uint8_t hdr[2];
    if (!read_exact(hdr, 2, override_timeout_ms)) return false;
    uint16_t len = (uint16_t)(((uint16_t)hdr[0] << 8) | hdr[1]);
    std::vector<uint8_t> raw(len);
    if (len > 0 && !read_exact(raw.data(), len, override_timeout_ms)) return false;
    if (!decode_mutf8(raw.data(), len, out)) {
        last_err_ = "Invalid MUTF-8 string";
        return false;
    }
    return true;
}

bool DataStream::write_raw(const uint8_t* data, size_t len) {
    if (write_failed_) return false;
    if (len >= 65536) {
        if (!wbuf_.empty() && !flush()) return false;
        if (!sock_.send_all(data, len, -1, &last_err_)) {
            write_failed_ = true;
            return false;
        }
        return true;
    }
    wbuf_.insert(wbuf_.end(), data, data + len);
    if (wbuf_.size() >= 65536) return flush();
    return true;
}

void DataStream::write_bool(bool v) {
    wbuf_.push_back(v ? 1 : 0);
}

void DataStream::write_byte(uint8_t v) {
    wbuf_.push_back(v);
}

void DataStream::write_int(int32_t v) {
    uint32_t u = (uint32_t)v;
    wbuf_.push_back((uint8_t)((u >> 24) & 0xFF));
    wbuf_.push_back((uint8_t)((u >> 16) & 0xFF));
    wbuf_.push_back((uint8_t)((u >> 8) & 0xFF));
    wbuf_.push_back((uint8_t)(u & 0xFF));
}

void DataStream::write_long(int64_t v) {
    uint64_t u = (uint64_t)v;
    for (int i = 7; i >= 0; --i) {
        wbuf_.push_back((uint8_t)((u >> (i * 8)) & 0xFF));
    }
}

bool DataStream::write_utf(const std::string& utf8) {
    auto raw = encode_mutf8(utf8);
    if (raw.size() > 65535) {
        last_err_ = "MUTF-8 string exceeds 65535 bytes";
        return false;
    }
    uint16_t len = (uint16_t)raw.size();
    wbuf_.push_back((uint8_t)((len >> 8) & 0xFF));
    wbuf_.push_back((uint8_t)(len & 0xFF));
    wbuf_.insert(wbuf_.end(), raw.begin(), raw.end());
    return true;
}

bool DataStream::flush(int override_timeout_ms) {
    if (write_failed_) {
        wbuf_.clear();
        return false;
    }
    if (wbuf_.empty()) return true;
    bool ok = sock_.send_all(wbuf_.data(), wbuf_.size(), override_timeout_ms, &last_err_);
    wbuf_.clear();
    if (!ok) write_failed_ = true;
    return ok;
}

bool DataStream::check_idle(int wait_ms, std::string* err) {
    if (rpos_ < rbuf_.size()) {
        if (err) *err = "Unexpected buffered control data";
        return false;
    }
    return sock_.check_idle(wait_ms, err);
}

} // namespace mtqt
