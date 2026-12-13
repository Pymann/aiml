#include <array>
#include "db_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ws_runtime.h"
#include "string_runtime.h"
#include "checked_alloc.h"

#ifdef __EMSCRIPTEN__
// ══════════════════════════════════════════════════════════════════════════════
// Browser implementation via Emscripten WebSocket API
// Same external ABI as native — server functions return null with errno=ENOTSUP.
// recv/poll block via emscripten_sleep (requires -sASYNCIFY at link time).
// ══════════════════════════════════════════════════════════════════════════════

#include <emscripten/emscripten.h>
#include <emscripten/websocket.h>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <cerrno>
#include <cstdint>

// Singly-linked rx queue node. Plain C — no STL containers (libc++-noexcept
// makes std::vector/deque trap on alloc failure during Asyncify rewind).
struct WsRxNode {
    uint8_t*  data;
    int32_t   len;
    WsRxNode* next;
};

struct AimlWs {
    EMSCRIPTEN_WEBSOCKET_T sock;
    bool                   is_open;
    bool                   is_closed;
    WsRxNode*              rx_head;
    WsRxNode*              rx_tail;
};

static void rx_push(AimlWs* ws, const void* data, int32_t len) {
    auto* n = (WsRxNode*)aiml::rt::mem_alloc(sizeof(WsRxNode));
    if (!n) return;
    n->data = (uint8_t*)aiml::rt::mem_alloc((size_t)len);
    if (!n->data) { aiml::rt::mem_release(n); return; }
    aiml::rt::mem_copy(n->data, data, (size_t)len);
    n->len  = len;
    n->next = nullptr;
    if (!ws->rx_head) ws->rx_head = n;
    else              ws->rx_tail->next = n;
    ws->rx_tail = n;
}

// Caller owns n->data; must free both.
static WsRxNode* rx_pop(AimlWs* ws) {
    if (!ws->rx_head) return nullptr;
    WsRxNode* n = ws->rx_head;
    ws->rx_head = n->next;
    if (!ws->rx_head) ws->rx_tail = nullptr;
    return n;
}

static EM_BOOL ws_on_open(int, const EmscriptenWebSocketOpenEvent*, void* ud) {
    static_cast<AimlWs*>(ud)->is_open = true;
    return EM_TRUE;
}
static EM_BOOL ws_on_message(int, const EmscriptenWebSocketMessageEvent* e, void* ud) {
    rx_push(static_cast<AimlWs*>(ud), e->data, (int32_t)e->numBytes);
    return EM_TRUE;
}
static EM_BOOL ws_on_close(int, const EmscriptenWebSocketCloseEvent*, void* ud) {
    static_cast<AimlWs*>(ud)->is_closed = true;
    return EM_TRUE;
}
static EM_BOOL ws_on_error(int, const EmscriptenWebSocketErrorEvent*, void* ud) {
    static_cast<AimlWs*>(ud)->is_closed = true;
    return EM_TRUE;
}

/* timeout_ms bounds the whole connect (spec/44_5 §3.3).  The wait below used to
 * be unbounded: a peer that accepts the socket but never finishes the WebSocket
 * handshake left this loop spinning forever — and because emscripten_sleep gives
 * up the frame, the page simply stopped repainting, with no error anywhere. */
static AimlWs* ws_connect_url(const char* url, int32_t timeout_ms = 10000) {
    AimlWs* ret_val{};
    bool ret_found = false;
    if (!emscripten_websocket_is_supported()) {
        aiml::rt::file_print(stderr, "[ws] WebSocket API not supported in this environment\n");
        ret_val = nullptr;
    } else {
        EmscriptenWebSocketCreateAttributes attrs = {url, nullptr, EM_TRUE};
        EMSCRIPTEN_WEBSOCKET_T s = emscripten_websocket_new(&attrs);
        if (s <= 0) {
            aiml::rt::file_print(stderr, "[ws] emscripten_websocket_new(%s) failed: %d\n", url, (int)s);
            ret_val = nullptr;
        } else {
            auto* ws = (AimlWs*)aiml::rt::mem_alloc_zeroed(1, sizeof(AimlWs));
            ws->sock = s;
            emscripten_websocket_set_onopen_callback(s, ws, ws_on_open);
            emscripten_websocket_set_onmessage_callback(s, ws, ws_on_message);
            emscripten_websocket_set_onclose_callback(s, ws, ws_on_close);
            emscripten_websocket_set_onerror_callback(s, ws, ws_on_error);
            if (timeout_ms <= 0) timeout_ms = 10000;
            const double deadline = emscripten_get_now() + (double)timeout_ms;
            while (!ws->is_open && !ws->is_closed) {
                if (emscripten_get_now() >= deadline) {
                    aiml::rt::file_print(stderr, "[ws] connect to %s timed out after %d ms\n", url, (int)timeout_ms);
                    emscripten_websocket_close(s, 1000, "connect-timeout");
                    emscripten_websocket_delete(s);
                    aiml::rt::mem_release(ws);
                    ret_val = nullptr;
                    ret_found = true;
                    break;
                }
                emscripten_sleep(5);
            }
            if (!ret_found) {
                if (ws->is_closed) {
                    emscripten_websocket_close(s, 1000, "open-failed");
                    emscripten_websocket_delete(s);
                    aiml::rt::mem_release(ws);
                    ret_val = nullptr;
                } else {
                    ret_val = ws;
                }
            }
        }
    }
    return ret_val;
}

extern "C" {

void* aiml_ws_connect_to(const char* host, int32_t port, const char* path, int32_t timeout_ms) {
    char url[512];
    aiml::rt::text_format(url, sizeof(url), "ws://%s:%d%s",
             host ? host : "localhost", port, path ? path : "/");
    return ws_connect_url(url, timeout_ms);
}
void* aiml_wss_connect_to(const char* host, int32_t port, const char* path, int32_t timeout_ms) {
    char url[512];
    aiml::rt::text_format(url, sizeof(url), "wss://%s:%d%s",
             host ? host : "localhost", port, path ? path : "/");
    return ws_connect_url(url, timeout_ms);
}
void* aiml_ws_connect(const char* host, int32_t port, const char* path) {
    return aiml_ws_connect_to(host, port, path, 10000);
}
void* aiml_wss_connect(const char* host, int32_t port, const char* path) {
    return aiml_wss_connect_to(host, port, path, 10000);
}

void* aiml_ws_server(const char*, int32_t)                                  { aiml::rt::set_last_error(ENOTSUP); return nullptr; }
void* aiml_wss_server(const char*, int32_t, const char*, const char*)       { aiml::rt::set_last_error(ENOTSUP); return nullptr; }
void* aiml_ws_accept(void*)                                                 { aiml::rt::set_last_error(ENOTSUP); return nullptr; }
int32_t aiml_ws_set_timeout(void*, int32_t)                                 { aiml::rt::set_last_error(ENOTSUP); return -1; }
const char* aiml_ws_peer_ip(void*)                                          { return ""; }
const char* aiml_ws_last_error(void* h)                                     { return (h && static_cast<AimlWs*>(h)->is_closed) ? "peer closed" : "connection lost"; }
void aiml_ws_set_client_insecure(int32_t)                                   { /* browser TLS is enforced by the browser */ }
int32_t aiml_ws_client_insecure()                                           { return 0; }

int aiml_ws_send(void* h, const char* text) {
    if (!h || !text) return -1;
    auto* ws = static_cast<AimlWs*>(h);
    EMSCRIPTEN_RESULT r = emscripten_websocket_send_utf8_text(ws->sock, text);
    return (r == EMSCRIPTEN_RESULT_SUCCESS) ? (int)aiml::rt::str_length(text) : -1;
}

int aiml_ws_send_raw(void* h, const void* data, int32_t len) {
    if (!h || !data) return -1;
    auto* ws = static_cast<AimlWs*>(h);
    EMSCRIPTEN_RESULT r = emscripten_websocket_send_binary(
        ws->sock, const_cast<void*>(data), static_cast<uint32_t>(len));
    return (r == EMSCRIPTEN_RESULT_SUCCESS) ? len : -1;
}

namespace {
struct AimlBuf { int32_t size, cap, rIdx, wIdx; char* data; };
}  // namespace

int aiml_ws_send_binary(void* h, void* buf_ptr) {
    // AIML buffer layout (shared with native, same compiler emits it):
    //   { i32 size, i32 cap, i32 rIdx, i32 wIdx; i8* data }  — data at offset 16.
    // Length sent = wIdx (bytes written), matching the native send path.
    if (!h || !buf_ptr) return -1;
    AimlBuf* b = static_cast<AimlBuf*>(buf_ptr);
    if (!b->data || b->wIdx <= 0) return 0;
    return aiml_ws_send_raw(h, b->data, b->wIdx);
}

char* aiml_ws_recv(void* h) {
    if (!h) return nullptr;
    auto* ws = static_cast<AimlWs*>(h);
    while (!ws->rx_head && !ws->is_closed) emscripten_sleep(5);
    WsRxNode* n = rx_pop(ws);
    if (!n) return nullptr;
    char* out = aiml_str_alloc((size_t)n->len);
    aiml::rt::mem_copy(out, n->data, (size_t)n->len);
    aiml::rt::mem_release(n->data);
    aiml::rt::mem_release(n);
    return out;
}

void* aiml_ws_recv_raw(void* h, int32_t* out_len) {
    void* ret_val{};
    if (!h) {
        if (out_len) *out_len = 0;
        ret_val = nullptr;
    } else {
        auto* ws = static_cast<AimlWs*>(h);
        while (!ws->rx_head && !ws->is_closed) emscripten_sleep(5);
        WsRxNode* n = rx_pop(ws);
        if (!n) {
            if (out_len) *out_len = 0;
            ret_val = nullptr;
        } else {
            void* p = aiml::rt::mem_alloc((size_t)n->len);
            aiml::rt::mem_copy(p, n->data, (size_t)n->len);
            if (out_len) *out_len = n->len;
            aiml::rt::mem_release(n->data);
            aiml::rt::mem_release(n);
            ret_val = p;
        }
    }
    return ret_val;
}

// Binary receive into a caller-owned AIML buffer (browser client side).
// Mirrors the native ABI; one copy (rx node → dst).  See native impl for docs.
int32_t aiml_ws_recv_binary(void* conn, void* dst_buf) {
    if (!conn || !dst_buf) return -1;
    AimlBuf* dst = static_cast<AimlBuf*>(dst_buf);
    if (!dst->data || dst->cap <= 0) return -1;
    int32_t len = 0;
    void* payload = aiml_ws_recv_raw(conn, &len);
    if (!payload) return 0;
    int32_t n = len, rc = len;
    if (n > dst->cap) { n = dst->cap; rc = -2; }
    aiml::rt::mem_copy(dst->data, payload, (size_t)n);
    aiml::rt::mem_release(payload);
    dst->size = n; dst->wIdx = n; dst->rIdx = 0;
    return rc;
}

// Append a received frame at the buffer's write index (browser client side) —
// for reassembling N chunk frames.  Mirrors the native ABI.
int32_t aiml_ws_recv_append(void* conn, void* dst_buf) {
    if (!conn || !dst_buf) return -1;
    AimlBuf* dst = static_cast<AimlBuf*>(dst_buf);
    if (!dst->data || dst->cap <= 0) return -1;
    int32_t len = 0;
    void* payload = aiml_ws_recv_raw(conn, &len);
    if (!payload) return 0;
    int32_t pos = dst->wIdx;
    if (pos < 0) pos = 0;
    int32_t n = len, rc = len;
    if (pos + n > dst->cap) { n = dst->cap - pos; rc = -2; }
    if (n > 0) aiml::rt::mem_copy(dst->data + pos, payload, (size_t)n);
    aiml::rt::mem_release(payload);
    dst->wIdx = pos + n;
    dst->size = dst->wIdx;
    return rc;
}

// No mmap'd KV in the browser — the media server (which owns the store) is
// native only.  Present for ABI symmetry; always fails in WASM.
int32_t aiml_ws_send_kv_blob(void*, void*, const char*) { aiml::rt::set_last_error(ENOTSUP); return -1; }

int aiml_ws_ping(void*) {
    // Browser WebSocket API does not expose client-initiated ping; runtime handles keepalive.
    return 0;
}

int aiml_ws_close(void* h) {
    if (!h) return -1;
    auto* ws = static_cast<AimlWs*>(h);
    emscripten_websocket_close(ws->sock, 1000, "client-close");
    emscripten_websocket_delete(ws->sock);
    while (WsRxNode* n = rx_pop(ws)) { aiml::rt::mem_release(n->data); aiml::rt::mem_release(n); }
    aiml::rt::mem_release(ws);
    return 0;
}

int32_t aiml_ws_fd(void* h) {
    return h ? static_cast<int32_t>(static_cast<AimlWs*>(h)->sock) : -1;
}

int aiml_ws_poll(void* h, int32_t timeout_ms) {
    if (!h) return -1;
    auto* ws = static_cast<AimlWs*>(h);
    int waited = 0;
    while (!ws->rx_head && !ws->is_closed) {
        if (timeout_ms == 0) return 0;
        if (timeout_ms > 0 && waited >= timeout_ms) return 0;
        emscripten_sleep(5);
        waited += 5;
    }
    if (ws->rx_head) return 1;
    return -1;
}

int aiml_ws_poll_listener(void*, int32_t) { aiml::rt::set_last_error(ENOTSUP); return -1; }

} // extern "C"

#else // ─── native (POSIX + OpenSSL) ───────────────────────────────────────────

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>   // X509_CHECK_FLAG_* for strict hostname verification
#include "tls_runtime.h"   // aiml_tls_harden_server_ctx / aiml_tls_require_client_cert (shared policy)

#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/select.h>
#include <strings.h>    // strncasecmp
#include <random>

#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <mutex>
#include <signal.h>
#include <poll.h>
#include <deque>
#include <string>
#include <vector>
#include <algorithm>

// ══════════════════════════════════════════════════════════════════════════════
// SHA-1  (FIPS 180-4 / RFC 3174)  — no external dependency
// ══════════════════════════════════════════════════════════════════════════════

static inline uint32_t rot32(uint32_t x, int32_t n) { return (x << n) | (x >> (32 - n)); }

namespace {
static void sha1_compress(uint32_t h[5], const uint8_t blk[64]) {
    std::array<uint32_t, 80> w{};
    for (int32_t i = 0; i < 16; i++) {
        w[i] = (static_cast<uint32_t>(blk[i*4])   << 24) | (static_cast<uint32_t>(blk[i*4+1]) << 16)
             | (static_cast<uint32_t>(blk[i*4+2]) <<  8) |  static_cast<uint32_t>(blk[i*4+3]);
    }
    for (int32_t i = 16; i < 80; i++) {
        w[i] = rot32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    }

    uint32_t a=h[0];
    uint32_t b=h[1];
    uint32_t c=h[2];
    uint32_t d=h[3];
    uint32_t e=h[4];
    for (int32_t i = 0; i < 80; i++) {
        uint32_t f{};
        uint32_t k{};
        if      (i < 20) { f = (b & c) | (~b & d);          k = 0x5A827999U; }
        else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1U; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCU; }
        else             { f = b ^ c ^ d;                   k = 0xCA62C1D6U; }
        const uint32_t t = rot32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rot32(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

static void sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    std::array<uint32_t, 5> h = { 0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U };

    size_t i = 0;
    for (; i + 64 <= len; i += 64) { sha1_compress(h.data(), &data[i]); }

    std::array<uint8_t, 64> blk = {};
    const size_t rem = len - i;
    aiml::rt::mem_copy(blk.data(), &data[i], rem);
    blk[rem] = 0x80;
    if (rem >= 56) { sha1_compress(h.data(), blk.data()); aiml::rt::mem_fill(blk.data(), 0, 64); }

    const uint64_t bits = static_cast<uint64_t>(len) * 8;
    for (int32_t j = 0; j < 8; j++) { blk[56 + j] = (bits >> (56 - j * 8)) & 0xFF; }
    sha1_compress(h.data(), blk.data());

    for (int32_t j = 0; j < 5; j++) {
        out[j*4]   = (h[j] >> 24) & 0xFF;
        out[j*4+1] = (h[j] >> 16) & 0xFF;
        out[j*4+2] = (h[j] >>  8) & 0xFF;
        out[j*4+3] =  h[j]        & 0xFF;
    }
}

// ══════════════════════════════════════════════════════════════════════════════
// Base64 encode  — no external dependency
// ══════════════════════════════════════════════════════════════════════════════

// out must be at least ceil(len/3)*4 + 1 bytes
static void b64_encode(const uint8_t* in, size_t len, char* out) {
    static const char* const B64T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0;
    size_t j = 0;
    for (; i + 2 < len; i += 3) {
        out[j] = B64T[(in[i]   >> 2) & 0x3F]; ++j;
        out[j] = B64T[((in[i]   & 0x03) << 4) | ((in[i+1] >> 4) & 0x0F)]; ++j;
        out[j] = B64T[((in[i+1] & 0x0F) << 2) | ((in[i+2] >> 6) & 0x03)]; ++j;
        out[j] = B64T[ in[i+2] & 0x3F]; ++j;
    }
    if (i < len) {
        out[j] = B64T[(in[i] >> 2) & 0x3F]; ++j;
        if (i + 1 < len) {
            out[j] = B64T[((in[i] & 0x03) << 4) | ((in[i+1] >> 4) & 0x0F)]; ++j;
            out[j] = B64T[ (in[i+1] & 0x0F) << 2]; ++j;
        } else {
            out[j] = B64T[(in[i] & 0x03) << 4]; ++j;
            out[j] = '='; ++j;
        }
        out[j] = '='; ++j;
    }
    out[j] = '\0';
}

// ══════════════════════════════════════════════════════════════════════════════
// WebSocket handshake helpers
// ══════════════════════════════════════════════════════════════════════════════

static const char WS_GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

// Compute Sec-WebSocket-Accept from client's Sec-WebSocket-Key
static void ws_accept_key(const char* client_key, char out[29]) {
    const size_t klen = aiml::rt::str_length(client_key);
    const size_t glen = sizeof(WS_GUID) - 1;
    uint8_t* const cat = static_cast<uint8_t*>(aiml_xmalloc(klen + glen));
    aiml::rt::mem_copy(cat, client_key, klen);
    aiml::rt::mem_copy(&cat[klen], WS_GUID, glen);
    std::array<uint8_t, 20> hash{};
    sha1(cat, klen + glen, hash.data());
    aiml::rt::mem_release(cat);
    b64_encode(hash.data(), 20, out);
}

// Generate a random 16-byte client key, base64-encoded
static void ws_gen_key(char out[25]) {
    std::array<uint8_t, 16> raw{};
    FILE* const f = aiml::rt::file_open("/dev/urandom", "rb");
    size_t got = 0;
    if (f != nullptr) { got = aiml::rt::file_read(raw.data(), 1, 16, f); static_cast<void>(aiml::rt::file_close(f)); }
    if (got != 16) {
        std::random_device rd;
        for (int32_t i = 0; i < 16; i++) { raw[i] = static_cast<uint8_t>(rd() & 0xFFU); }
    }
    b64_encode(raw.data(), 16, out);
}

// Mask keys (RFC 6455 §5.3: must not be predictable): a per-thread generator
// seeded from std::random_device, not rand() seeded with the time.
static uint32_t ws_next_mask() {
    thread_local std::mt19937 gen{std::random_device{}()};
    return static_cast<uint32_t>(gen());
}

// ══════════════════════════════════════════════════════════════════════════════
// Internal struct
// ══════════════════════════════════════════════════════════════════════════════

struct WsPending;

struct AimlWs {
    int32_t      fd;
    SSL*     ssl;            // null = plain TCP
    SSL_CTX* ctx;            // server listener holds CTX here; client SSL_CTX freed after connect
    bool     is_listener;    // true = server listen socket
    bool     is_client_side; // true = WS client role (must mask outgoing frames)
    char     ip[46];         // accepted peer's IP (dotted); "" unless set at accept
    int32_t    hs_timeout_ms = 5000;  // listener: per-connection handshake timeout (spec/32_4 §5.1)
    WsPending* pend = nullptr;        // listener: in-flight handshakes + ready clients
    char     last_err[96] = {0};      // why the last read/poll gave up (spec/44_5 §8)
};

static AimlWs* to_ws(void* p) { return static_cast<AimlWs*>(p); }

// Why a read or a poll gave up -- the mirror attaches that to the
// peer_disconnected reason (spec/44_5 §8: no silent abort).
static void ws_err(AimlWs* ws, const char* what, int32_t err) {
    if (ws != nullptr) {
        if (err != 0) { aiml::rt::text_write(ws->last_err, sizeof(ws->last_err), "%s: %s", what, aiml::rt::error_text(err)); }
        else     { aiml::rt::text_write(ws->last_err, sizeof(ws->last_err), "%s", what); }
    }
}
}  // namespace

extern "C" const char* aiml_ws_last_error(void* p) {
    if (p == nullptr) { return "no connection"; }
    AimlWs* const ws = to_ws(p);
    return ws->last_err[0] != 0 ? ws->last_err : "connection lost";
}

// ══════════════════════════════════════════════════════════════════════════════
// Low-level I/O (unified TCP / TLS)
// ══════════════════════════════════════════════════════════════════════════════

// spec/44_5 §8: a signal is not a connection loss.  `r <= 0` used to throw
// clean close, real error and EINTR into ONE pot -- the mirror made
// a peer_disconnected out of it, and silently.  The mirror's TCP branch
// has always handled EINTR correctly; this one was the exception.
namespace {
static int32_t ws_read_n(AimlWs* ws, void* buf, int32_t n) {
    int32_t done = 0;
    while (done < n) {
        aiml::rt::set_last_error(0);
        const int32_t r = (ws->ssl != nullptr)
            ? SSL_read(ws->ssl, &static_cast<char*>(buf)[done], n - done)
            : static_cast<int>(::recv(ws->fd, &static_cast<char*>(buf)[done], n - done, 0));
        if (r > 0) { done += r; continue; }
        if (ws->ssl != nullptr) {
            const int32_t e = SSL_get_error(ws->ssl, r);
            // ONLY the signal is retried.  On a blocking socket WANT_READ means
            // "SO_RCVTIMEO has expired" -- whoever
            // retries that spins forever (tests/test_ws_accept_stall.aiml
            // then hangs in conn.set_timeout(300)).
            if (e == SSL_ERROR_SYSCALL && aiml::rt::last_error() == EINTR) { continue; }
            if (e == SSL_ERROR_ZERO_RETURN) { ws_err(ws, "peer closed (TLS)", 0); }
            else if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) { ws_err(ws, "TLS read timed out", 0); }
            else if (e == SSL_ERROR_SYSCALL && aiml::rt::last_error() != 0) { ws_err(ws, "TLS read failed", aiml::rt::last_error()); }
            else { ws_err(ws, "TLS read failed", 0); }
            return -1;
        }
        if (r == 0) { ws_err(ws, "peer closed", 0); return -1; }
        if (aiml::rt::last_error() == EINTR) { continue; }              // signal, not loss
        ws_err(ws, "recv failed", aiml::rt::last_error());
        return -1;
    }
    return done;
}

static int32_t ws_write_n(const AimlWs* ws, const void* buf, int32_t n) {
    int32_t done = 0;
    int32_t ret_val{};
    bool ret_found = false;
    while (done < n) {
        const int32_t r = (ws->ssl != nullptr)
            ? SSL_write(ws->ssl, &static_cast<const char*>(buf)[done], n - done)
            : static_cast<int>(::send(ws->fd, &static_cast<const char*>(buf)[done], n - done, MSG_NOSIGNAL));
        if (r <= 0) { ret_val = -1; ret_found = true; break; }
        done += r;
    }
    if (!ret_found) {
        ret_val = done;
    }
    return ret_val;
}

// ══════════════════════════════════════════════════════════════════════════════
// HTTP header helpers
// ══════════════════════════════════════════════════════════════════════════════

// Read until \r\n\r\n; returns malloc'd string (caller frees)
static char* read_http_head(AimlWs* ws) {
    char* const buf = static_cast<char*>(aiml_xmalloc(8193));
    int32_t pos = 0;
    while (pos < 8192) {
        char c{};
        if (ws_read_n(ws, &c, 1) < 0) { aiml::rt::mem_release(buf); return nullptr; }
        buf[pos] = c; ++pos;
        if (pos >= 4 && buf[pos-4]=='\r' && buf[pos-3]=='\n'
                     && buf[pos-2]=='\r' && buf[pos-1]=='\n') {
            buf[pos] = '\0';
            return buf;
        }
    }
    aiml::rt::mem_release(buf);
    return nullptr;
}

// Find header value (case-insensitive name); returns malloc'd string (caller frees)
static char* hdr_get(const char* hdrs, const char* name) {
    const size_t nlen = aiml::rt::str_length(name);
    // Skip request/status line
    const char* p = aiml::rt::str_find(hdrs, "\r\n");
    if (p == nullptr) { return nullptr; }
    p = &p[2];
    while (*p != 0 && !(*p == '\r' && p[1] == '\n' && p[2] == '\0')) {
        if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char* v = &p[nlen + 1];
            while (*v == ' ' || *v == '\t') { v++; }
            const char* e = aiml::rt::str_find(v, "\r\n");
            if (e == nullptr) { e = &v[aiml::rt::str_length(v)]; }
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) { e--; }
            const size_t vl = static_cast<size_t>((e - v));
            // Internal helper — caller uses plain free(), so keep raw malloc.
            char* const out = static_cast<char*>(aiml_xmalloc(vl + 1));
            aiml::rt::mem_copy(out, v, vl);
            out[vl] = '\0';
            return out;
        }
        const char* const nl = aiml::rt::str_find(p, "\r\n");
        if (nl == nullptr) { break; }
        p = &nl[2];
    }
    return nullptr;
}

// ══════════════════════════════════════════════════════════════════════════════
// HTTP Upgrade handshake
// ══════════════════════════════════════════════════════════════════════════════

/* Bound the client handshake in time.
 *
 * read_http_head() reads the 101 response byte by byte on a BLOCKING socket.  A
 * peer that completes the TCP connect but never answers — a server whose session
 * is not being pumped, a wedged process, a silently dropping middlebox — left the
 * caller stuck here FOREVER, which made the millisecond budget of
 * mirror.connect_timeout (spec/44_5 §3.3) a promise nothing enforced.  The
 * receive timeout is applied for the handshake only and restored afterwards, so
 * normal traffic keeps its own timing behaviour. */
static void ws_set_rcv_timeout(int32_t fd, int32_t ms) {
    struct timeval tv;
    tv.tv_sec  = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    static_cast<void>(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    static_cast<void>(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
}

static int32_t ws_client_handshake(AimlWs* ws, const char* host, int32_t port, const char* path,
                               int32_t timeout_ms = 10000) {
    if (timeout_ms <= 0) { timeout_ms = 10000; }
    ws_set_rcv_timeout(ws->fd, timeout_ms);
    std::array<char, 25> key{};
    ws_gen_key(key.data());

    std::array<char, 1024> req{};
    aiml::rt::text_write(req.data(), sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n",
        path, host, port, key.data());

    if (ws_write_n(ws, req.data(), static_cast<int>(aiml::rt::str_length(req.data()))) < 0) { ws_set_rcv_timeout(ws->fd, 0); return -1; }

    char* const resp = read_http_head(ws);
    ws_set_rcv_timeout(ws->fd, 0);   /* back to blocking for normal traffic */
    if (resp == nullptr) { return -1; }
    const bool ok = aiml::rt::str_compare_n(resp, "HTTP/1.1 101", 12) == 0;
    aiml::rt::mem_release(resp);
    return ok ? 0 : -1;
}

// ── Asynchronous server handshake (spec/32_4 §5.1) ─────────────────────────────
// The listener drives every incoming connection's TLS handshake + HTTP upgrade
// non-blocking; only fully handshaken clients are handed out by accept.


static int64_t ws_mono_ms() {
    struct timespec ts;
    static_cast<void>(clock_gettime(CLOCK_MONOTONIC, &ts));
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

struct WsHs {
    AimlWs*     ws;
    int64_t     deadline;
    int32_t         stage;        // 0 = TLS, 1 = read upgrade request, 2 = write 101
    int16_t       ev = POLLIN;  // readiness the stalled step waits for
    std::string head;
    std::string out;
    size_t      out_off = 0;
};

struct WsPending {
    std::mutex            mtx;
    std::vector<WsHs*>    hs;
    std::deque<AimlWs*>   ready;
};

static void ws_free_conn(AimlWs* ws) {
    if (ws->ssl != nullptr) { SSL_free(ws->ssl); }
    static_cast<void>(::close(ws->fd));
    delete ws;
}

// Map a non-positive I/O result to "would block" (0, h->ev set) or hard error (-1).
static int32_t hs_blocked(WsHs* h, int32_t r, bool wr) {
    if (h->ws->ssl != nullptr) {
        const int32_t e = SSL_get_error(h->ws->ssl, r);
        if (e == SSL_ERROR_WANT_READ)  { h->ev = POLLIN;  return 0; }
        if (e == SSL_ERROR_WANT_WRITE) { h->ev = POLLOUT; return 0; }
        return -1;
    }
    if (r < 0 && (aiml::rt::last_error() == EAGAIN || aiml::rt::last_error() == EWOULDBLOCK || aiml::rt::last_error() == EINTR)) {
        h->ev = wr ? POLLOUT : POLLIN;
        return 0;
    }
    return -1;
}

// 1 = handshake complete (fd back to blocking), 0 = in progress, -1 = failed.
static int32_t hs_step(WsHs* h) {
    AimlWs* const ws = h->ws;
    if (h->stage == 0) {
        ERR_clear_error();
        const int32_t r = SSL_accept(ws->ssl);
        if (r != 1) { return hs_blocked(h, r, false); }
        h->stage = 1;
    }
    if (h->stage == 1) {
        for (;;) {
            char c{};
            if (ws->ssl != nullptr) { ERR_clear_error(); }
            const int32_t r = ws->ssl != nullptr ? SSL_read(ws->ssl, &c, 1) : static_cast<int>(::recv(ws->fd, &c, 1, 0));
            if (r <= 0) { return hs_blocked(h, r, false); }
            h->head.push_back(c);
            if (h->head.size() > 8192) { return -1; }
            const size_t n = h->head.size();
            if (n >= 4 && h->head.compare(n - 4, 4, "\r\n\r\n") == 0) { break; }
        }
        char* const key = hdr_get(h->head.c_str(), "Sec-WebSocket-Key");
        if (key == nullptr) { return -1; }
        std::array<char, 29> accept{};
        ws_accept_key(key, accept.data());
        aiml::rt::mem_release(key);
        h->out = std::string("HTTP/1.1 101 Switching Protocols\r\n"
                             "Upgrade: websocket\r\n"
                             "Connection: Upgrade\r\n"
                             "Sec-WebSocket-Accept: ") + accept.data() + "\r\n\r\n";
        h->stage = 2;
    }
    while (h->out_off < h->out.size()) {
        const char* const b = &h->out.data()[h->out_off];
        const int32_t n = static_cast<int>((h->out.size() - h->out_off));
        if (ws->ssl != nullptr) { ERR_clear_error(); }
        const int32_t r = ws->ssl != nullptr ? SSL_write(ws->ssl, b, n) : static_cast<int>(::send(ws->fd, b, n, MSG_NOSIGNAL));
        if (r <= 0) { return hs_blocked(h, r, true); }
        h->out_off += r;
    }
    const int32_t fl = fcntl(ws->fd, F_GETFL, 0);
    static_cast<void>(fcntl(ws->fd, F_SETFL, fl & ~O_NONBLOCK));
    /* A stalled sender must not stop the server.
     *
     * The read path is: `poll(fd, 0)` reports ONE byte, then
     * `ws_read_n` demands the WHOLE frame with a blocking recv.  If the rest never comes
     * (peer killed, line stalled), a single-threaded server waits
     * forever — it then reads no other peer and accepts nothing more.
     * Measured on the cosmos controller 2026-10-18: the log breaks off mid-tick,
     * 13 kB unread in a peer's queue, Send-Q 0 everywhere,
     * `wchan = wait_woken`.
     *
     * This is the PLUG, not the solution: it turns "forever" into
     * "aborted after 10 s".  The solution is an incremental, non-
     * blocking frame reader with a buffer per connection (spec/32_4 §Reading). */
    struct timeval rto; rto.tv_sec = 10; rto.tv_usec = 0;
    static_cast<void>(setsockopt(ws->fd, SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof(rto)));
    return 1;
}

/* Render an accepted peer's address, whatever family it arrived on.
 * A dual-stack listener (spec/32_4 §1.1) hands IPv4 peers over as V4-MAPPED
 * addresses (::ffff:a.b.c.d); those are unwrapped to plain dotted form so that
 * stored IPs, bans and rate-limit keys stay comparable across both stacks. */
static void ws_render_peer_ip(const struct sockaddr* sa, char* out, size_t out_len) {
    if (out != nullptr && out_len != 0) {
        out[0] = '\0';
        if (sa != nullptr) {
            if (sa->sa_family == AF_INET) {
                const auto* const a4 = reinterpret_cast<const struct sockaddr_in*>(sa);
                static_cast<void>(inet_ntop(AF_INET, &a4->sin_addr, out, static_cast<socklen_t>(out_len)));
            } else if (sa->sa_family == AF_INET6) {
                const auto* const a6 = reinterpret_cast<const struct sockaddr_in6*>(sa);
                if (IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr)) {
                    struct in_addr v4{};
                    aiml::rt::mem_copy(&v4, (reinterpret_cast<const uint8_t*>(&a6->sin6_addr)) + 12, 4);
                    static_cast<void>(inet_ntop(AF_INET, &v4, out, static_cast<socklen_t>(out_len)));
                } else {
                    static_cast<void>(inet_ntop(AF_INET6, &a6->sin6_addr, out, static_cast<socklen_t>(out_len)));
                }
            } else {
                // No other case.
            }
        }
    }
}

// Accept new connections, advance pending handshakes, drop failed/expired ones.
// Caller holds p->mtx.
static void ws_pump(const AimlWs* srv, WsPending* p) {
    static const size_t kMaxPendingHandshakes = 64;
    for (;;) {
        struct sockaddr_storage addr{};
        socklen_t len = sizeof(addr);
        const int32_t cfd = ::accept4(srv->fd, reinterpret_cast<sockaddr*>(&addr), &len, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (cfd < 0) { break; }
        if (p->hs.size() >= kMaxPendingHandshakes) { static_cast<void>(::close(cfd)); continue; }
        AimlWs* const c = new AimlWs{cfd, nullptr, nullptr, false, false, {0}};
        ws_render_peer_ip(reinterpret_cast<const struct sockaddr*>(&addr), c->ip, sizeof(c->ip));
        if (srv->ctx != nullptr) {
            c->ssl = SSL_new(srv->ctx);
            bool attached = c->ssl != nullptr;
            if (attached) { attached = SSL_set_fd(c->ssl, cfd) == 1; }
            if (!attached) {
                if (c->ssl != nullptr) { SSL_free(c->ssl); }
                static_cast<void>(::close(cfd)); delete c; continue;
            }
        }
        p->hs.push_back(new WsHs{c, ws_mono_ms() + srv->hs_timeout_ms, srv->ctx != nullptr ? 0 : 1});
    }
    const int64_t now = ws_mono_ms();
    for (size_t i = 0; i < p->hs.size(); ) {
        WsHs* const h = p->hs[i];
        const int32_t r = hs_step(h);
        if (r == 0 && now < h->deadline) { ++i; continue; }
        if (r == 1) { p->ready.push_back(h->ws); }
        else        { ws_free_conn(h->ws); }
        delete h;
        p->hs.erase(p->hs.begin() + i);
    }
}

// 1 = a handshaken client is ready, 0 = timeout, -1 = error. timeout_ms < 0 waits forever.
static int32_t ws_listener_wait(AimlWs* srv, int32_t timeout_ms) {
    if (!srv->is_listener) { return -1; }
    if (srv->pend == nullptr) { srv->pend = new WsPending(); }
    WsPending* const p = srv->pend;
    const int64_t end = timeout_ms < 0 ? INT64_MAX : ws_mono_ms() + timeout_ms;
    std::vector<struct pollfd> fds;
    for (;;) {
        int64_t wait{};
        {
            std::lock_guard<std::mutex> g(p->mtx);
            ws_pump(srv, p);
            if (!p->ready.empty()) { return 1; }
            const int64_t now = ws_mono_ms();
            if (now >= end) { return 0; }
            wait = end - now;
            fds.assign(1, { srv->fd, POLLIN, 0 });
            for (WsHs* h : p->hs) {
                fds.push_back({ h->ws->fd, h->ev, 0 });
                wait = std::min(wait, std::max<int64_t>(h->deadline - now, 0));
            }
        }
        if (::poll(fds.data(), fds.size(), static_cast<int>(std::min<int64_t>(wait, INT32_MAX))) < 0 && aiml::rt::last_error() != EINTR) {
            return -1;
        }
    }
}

static void ws_pending_free(WsPending* p) {
    for (WsHs* h : p->hs) { ws_free_conn(h->ws); delete h; }
    for (AimlWs* c : p->ready) { ws_free_conn(c); }
    delete p;
}

// ══════════════════════════════════════════════════════════════════════════════
// RFC 6455 frame codec
// ══════════════════════════════════════════════════════════════════════════════
//
// Frame layout:
//   [0] FIN(1) RSV(3) Opcode(4)
//   [1] MASK(1) Payload-len(7)   [126→next 2B, 127→next 8B]
//   [mask key 4B if MASK=1]
//   [payload]
//
// Opcodes: 0=continuation, 1=text, 2=binary, 8=close, 9=ping, 0xA=pong

static int32_t ws_send_frame(const AimlWs* ws, uint8_t opcode,
                         const char* data, size_t len, bool masked) {
    std::array<uint8_t, 14> hdr{}; int32_t hl = 0;
    hdr[hl] = 0x80 | opcode; ++hl;          // FIN=1

    const uint8_t mbit = masked ? 0x80 : 0;
    if      (len < 126)   { hdr[hl] = mbit | static_cast<uint8_t>(len); ++hl; }
    else if (len < 65536) { hdr[hl] = mbit | 126; ++hl;
                            hdr[hl] = (len >> 8) & 0xFF; ++hl;
                            hdr[hl] =  len       & 0xFF; ++hl; }
    else                  { hdr[hl] = mbit | 127; ++hl;
                            for (int32_t i = 7; i >= 0; i--) {
                                hdr[hl] = (len >> (i * 8)) & 0xFF; ++hl;
                            } }

    std::array<uint8_t, 4> mk = {};
    if (masked) {
        const uint32_t r = ws_next_mask();
        mk[0] = r; mk[1] = r >> 8; mk[2] = r >> 16; mk[3] = r >> 24;
        hdr[hl] = mk[0]; ++hl; hdr[hl] = mk[1]; ++hl;
        hdr[hl] = mk[2]; ++hl; hdr[hl] = mk[3]; ++hl;
    }

    if (ws_write_n(ws, hdr.data(), hl) < 0) { return -1; }
    if (len == 0) { return 0; }

    if (!masked) { return ws_write_n(ws, data, static_cast<int>(len)) < 0 ? -1 : 0; }

    // Masked: XOR payload in 4 KB chunks, send each chunk immediately
    std::array<char, 4096> chunk{};
    size_t sent = 0;
    while (sent < len) {
        size_t batch = len - sent;
        if (batch > sizeof(chunk)) { batch = sizeof(chunk); }
        for (size_t i = 0; i < batch; i++) {
            chunk[i] = data[sent + i] ^ mk[(sent + i) & 3];
        }
        if (ws_write_n(ws, chunk.data(), static_cast<int>(batch)) < 0) { return -1; }
        sent += batch;
    }
    return 0;
}

// Returns malloc'd payload (caller frees), sets out_opcode and out_len
static char* ws_recv_frame_raw(AimlWs* ws, uint8_t* out_opcode, size_t* out_len) {
    std::array<uint8_t, 2> h2{};
    if (ws_read_n(ws, h2.data(), 2) < 0) { return nullptr; }

    const uint8_t opcode  = h2[0] & 0x0F;
    const bool    masked  = (h2[1] & 0x80) != 0;
    uint64_t plen   = h2[1] & 0x7F;

    if (plen == 126) {
        std::array<uint8_t, 2> e{};
        if (ws_read_n(ws, e.data(), 2) < 0) { return nullptr; }
        plen = (static_cast<uint64_t>(e[0]) << 8) | e[1];
    } else if (plen == 127) {
        std::array<uint8_t, 8> e{};
        if (ws_read_n(ws, e.data(), 8) < 0) { return nullptr; }
        plen = 0;
        for (int32_t i = 0; i < 8; i++) { plen = (plen << 8) | e[i]; }
    } else {
        // No other case.
    }

    // Hard frame-size ceiling (spec/32_4 §6): reject an attacker-declared length BEFORE any
    // allocation.  Without this, plen is client-controlled up to 2^64-1 → malloc(plen+1) wraps
    // (plen=2^64-1 → malloc(0)), (int)plen truncates to -1 (skipping the short-read guard), and
    // the mask-XOR / payload[plen]='\0' then write out of bounds → unauthenticated remote crash
    // (tests/test_ws_oversized_frame.aiml).  64 MiB is above any legitimate single frame (Mirror
    // RPCs ≤ 8 MiB, media/KV blobs) and well below the overflow/truncation danger (< 2^31).
    static const uint64_t WS_MAX_FRAME = static_cast<uint64_t>(64) << 20;
    if (plen > WS_MAX_FRAME) { return nullptr; }

    std::array<uint8_t, 4> mk = {};
    if (masked) {
        if (ws_read_n(ws, mk.data(), 4) < 0) { return nullptr; }
    }

    char* const payload = static_cast<char*>(aiml::rt::mem_alloc(plen + 1));
    if (payload == nullptr) { return nullptr; }

    bool read_failed = false;
    if (plen > 0) { read_failed = ws_read_n(ws, payload, static_cast<int>(plen)) < 0; }
    if (read_failed) {
        aiml::rt::mem_release(payload); return nullptr;
    }

    if (masked) {
        for (size_t i = 0; i < plen; i++) { payload[i] ^= mk[i & 3]; }
    }

    payload[plen] = '\0';
    *out_opcode = opcode;
    *out_len    = static_cast<size_t>(plen);
    return payload;
}

// ══════════════════════════════════════════════════════════════════════════════
// TCP + OpenSSL helpers
// ══════════════════════════════════════════════════════════════════════════════

/* Non-blocking TCP connect with millisecond timeout.
 * Returns connected fd (blocking mode restored) or -1 on failure. */
/* Connect to ONE resolved address with a millisecond timeout. */
static int32_t tcp_connect_addr(const struct addrinfo* ai, int32_t timeout_ms) {
    const int32_t fd = ::socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { return -1; }

    /* Switch to non-blocking so connect() returns immediately */
    const int32_t fl = fcntl(fd, F_GETFL, 0);
    static_cast<void>(fcntl(fd, F_SETFL, fl | O_NONBLOCK));

    const int32_t rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);

    if (rc == 0) {
        /* Immediate success (unlikely but possible for loopback) */
    } else if (aiml::rt::last_error() != EINPROGRESS) {
        static_cast<void>(::close(fd)); return -1;
    } else {
        /* Wait for writable (connection complete) up to timeout_ms */
        fd_set wfds;
        fd_set efds;
        FD_ZERO(&wfds); FD_SET(fd, &wfds);
        FD_ZERO(&efds); FD_SET(fd, &efds);
        struct timeval tv;
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (select(fd + 1, nullptr, &wfds, &efds, &tv) <= 0) {
            static_cast<void>(::close(fd)); return -1;
        }
        int32_t err = 0; socklen_t elen = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0) { err = aiml::rt::last_error(); }
        if (err != 0) { static_cast<void>(::close(fd)); return -1; }
    }

    /* Restore blocking mode for WS handshake read/write */
    static_cast<void>(fcntl(fd, F_SETFL, fl & ~O_NONBLOCK));
    return fd;
}

/* Non-blocking TCP connect with millisecond timeout.
 *
 * spec/32_4 §1.1: EVERY address `getaddrinfo` returns is tried, in the order the
 * resolver gives them.  Stopping at the first one makes a dual-stacked host
 * unreachable whenever its preferred address does not answer — RFC 6724 puts
 * IPv6 first, so a host that publishes an AAAA record but listens only on IPv4
 * fails outright instead of falling back.  The caller's timeout is the budget for
 * the WHOLE call, so it is split across the candidates rather than spent per
 * candidate (a blackholed address must not double the wait the caller asked for).
 */
static int32_t tcp_connect(const char* host, int32_t port, int32_t timeout_ms = 5000) {
    std::array<char, 16> ps{};
    aiml::rt::text_write(ps.data(), sizeof(ps), "%d", port);
    struct addrinfo hints{};
    struct addrinfo *res = nullptr;
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int32_t ret_val = -1;
    if (!(getaddrinfo(host, ps.data(), &hints, &res) != 0) && res != nullptr) {

        int32_t n_addrs = 0;
        for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) { ++n_addrs; }
        int32_t per = (n_addrs > 1 && timeout_ms > 0) ? (timeout_ms / n_addrs) : timeout_ms;
        if (per < 250 && timeout_ms > 0) { per = timeout_ms < 250 ? timeout_ms : 250; }

        int32_t fd = -1;
        for (struct addrinfo* ai = res; ai != nullptr && fd < 0; ai = ai->ai_next) {
            fd = tcp_connect_addr(ai, per);
        }
        freeaddrinfo(res);
        ret_val = fd;
    }
    return ret_val;
}

static std::once_flag g_ws_ssl_once;
static void ws_ssl_init() {
    static_cast<void>(signal(SIGPIPE, SIG_IGN)); // SSL_write has no MSG_NOSIGNAL equivalent
    static_cast<void>(OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS |
                     OPENSSL_INIT_LOAD_CRYPTO_STRINGS, nullptr));
}

// Also ignore SIGPIPE for plain ws:// (early init)
static std::once_flag g_ws_sigpipe_once;
static void ws_ignore_sigpipe() { static_cast<void>(signal(SIGPIPE, SIG_IGN)); }

/* Listening socket for a ws:// / wss:// host.
 *
 * spec/32_4 §1.1: a wildcard bind ("0.0.0.0", "::", "*" or no host) opens ONE
 * dual-stack AF_INET6 socket with IPV6_V6ONLY off, so the server answers on both
 * stacks.  Binding AF_INET only — as this did — means a host that publishes an
 * AAAA record silently refuses every IPv6 client while the DNS keeps advertising
 * the address.  A literal host is resolved with AI_PASSIVE, so "::1" and
 * "127.0.0.1" both work and the family follows the address the caller named.
 * Kernels without IPv6 fall back to the IPv4 candidate rather than failing. */
static int32_t tcp_server_fd(const char* host, int32_t port) {
    const bool wildcard = host == nullptr || *host == 0
                       || aiml::rt::str_compare(host, "0.0.0.0") == 0
                       || aiml::rt::str_compare(host, "::") == 0
                       || aiml::rt::str_compare(host, "*") == 0;

    if (wildcard) {
        const int32_t fd = ::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            int32_t yes = 1;
            int32_t no = 0;
            static_cast<void>(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)));
            static_cast<void>(setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no)));
            struct sockaddr_in6 a6{};
            a6.sin6_family = AF_INET6;
            a6.sin6_addr   = in6addr_any;
            a6.sin6_port   = htons(static_cast<uint16_t>(port));
            bool listening = bind(fd, reinterpret_cast<sockaddr*>(&a6), sizeof(a6)) == 0;
            if (listening) { listening = listen(fd, 128) == 0; }
            if (listening) {
                return fd;
            }
            static_cast<void>(::close(fd));
        }
        /* fall through: no IPv6 in this kernel (or v6only forced) → IPv4 only */
    }

    std::array<char, 16> ps{};
    aiml::rt::text_write(ps.data(), sizeof(ps), "%d", port);
    struct addrinfo hints{};
    struct addrinfo *res = nullptr;
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_PASSIVE;
    if (getaddrinfo(wildcard ? nullptr : host, ps.data(), &hints, &res) != 0 || res == nullptr) { return -1; }
    int32_t fd = -1;
    for (struct addrinfo* ai = res; ai != nullptr && fd < 0; ai = ai->ai_next) {
        const int32_t sfd = ::socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sfd < 0) { continue; }
        int32_t yes = 1;
        static_cast<void>(setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)));
        bool listening = bind(sfd, ai->ai_addr, ai->ai_addrlen) == 0;
        if (listening) { listening = listen(sfd, 128) == 0; }
        if (listening) { fd = sfd; }
        else { static_cast<void>(::close(sfd)); }
    }
    freeaddrinfo(res);
    return fd;
}
}  // namespace

// ══════════════════════════════════════════════════════════════════════════════
// Public API
// ══════════════════════════════════════════════════════════════════════════════

extern "C" void* aiml_ws_connect_to(const char* host, int32_t port, const char* path,
                                    int32_t timeout_ms) {
    std::call_once(g_ws_sigpipe_once, ws_ignore_sigpipe);
    if (timeout_ms <= 0) { timeout_ms = 10000; }
    const int32_t fd = tcp_connect(host, port, timeout_ms);
    if (fd < 0) { return nullptr; }
    AimlWs* const ws = new AimlWs{fd, nullptr, nullptr, false, true};
    if (ws_client_handshake(ws, host, port, path != nullptr ? path : "/", timeout_ms) < 0) {
        static_cast<void>(::close(fd)); delete ws; return nullptr;
    }
    return ws;
}

extern "C" void* aiml_ws_connect(const char* host, int32_t port, const char* path) {
    return aiml_ws_connect_to(host, port, path, 10000);
}

// wss client certificate-verification policy. Default: verify (secure). Seeded
// from AIML_WSS_INSECURE on first use; mirror.tls_insecure(on) overrides at runtime.
// -1 = not yet seeded, 0 = verify, 1 = insecure (dev only).
namespace {
static int32_t g_wss_insecure = -1;
static bool ws_client_insecure() {
    if (g_wss_insecure < 0) {
        const char* const e = getenv("AIML_WSS_INSECURE");
        g_wss_insecure = (e != nullptr && e[0] == '1') ? 1 : 0;
    }
    return g_wss_insecure != 0;
}
}  // namespace
extern "C" void aiml_ws_set_client_insecure(int32_t on) { g_wss_insecure = on != 0 ? 1 : 0; }
// Shared "insecure client TLS" flag — also consumed by the http client so a single
// mirror.tls_insecure(1) / AIML_WSS_INSECURE=1 relaxes verification for both.
extern "C" int32_t aiml_ws_client_insecure() { return ws_client_insecure() ? 1 : 0; }

extern "C" void* aiml_wss_connect_to(const char* host, int32_t port, const char* path,
                                     int32_t timeout_ms) {
    std::call_once(g_ws_ssl_once, ws_ssl_init);
    if (timeout_ms <= 0) { timeout_ms = 10000; }
    const int32_t fd = tcp_connect(host, port, timeout_ms);
    if (fd < 0) { return nullptr; }
    /* SSL_connect() below blocks on a silent peer exactly as the plain handshake
     * did; bound it with the same budget (spec/44_5 §3.3). */
    ws_set_rcv_timeout(fd, timeout_ms);

    SSL_CTX* const ctx = SSL_CTX_new(TLS_client_method());
    if (ctx == nullptr) { static_cast<void>(::close(fd)); return nullptr; }
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1) { SSL_CTX_free(ctx); static_cast<void>(::close(fd)); return nullptr; }
    // Without the system CA store the server certificate fails to verify below.
    static_cast<void>(SSL_CTX_set_default_verify_paths(ctx));
    // Optional private/self-signed CA bundle (e.g. a dev or internal CA).
    const char* const wss_ca = getenv("AIML_WSS_CA");
    bool ca_failed = false;
    if (wss_ca != nullptr && *wss_ca != 0) { ca_failed = SSL_CTX_load_verify_locations(ctx, wss_ca, nullptr) != 1; }
    if (ca_failed) {
        aiml::rt::err_print("[wss] cannot load the CA bundle %s (AIML_WSS_CA)\n", wss_ca);
        SSL_CTX_free(ctx); static_cast<void>(::close(fd)); return nullptr;
    }
    // Verify the server certificate by default (chain + hostname via SSL_set1_host
    // below) → defeats active MITM.  Disable only for local dev with a self-signed
    // cert — via mirror.tls_insecure(1) or AIML_WSS_INSECURE=1 — with a loud warning.
    const bool insecure = ws_client_insecure();
    if (insecure) {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
        aiml::rt::err_print("[wss] WARNING: TLS certificate verification DISABLED (AIML_WSS_INSECURE=1)\n");
    } else {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    }
    SSL* const ssl = SSL_new(ctx);
    if (ssl == nullptr) {
        SSL_CTX_free(ctx); static_cast<void>(::close(fd)); return nullptr;
    }
    bool ready = SSL_set_fd(ssl, fd) == 1;
    if (ready) { ready = SSL_set_tlsext_host_name(ssl, host) == 1; }
    // Enforce hostname match against the cert (SAN/CN) under SSL_VERIFY_PEER.
    // A failed SSL_set1_host would leave the name unchecked: give up instead.
    if (ready && !insecure) {
        SSL_set_hostflags(ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        ready = SSL_set1_host(ssl, host) == 1;
    }

    if (ready) { ready = SSL_connect(ssl) == 1; }
    if (!ready) {
        SSL_free(ssl); SSL_CTX_free(ctx); static_cast<void>(::close(fd)); return nullptr;
    }
    // ctx is no longer needed after connect; free it to save memory
    SSL_CTX_free(ctx);

    AimlWs* const ws = new AimlWs{fd, ssl, nullptr, false, true};
    if (ws_client_handshake(ws, host, port, path != nullptr ? path : "/", timeout_ms) < 0) {
        SSL_free(ssl); static_cast<void>(::close(fd)); delete ws; return nullptr;
    }
    return ws;
}

extern "C" void* aiml_wss_connect(const char* host, int32_t port, const char* path) {
    return aiml_wss_connect_to(host, port, path, 10000);
}

extern "C" void* aiml_ws_server(const char* host, int32_t port) {
    std::call_once(g_ws_sigpipe_once, ws_ignore_sigpipe);
    const int32_t fd = tcp_server_fd(host, port);
    if (fd < 0) { return nullptr; }
    static_cast<void>(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK));
    return new AimlWs{fd, nullptr, nullptr, true, false};
}

extern "C" void* aiml_wss_server(const char* host, int32_t port,
                                  const char* cert, const char* key) {
    std::call_once(g_ws_ssl_once, ws_ssl_init);
    SSL_CTX* const ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == nullptr) { return nullptr; }
    // Same hardened server defaults as the HTTPS server (shared policy in
    // tls_runtime.cpp): min TLS 1.2, no SSLv2/3/TLS1.0/1.1, no compression.
    aiml_tls_harden_server_ctx(ctx);
    // Fail loudly if the cert/key cannot be loaded — otherwise the listener
    // would come up with no usable certificate and every handshake would fail.
    bool loaded = SSL_CTX_use_certificate_chain_file(ctx, cert) > 0;
    if (loaded) { loaded = SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) > 0; }
    if (!loaded) {
        SSL_CTX_free(ctx); return nullptr;
    }

    const int32_t fd = tcp_server_fd(host, port);
    if (fd < 0) { SSL_CTX_free(ctx); return nullptr; }
    static_cast<void>(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK));
    // ctx stored in listener socket; used when accepting clients
    return new AimlWs{fd, nullptr, ctx, true, false};
}

extern "C" void* aiml_ws_accept(void* srv_ptr) {
    if (srv_ptr == nullptr) { return nullptr; }
    AimlWs* const srv = to_ws(srv_ptr);
    if (ws_listener_wait(srv, -1) != 1) { return nullptr; }
    std::lock_guard<std::mutex> g(srv->pend->mtx);
    AimlWs* const c = srv->pend->ready.front();
    srv->pend->ready.pop_front();
    return c;
}

extern "C" int32_t aiml_ws_set_timeout(void* p, int32_t ms) {
    if (p == nullptr) { return -1; }
    AimlWs* const ws = to_ws(p);
    if (ws->is_listener) {
        ws->hs_timeout_ms = ms > 0 ? ms : 5000;
        return 0;
    }
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    if (ms < 0) { tv = { 0, 0 }; }
    if (setsockopt(ws->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) { return -1; }
    if (setsockopt(ws->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) { return -1; }
    return 0;
}

// Peer IP (dotted) of a client returned by aiml_ws_accept; "" if unknown.
extern "C" const char* aiml_ws_peer_ip(void* p) {
    if (p == nullptr) { return ""; }
    AimlWs* const ws = to_ws(p);
    return ws->ip;
}

extern "C" int32_t aiml_ws_send(void* p, const char* text) {
    if (p == nullptr || text == nullptr) { return -1; }
    AimlWs* const ws = to_ws(p);
    return ws_send_frame(ws, 0x1, text, aiml::rt::str_length(text), ws->is_client_side);
}

namespace {
struct AimlBuf { int32_t size; int32_t cap; int32_t rIdx; int32_t wIdx; char* data; };
}  // namespace

extern "C" int32_t aiml_ws_send_binary(void* p, void* buf_ptr) {
    if (p == nullptr || buf_ptr == nullptr) { return -1; }
    AimlWs*  const ws  = to_ws(p);
    AimlBuf* const buf = static_cast<AimlBuf*>(buf_ptr);
    if (buf->data == nullptr || buf->wIdx <= 0) { return 0; }
    return ws_send_frame(ws, 0x2, buf->data, static_cast<size_t>(buf->wIdx), ws->is_client_side);
}

extern "C" char* aiml_ws_recv(void* p) {
    if (p == nullptr) { return nullptr; }
    AimlWs* const ws = to_ws(p);
    while (true) {
        uint8_t opcode{}; size_t len{};
        char* const payload = ws_recv_frame_raw(ws, &opcode, &len);
        if (payload == nullptr) { return nullptr; }
        switch (opcode) {
            case 0x0:  // continuation
            case 0x1:  // text
            case 0x2: {  // binary — refcounted AIML string, like the wasm path
                char* const out = aiml_str_alloc(len);
                aiml::rt::mem_copy(out, payload, len);
                aiml::rt::mem_release(payload);
                return out;
            }
            case 0x8:  // close — echo close frame, return null
                static_cast<void>(ws_send_frame(ws, 0x8, "", 0, ws->is_client_side));
                aiml::rt::mem_release(payload); return nullptr;
            case 0x9:  // ping → auto-pong
                static_cast<void>(ws_send_frame(ws, 0xA, payload, len, ws->is_client_side));
                aiml::rt::mem_release(payload); break;   // the frame is handled: read the next one
            case 0xA:  // pong — discard
                aiml::rt::mem_release(payload); break;   // the frame is handled: read the next one
            default:
                aiml::rt::mem_release(payload); return nullptr;
        }
    }
}

// ── Raw binary I/O (for mirror transport) ────────────────────────────────────

extern "C" int32_t aiml_ws_send_raw(void* p, const void* data, int32_t len) {
    if (p == nullptr || data == nullptr || len <= 0) { return -1; }
    AimlWs* const ws = to_ws(p);
    return ws_send_frame(ws, 0x2, static_cast<const char*>(data), static_cast<size_t>(len), ws->is_client_side);
}

extern "C" void* aiml_ws_recv_raw(void* p, int32_t* out_len) {
    if (p == nullptr) { return nullptr; }
    if (out_len != nullptr) { *out_len = 0; }
    AimlWs* const ws = to_ws(p);
    while (true) {
        uint8_t opcode{}; size_t len{};
        char* const payload = ws_recv_frame_raw(ws, &opcode, &len);
        if (payload == nullptr) { return nullptr; }
        switch (opcode) {
            case 0x0:  // continuation
            case 0x1:  // text
            case 0x2:  // binary
                if (out_len != nullptr) { *out_len = static_cast<int32_t>(len); }
                return payload;
            case 0x8:  // close
                static_cast<void>(ws_send_frame(ws, 0x8, "", 0, ws->is_client_side));
                ws_err(ws, "peer sent close", 0);
                aiml::rt::mem_release(payload); return nullptr;
            case 0x9:  // ping → auto-pong
                static_cast<void>(ws_send_frame(ws, 0xA, payload, len, ws->is_client_side));
                aiml::rt::mem_release(payload); break;   // the frame is handled: read the next one
            case 0xA:  // pong — discard
                aiml::rt::mem_release(payload); break;   // the frame is handled: read the next one
            default:
                ws_err(ws, "unknown websocket opcode", 0);
                aiml::rt::mem_release(payload); return nullptr;
        }
    }
}

// ── Binary receive into a caller-owned AIML buffer ───────────────────────────
// dst is an AIML buffer { i32 size, cap, rIdx, wIdx; i8* data }.  Copies the
// next data frame into dst->data (bounded by dst->cap), sets size/wIdx = len and
// rIdx = 0 so a following seek(0)+read works.  Returns bytes received, 0 on a
// clean close, -1 on error, -2 if the frame exceeded dst capacity (dst is filled
// to cap, the remainder dropped).  One copy (frame → dst); no whole-payload
// juggling — callers stream fixed-size chunks through a reused buffer.
extern "C" int32_t aiml_ws_recv_binary(void* conn, void* dst_buf) {
    if (conn == nullptr || dst_buf == nullptr) { return -1; }
    AimlBuf* const dst = static_cast<AimlBuf*>(dst_buf);
    if (dst->data == nullptr || dst->cap <= 0) { return -1; }
    int32_t len = 0;
    void* const payload = aiml_ws_recv_raw(conn, &len);
    if (payload == nullptr) { return 0; }                       // close / error
    int32_t n = len;
    int32_t rc = len;
    if (n > dst->cap) { n = dst->cap; rc = -2; }
    aiml::rt::mem_copy(dst->data, payload, static_cast<size_t>(n));
    aiml::rt::mem_release(payload);
    dst->size = n; dst->wIdx = n; dst->rIdx = 0;
    return rc;
}

// ── Binary receive APPENDED at the buffer's write index ──────────────────────
// Like aiml_ws_recv_binary but copies the frame at dst->wIdx (not offset 0) and
// advances wIdx/size — so a client can reassemble N chunk frames into one buffer
// (alloc once, recv_append N times).  Returns bytes received, 0 on close, -1 err,
// -2 if the frame would overflow (appended up to capacity, remainder dropped).
extern "C" int32_t aiml_ws_recv_append(void* conn, void* dst_buf) {
    if (conn == nullptr || dst_buf == nullptr) { return -1; }
    AimlBuf* const dst = static_cast<AimlBuf*>(dst_buf);
    if (dst->data == nullptr || dst->cap <= 0) { return -1; }
    int32_t len = 0;
    void* const payload = aiml_ws_recv_raw(conn, &len);
    if (payload == nullptr) { return 0; }
    int32_t pos = dst->wIdx;
    if (pos < 0) { pos = 0; }
    int32_t n = len;
    int32_t rc = len;
    if (pos + n > dst->cap) { n = dst->cap - pos; rc = -2; }
    if (n > 0) { aiml::rt::mem_copy(&dst->data[pos], payload, static_cast<size_t>(n)); }
    aiml::rt::mem_release(payload);
    dst->wIdx = pos + n;
    dst->size = dst->wIdx;
    return rc;
}

// ── Zero-copy send of a KV blob straight from the mmap'd WAL to the socket ────
// No intermediate AIML buffer: resolves the blob's pointer in the mmap region
// and streams it as one binary frame (mmap page → socket, no userspace copy).
// Returns bytes sent, 0 if the key is absent/empty, -1 on error.
extern "C" int32_t aiml_ws_send_kv_blob(void* conn, void* kv, const char* key) {
    if (conn == nullptr || kv == nullptr || key == nullptr) { return -1; }
    int32_t sz = 0;
    void* const ptr = aiml_db_kv_get_blob(kv, key, &sz);
    if (ptr == nullptr || sz <= 0) { return 0; }
    return aiml_ws_send_raw(conn, ptr, sz);
}

extern "C" int32_t aiml_ws_ping(void* p) {
    if (p == nullptr) { return -1; }
    AimlWs* const ws = to_ws(p);
    return ws_send_frame(ws, 0x9, "", 0, ws->is_client_side);
}

extern "C" int32_t aiml_ws_close(void* p) {
    if (p == nullptr) { return -1; }
    AimlWs* const ws = to_ws(p);
    if (!ws->is_listener) {
        static_cast<void>(ws_send_frame(ws, 0x8, "\x03\xE8", 2, ws->is_client_side));
    } // close code 1000
    if (ws->pend != nullptr) { ws_pending_free(ws->pend); }
    if (ws->ssl != nullptr) { static_cast<void>(SSL_shutdown(ws->ssl)); SSL_free(ws->ssl); }
    if (ws->ctx != nullptr) { SSL_CTX_free(ws->ctx); }
    static_cast<void>(::close(ws->fd));
    delete ws;
    return 0;
}

extern "C" int32_t aiml_ws_fd(void* p) {
    return p != nullptr ? to_ws(p)->fd : -1;
}

extern "C" int32_t aiml_ws_poll(void* p, int32_t timeout_ms) {
    if (p == nullptr) { return -1; }
    AimlWs* const ws = to_ws(p);
    // Check TLS internal buffer first (data already decrypted but not yet read)
    if (ws->ssl != nullptr) {
        if (SSL_pending(ws->ssl) > 0) { return 1; }
    }
    // poll(2) is NOT resumed by SA_RESTART (see the note on
    // aiml_sys_catch_signals): every signal in the process came out here as -1,
    // and the mirror threw away a healthy peer for it (spec/44_5 §8).
    // A fixed target time, so that a signal does not extend the promised waiting time
    // (with timeout_ms <= 0 there is nothing to compute).
    struct timespec t0;
    if (timeout_ms > 0) { static_cast<void>(clock_gettime(CLOCK_MONOTONIC, &t0)); }
    int32_t rest = timeout_ms;
    for (;;) {
        struct pollfd pfd = { ws->fd, POLLIN, 0 };
        aiml::rt::set_last_error(0);
        const int32_t r = ::poll(&pfd, 1, rest);
        if (r > 0) { return 1; }
        if (r == 0) { return 0; }
        if (aiml::rt::last_error() != EINTR) { ws_err(ws, "poll failed", aiml::rt::last_error()); return -1; }
        if (timeout_ms > 0) {                     // signal, not loss
            struct timespec t1;
            static_cast<void>(clock_gettime(CLOCK_MONOTONIC, &t1));
            const intptr_t weg = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
            rest = static_cast<int>((timeout_ms - weg));
            if (rest <= 0) { return 0; }
        }
    }
}

/* Poll a WS listener socket for a pending accept()-able connection.
 * Returns 1 if a client is waiting, 0 if timeout, -1 on error. */
extern "C" int32_t aiml_ws_poll_listener(void* srv_ptr, int32_t timeout_ms) {
    if (srv_ptr == nullptr) { return -1; }
    return ws_listener_wait(to_ws(srv_ptr), timeout_ms);
}

#endif // __EMSCRIPTEN__
