#include "net_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <cstdio>

// ── Internal structs ─────────────────────────────────────────────────────────

namespace {
struct AimlSocket {
    int32_t fd;
    int32_t timeout_ms; // 0 = blocking; >0 = connect/recv/send timeout in ms
};

// Must match buffer_impl.h field order: size, capacity, readIndex, writeIndex, data
struct AimlBuffer {
    int32_t size;
    int32_t capacity;
    int32_t readIndex;
    int32_t writeIndex;
    char*   data;
};

// ── Helpers ───────────────────────────────────────────────────────────────────

static AimlSocket* to_sock(void* p) { return static_cast<AimlSocket*>(p); }

// send_all: keeps sending until all bytes are written or error
static int32_t send_all(int32_t fd, const char* buf, int32_t len) {
    int32_t sent = 0;
    int32_t ret_val{};
    bool ret_found = false;
    while (sent < len) {
        const int32_t n = static_cast<int>(::send(fd, &buf[sent], static_cast<size_t>(len - sent), MSG_NOSIGNAL));
        if (n <= 0) { ret_val = -1; ret_found = true; break; }
        sent += n;
    }
    if (!ret_found) {
        ret_val = sent;
    }
    return ret_val;
}
}  // namespace

// ── Lifecycle ─────────────────────────────────────────────────────────────────

extern "C" void* aiml_net_socket(const char* proto) {
    const int32_t type = (proto != nullptr && aiml::rt::str_compare(proto, "udp") == 0) ? SOCK_DGRAM : SOCK_STREAM;
    const int32_t fd = ::socket(AF_INET, type | SOCK_CLOEXEC, 0);
    if (fd < 0) { return nullptr; }
    int32_t yes = 1;
    static_cast<void>(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)));
    return new AimlSocket{fd, 0};
}

extern "C" int32_t aiml_net_close(void* sock) {
    if (sock == nullptr) { return -1; }
    AimlSocket* const s = to_sock(sock);
    const int32_t rc = ::close(s->fd);
    delete s;
    return rc;
}

extern "C" int32_t aiml_net_fd(void* sock) {
    return sock != nullptr ? to_sock(sock)->fd : -1;
}

// ── Client ────────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_net_connect(void* sock, const char* host, int32_t port) {
    if (sock == nullptr || host == nullptr) { return -1; }
    AimlSocket* const s = to_sock(sock);
    const int32_t fd = s->fd;

    char port_str[16]{};
    aiml::rt::text_format(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    if (::getaddrinfo(host, port_str, &hints, &res) != 0 || res == nullptr) { return -1; }

    if (s->timeout_ms <= 0) {
        // Blocking connect
        const int32_t ret = ::connect(fd, res->ai_addr, res->ai_addrlen);
        ::freeaddrinfo(res);
        return ret;
    }

    // Non-blocking connect + poll (for timeout support)
    const int32_t flags = ::fcntl(fd, F_GETFL, 0);
    static_cast<void>(::fcntl(fd, F_SETFL, flags | O_NONBLOCK));

    const int32_t rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    ::freeaddrinfo(res);

    if (rc == 0) {
        static_cast<void>(::fcntl(fd, F_SETFL, flags)); // Connected immediately — restore blocking
        return 0;
    }
    if (aiml::rt::last_error() != EINPROGRESS) {
        static_cast<void>(::fcntl(fd, F_SETFL, flags));
        return -1;
    }

    // Wait until writable or timeout
    struct pollfd pfd{ fd, POLLOUT, 0 };
    const int32_t ready = ::poll(&pfd, 1, s->timeout_ms);
    static_cast<void>(::fcntl(fd, F_SETFL, flags)); // Restore blocking regardless of outcome

    if (ready <= 0) { return -1; } // 0 = timeout, <0 = error

    // Check if the connection actually succeeded
    int32_t err = 0;
    socklen_t len = sizeof(err);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) { return -1; }
    return (err == 0) ? 0 : -1;
}

extern "C" int32_t aiml_net_set_timeout(void* sock, int32_t timeout_ms) {
    if (sock == nullptr) { return -1; }
    AimlSocket* const s = to_sock(sock);
    s->timeout_ms = timeout_ms;

    // Apply recv/send timeouts via setsockopt (connect timeout handled in aiml_net_connect)
    struct timeval tv{};
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    static_cast<void>(::setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    static_cast<void>(::setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
    return 0;
}

// ── Server ────────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_net_bind(void* sock, const char* host, int32_t port) {
    if (sock == nullptr) { return -1; }
    const int32_t fd = to_sock(sock)->fd;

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

extern "C" int32_t aiml_net_listen(void* sock, int32_t backlog) {
    if (sock == nullptr) { return -1; }
    return ::listen(to_sock(sock)->fd, backlog > 0 ? backlog : 128);
}

extern "C" void* aiml_net_accept(void* sock) {
    if (sock == nullptr) { return nullptr; }
    struct sockaddr_in client_addr{};
    socklen_t len = sizeof(client_addr);
    const int32_t client_fd = ::accept4(to_sock(sock)->fd,
                             reinterpret_cast<struct sockaddr*>(&client_addr), &len, SOCK_CLOEXEC);
    if (client_fd < 0) { return nullptr; }
    return new AimlSocket{client_fd};
}

// ── Buffer I/O ────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_net_send(void* sock, void* buf_ptr) {
    if (sock == nullptr || buf_ptr == nullptr) { return -1; }
    AimlBuffer* const buf = static_cast<AimlBuffer*>(buf_ptr);
    if (buf->data == nullptr || buf->writeIndex <= 0) { return 0; }
    return send_all(to_sock(sock)->fd, buf->data, buf->writeIndex);
}

extern "C" int32_t aiml_net_recv(void* sock, void* buf_ptr) {
    if (sock == nullptr || buf_ptr == nullptr) { return -1; }
    AimlBuffer* const buf = static_cast<AimlBuffer*>(buf_ptr);
    if (buf->data == nullptr || buf->capacity <= 0) { return -1; }
    const int32_t n = static_cast<int>(::recv(to_sock(sock)->fd, buf->data,
                                    static_cast<size_t>(buf->capacity), 0));
    if (n < 0) { return -1; }
    buf->size       = n;
    buf->writeIndex = n;
    return n;
}

// ── String I/O ────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_net_send_string(void* sock, const char* str) {
    if (sock == nullptr || str == nullptr) { return -1; }
    const int32_t len = static_cast<int>(aiml::rt::str_length(str));
    if (len == 0) { return 0; }
    return send_all(to_sock(sock)->fd, str, len);
}

extern "C" char* aiml_net_recv_string(void* sock, int32_t max_bytes) {
    if (sock == nullptr || max_bytes <= 0) { return nullptr; }
    // Allocate worst-case max_bytes + header; we'll write the real length
    // after recv (\0 already set by aiml_str_alloc at offset max_bytes).
    char* const buf = aiml_str_alloc(static_cast<size_t>(max_bytes));
    if (buf == nullptr) { return nullptr; }
    const int32_t n = static_cast<int>(::recv(to_sock(sock)->fd, buf,
                                    static_cast<size_t>(max_bytes), 0));
    if (n < 0) { aiml_str_decref(buf); return nullptr; }
    if (n < max_bytes) { buf[n] = '\0'; }  // shorten to actual length
    return buf;
}
