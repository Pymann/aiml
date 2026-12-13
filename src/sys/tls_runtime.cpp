#include "tls_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"

#include <array>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <mutex>

// ── OpenSSL one-time init ─────────────────────────────────────────────────────

namespace {
static std::once_flag g_ssl_init;

static void ssl_global_init() {
    // Only the error strings; without them OpenSSL errors are reported by number.
    static_cast<void>(OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS |
                                       OPENSSL_INIT_LOAD_CRYPTO_STRINGS, nullptr));
}

// ── Internal struct ───────────────────────────────────────────────────────────

struct AimlTlsSocket {
    SSL_CTX* ctx;        // Owned; holds certs, verify mode, CA
    SSL*     ssl;        // nullptr until connect/accept succeeds
    int32_t      fd;         // TCP socket FD (-1 = closed)
    int32_t      timeout_ms; // 0 = blocking
};

// Must match buffer_impl.h layout
struct AimlBuffer {
    int32_t size;
    int32_t capacity;
    int32_t readIndex;
    int32_t writeIndex;
    char*   data;
};

static AimlTlsSocket* to_tls(void* p) { return static_cast<AimlTlsSocket*>(p); }
}  // namespace

// ── Shared server-side TLS policy ─────────────────────────────────────────────
// Single source of truth for hardened server defaults, applied to any SSL_CTX.
// Both the HTTPS server (http_runtime.cpp) and the WSS server (ws_runtime.cpp)
// call this so the two transports share one policy:
//   - minimum TLS 1.2 (TLS 1.3 negotiated automatically when both peers support it)
//   - drop SSLv2/SSLv3/TLS1.0/TLS1.1 explicitly + disable TLS-layer compression (CRIME)
//   - honour server cipher preference
extern "C" void aiml_tls_harden_server_ctx(void* ssl_ctx) {
    SSL_CTX* const ctx = static_cast<SSL_CTX*>(ssl_ctx);
    if (ctx == nullptr) { return; }
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    static_cast<void>(SSL_CTX_set_options(ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 |
                             SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1 |
                             SSL_OP_NO_COMPRESSION | SSL_OP_CIPHER_SERVER_PREFERENCE));
}

// Enable mutual-TLS on a server SSL_CTX: require a client certificate and verify
// it against the CA bundle at `ca_path` (PEM). A handshake without a valid client
// cert then fails. Returns 0 on success, -1 if the CA bundle cannot be loaded.
extern "C" int32_t aiml_tls_require_client_cert(void* ssl_ctx, const char* ca_path) {
    SSL_CTX* const ctx = static_cast<SSL_CTX*>(ssl_ctx);
    if (ctx == nullptr || ca_path == nullptr || *ca_path == 0) { return -1; }
    if (SSL_CTX_load_verify_locations(ctx, ca_path, nullptr) != 1) { return -1; }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    return 0;
}

extern "C" int32_t aiml_tls_request_client_cert(void* ssl_ctx, const char* ca_path) {
    SSL_CTX* const ctx = static_cast<SSL_CTX*>(ssl_ctx);
    if (ctx == nullptr || ca_path == nullptr || *ca_path == 0) { return -1; }
    if (SSL_CTX_load_verify_locations(ctx, ca_path, nullptr) != 1) { return -1; }
    // The client CA names go into the CertificateRequest, so a client holding
    // several certificates (curl, browsers) picks the one this server takes.
    STACK_OF(X509_NAME)* const names = SSL_load_client_CA_file(ca_path);
    if (names != nullptr) { SSL_CTX_set_client_CA_list(ctx, names); }
    // Once require_client_cert has made a cert mandatory, it stays mandatory.
    if ((SSL_CTX_get_verify_mode(ctx) & SSL_VERIFY_FAIL_IF_NO_PEER_CERT) == 0) {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    }
    return 0;
}

// ── Lifecycle ─────────────────────────────────────────────────────────────────

extern "C" void* aiml_tls_socket(void) {
    std::call_once(g_ssl_init, ssl_global_init);

    SSL_CTX* const ctx = SSL_CTX_new(TLS_method());
    if (ctx == nullptr) { return nullptr; }

    // Default: verify peer (server cert)
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    // Load system CA store; without it the peer certificate fails to verify
    static_cast<void>(SSL_CTX_set_default_verify_paths(ctx));

    const int32_t fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        SSL_CTX_free(ctx);
        return nullptr;
    }
    int32_t yes = 1;
    static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)));

    return new AimlTlsSocket{ctx, nullptr, fd, 0};
}

extern "C" int32_t aiml_tls_close(void* sock) {
    if (sock == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    if (s->ssl != nullptr) {
        static_cast<void>(SSL_shutdown(s->ssl));
        SSL_free(s->ssl);
        s->ssl = nullptr;
    }
    if (s->ctx != nullptr) {
        SSL_CTX_free(s->ctx);
        s->ctx = nullptr;
    }
    int32_t rc = 0;
    if (s->fd >= 0) {
        rc = ::close(s->fd);
        s->fd = -1;
    }
    delete s;
    return rc;
}

extern "C" int32_t aiml_tls_fd(void* sock) {
    return sock != nullptr ? to_tls(sock)->fd : -1;
}

// ── Config ────────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_tls_set_cert(void* sock, const char* cert_path, const char* key_path) {
    if (sock == nullptr || cert_path == nullptr || key_path == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    if (SSL_CTX_use_certificate_chain_file(s->ctx, cert_path) != 1) { return -1; }
    if (SSL_CTX_use_PrivateKey_file(s->ctx, key_path, SSL_FILETYPE_PEM) != 1) { return -1; }
    return SSL_CTX_check_private_key(s->ctx) == 1 ? 0 : -1;
}

extern "C" int32_t aiml_tls_set_ca(void* sock, const char* ca_path) {
    if (sock == nullptr || ca_path == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    return SSL_CTX_load_verify_locations(s->ctx, ca_path, nullptr) == 1 ? 0 : -1;
}

extern "C" int32_t aiml_tls_set_verify(void* sock, const char* mode) {
    if (sock == nullptr || mode == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    int32_t flags = SSL_VERIFY_NONE;
    if (aiml::rt::str_compare(mode, "peer") == 0) {
        flags = SSL_VERIFY_PEER;
    } else if (aiml::rt::str_compare(mode, "require") == 0) {
        flags = SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
    } else {
        // No other case.
    }
    SSL_CTX_set_verify(s->ctx, flags, nullptr);
    return 0;
}

extern "C" int32_t aiml_tls_set_timeout(void* sock, int32_t timeout_ms) {
    if (sock == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    s->timeout_ms = timeout_ms;
    if (timeout_ms > 0) {
        struct timeval tv{};
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        static_cast<void>(::setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
        static_cast<void>(::setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
    }
    return 0;
}

// ── Client ────────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_tls_connect(void* sock, const char* host, int32_t port) {
    if (sock == nullptr || host == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    const int32_t fd = s->fd;

    // ── TCP connect ────────────────────────────────────────────────────────
    // spec/32_4 §1.1: EVERY address getaddrinfo returns is tried, in its order,
    // and the timeout is the budget for the whole call.  Only the first address
    // was tried, on the AF_INET socket tls.socket made: "localhost" resolves to
    // ::1 first wherever /etc/hosts lists it (CI runners do), and the connect
    // failed outright instead of falling back to 127.0.0.1.  A candidate of
    // another family -- and every retry, since a failed connect leaves the
    // socket unusable -- gets a fresh socket dup2'ed onto s->fd, so the
    // descriptor tls.fd reported stays valid; the options tls.socket and
    // tls.set_timeout set are applied to it again.
    char port_str[16]{};
    aiml::rt::text_write(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    if (::getaddrinfo(host, port_str, &hints, &res) != 0 || res == nullptr) { return -1; }

    int32_t n_addrs = 0;
    for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) { ++n_addrs; }
    int32_t per = s->timeout_ms;
    if (per > 0 && n_addrs > 1) {
        per = s->timeout_ms / n_addrs;
        if (per < 250) { per = s->timeout_ms < 250 ? s->timeout_ms : 250; }
    }

    int32_t tcp_rc = -1;
    bool fresh = true;  // s->fd has not seen a connect yet
    for (struct addrinfo* ai = res; ai != nullptr && tcp_rc != 0; ai = ai->ai_next) {
        int32_t domain = -1; socklen_t dl = sizeof(domain);
        static_cast<void>(::getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &dl));
        if (!fresh || domain != ai->ai_family) {
            const int32_t nfd = ::socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (nfd < 0) { continue; }
            if (::dup3(nfd, fd, O_CLOEXEC) < 0) { static_cast<void>(::close(nfd)); continue; }
            static_cast<void>(::close(nfd));
            int32_t yes = 1;
            static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)));
            if (s->timeout_ms > 0) {
                struct timeval tv{};
                tv.tv_sec  = s->timeout_ms / 1000;
                tv.tv_usec = (s->timeout_ms % 1000) * 1000;
                static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
                static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
            }
        }
        fresh = false;
        if (per <= 0) {
            tcp_rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
        } else {
            const int32_t flags = ::fcntl(fd, F_GETFL, 0);
            static_cast<void>(::fcntl(fd, F_SETFL, flags | O_NONBLOCK));
            tcp_rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
            if (tcp_rc != 0 && aiml::rt::last_error() == EINPROGRESS) {
                struct pollfd pfd{ fd, POLLOUT, 0 };
                const int32_t ready = ::poll(&pfd, 1, per);
                if (ready > 0) {
                    int32_t err = 0; socklen_t len = sizeof(err);
                    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) { err = aiml::rt::last_error(); }
                    tcp_rc = (err == 0) ? 0 : -1;
                } else {
                    tcp_rc = -1;
                }
            }
            static_cast<void>(::fcntl(fd, F_SETFL, flags));
        }
    }
    ::freeaddrinfo(res);
    if (tcp_rc != 0) { return -1; }

    // ── TLS handshake ──────────────────────────────────────────────────────
    SSL* const ssl = SSL_new(s->ctx);
    if (ssl == nullptr) { return -1; }

    // Attach the socket, send SNI and require the certificate to match the host.
    // If any of these fails the connection would be unverified: give up.
    bool connected = SSL_set_fd(ssl, fd) == 1;
    if (connected) { connected = SSL_set_tlsext_host_name(ssl, host) == 1; }
    if (connected) { connected = SSL_set1_host(ssl, host) == 1; }
    if (connected) { connected = SSL_connect(ssl) == 1; }
    if (!connected) {
        SSL_free(ssl);
        return -1;
    }
    s->ssl = ssl;
    return 0;
}

// ── Server ────────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_tls_bind(void* sock, const char* host, int32_t port) {
    if (sock == nullptr) { return -1; }
    const int32_t fd = to_tls(sock)->fd;

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(static_cast<uint16_t>(port));

    if (host == nullptr || aiml::rt::str_compare(host, "0.0.0.0") == 0 || host[0] == '\0') {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else {
        if (::inet_pton(AF_INET, host, &addr.sin_addr) <= 0) { return -1; }
    }
    return ::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
}

extern "C" int32_t aiml_tls_listen(void* sock, int32_t backlog) {
    if (sock == nullptr) { return -1; }
    return ::listen(to_tls(sock)->fd, backlog > 0 ? backlog : 128);
}

extern "C" void* aiml_tls_accept(void* sock) {
    if (sock == nullptr) { return nullptr; }
    AimlTlsSocket* const srv = to_tls(sock);

    struct sockaddr_in client_addr{};
    socklen_t len = sizeof(client_addr);
    const int32_t client_fd = ::accept4(srv->fd,
                             reinterpret_cast<struct sockaddr*>(&client_addr), &len, SOCK_CLOEXEC);
    if (client_fd < 0) { return nullptr; }

    // ── TLS handshake on accepted connection ───────────────────────────────
    // New SSL object sharing the server's CTX (inherits cert/verify settings)
    SSL* const ssl = SSL_new(srv->ctx);
    if (ssl == nullptr) { static_cast<void>(::close(client_fd)); return nullptr; }

    bool accepted = SSL_set_fd(ssl, client_fd) == 1;
    if (accepted) { accepted = SSL_accept(ssl) == 1; }
    if (!accepted) {
        SSL_free(ssl);
        static_cast<void>(::close(client_fd));
        return nullptr;
    }

    // New AimlTlsSocket: create a fresh CTX for future config (not needed for
    // an already-accepted socket, but keeps the struct consistent)
    SSL_CTX* const new_ctx = SSL_CTX_new(TLS_method());
    return new AimlTlsSocket{new_ctx, ssl, client_fd, 0};
}

// ── I/O ───────────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_tls_send(void* sock, void* buf_ptr) {
    if (sock == nullptr || buf_ptr == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    if (s->ssl == nullptr) { return -1; }
    AimlBuffer* const buf = static_cast<AimlBuffer*>(buf_ptr);
    if (buf->data == nullptr || buf->writeIndex <= 0) { return 0; }
    int32_t total = 0;
    int32_t remaining = buf->writeIndex;
    const char* ptr = buf->data;
    while (remaining > 0) {
        const int32_t n = SSL_write(s->ssl, ptr, remaining);
        if (n <= 0) { return -1; }
        ptr       = &ptr[n];
        total     += n;
        remaining -= n;
    }
    return total;
}

extern "C" int32_t aiml_tls_recv(void* sock, void* buf_ptr) {
    if (sock == nullptr || buf_ptr == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    if (s->ssl == nullptr) { return -1; }
    AimlBuffer* const buf = static_cast<AimlBuffer*>(buf_ptr);
    if (buf->data == nullptr || buf->capacity <= 0) { return -1; }
    const int32_t n = SSL_read(s->ssl, buf->data, buf->capacity);
    if (n < 0) { return -1; }
    buf->size       = n;
    buf->writeIndex = n;
    return n;
}

extern "C" int32_t aiml_tls_send_string(void* sock, const char* str) {
    if (sock == nullptr || str == nullptr) { return -1; }
    AimlTlsSocket* const s = to_tls(sock);
    if (s->ssl == nullptr) { return -1; }
    const int32_t len = static_cast<int>(aiml::rt::str_length(str));
    if (len == 0) { return 0; }
    int32_t total = 0;
    int32_t remaining = len;
    const char* ptr = str;
    while (remaining > 0) {
        const int32_t n = SSL_write(s->ssl, ptr, remaining);
        if (n <= 0) { return -1; }
        ptr       = &ptr[n];
        total     += n;
        remaining -= n;
    }
    return total;
}

extern "C" char* aiml_tls_recv_string(void* sock, int32_t max_bytes) {
    if (sock == nullptr || max_bytes <= 0) { return nullptr; }
    AimlTlsSocket* const s = to_tls(sock);
    if (s->ssl == nullptr) { return nullptr; }
    char* const buf = aiml_str_alloc(static_cast<size_t>(max_bytes));
    if (buf == nullptr) { return nullptr; }
    const int32_t n = SSL_read(s->ssl, buf, max_bytes);
    if (n < 0) { aiml_str_decref(buf); return nullptr; }
    if (n < max_bytes) { buf[n] = '\0'; }
    return buf;
}

// ── Peer certificate ──────────────────────────────────────────────────────────

extern "C" char* aiml_tls_peer_cert_cn(void* sock) {
    if (sock == nullptr) { return nullptr; }
    AimlTlsSocket* const s = to_tls(sock);
    if (s->ssl == nullptr) { return nullptr; }
    X509* const cert = SSL_get_peer_certificate(s->ssl);
    if (cert == nullptr) { return nullptr; }
    X509_NAME* const subj = X509_get_subject_name(cert);
    std::array<char, 256> buf{};
    if (X509_NAME_get_text_by_NID(subj, NID_commonName, buf.data(), static_cast<int>(buf.size())) < 0) { buf[0] = '\0'; }
    X509_free(cert);
    return aiml_str_dup(buf.data());
}

extern "C" int32_t aiml_tls_peer_cert_valid(void* sock) {
    if (sock == nullptr) { return 0; }
    AimlTlsSocket* const s = to_tls(sock);
    if (s->ssl == nullptr) { return 0; }
    return SSL_get_verify_result(s->ssl) == X509_V_OK ? 1 : 0;
}
