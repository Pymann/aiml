#include <array>
#include "http_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ascii_ctype.h"  // ASCII character classes (OC-0372)
#include <sys/socket.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <cassert>
#include <string>
#include <vector>
#include <sstream>
#include <algorithm>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>   // X509_CHECK_FLAG_* for strict hostname verification
#include "ws_runtime.h"       // aiml_ws_client_insecure — shared client-TLS toggle
#include <openssl/err.h>
#include "identity_runtime.h"   // aiml_x509_pem_of / aiml_x509_peer_map (req.peer_cert)
#include "tls_runtime.h"   // aiml_tls_harden_server_ctx / aiml_tls_require_client_cert (shared policy)
#include <mutex>
#include <atomic>
#include <unordered_map>
#include <ctime>
#include <ctime>              // time() — request read deadline (slowloris defence)
#include <poll.h>
#include <chrono>
#include "string_runtime.h"   // aiml_str_dup: refcounted copy (AIML decref frees it, no leak)
#include "checked_alloc.h"

/* ────────────────────────────────────────────────────────────────
 * Helpers
 * ──────────────────────────────────────────────────────────────── */

namespace {
static char* xstrdup(const char* s) { return s != nullptr ? aiml::rt::str_duplicate(s) : nullptr; }

static std::string str_tolower(const std::string& s) {
    std::string r = s;
    std::transform(r.begin(), r.end(), r.begin(), &aiml::ascii_tolower);
    return r;
}

// URL-decode a single string (replaces %XX and + in query)
static std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            uint32_t v = 0;
            if (aiml::rt::text_scan(s.substr(i+1,2).c_str(), "%2x", &v) == 1) {
                out += static_cast<char>(v);
                i += 2;
            } else {
                out += s[i];   // not a valid escape: keep the '%' as it is
            }
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}
}  // namespace

static int32_t send_all_fd(int32_t fd, void* ssl, const char* buf, int32_t len) {
    int32_t sent = 0;
    while (sent < len) {
        int32_t n{};
        if (ssl != nullptr) {
            n = SSL_write(static_cast<SSL*>(ssl), &buf[sent], len - sent);
            if (n <= 0) { return -1; }
        } else {
            n = static_cast<int>(::send(fd, &buf[sent],
                                        static_cast<size_t>(len - sent), MSG_NOSIGNAL));
            if (n <= 0) { return -1; }
        }
        sent += n;
    }
    return sent;
}

namespace {
static int32_t recv_line(int32_t fd, void* ssl, char* buf, int32_t max) {
    int32_t i = 0;
    while (i < max - 1) {
        char c{};
        int32_t n{};
        if (ssl != nullptr) { n = SSL_read(static_cast<SSL*>(ssl), &c, 1); }
        else     { n = static_cast<int>(::recv(fd, &c, 1, 0)); }
        if (n <= 0) { break; }
        if (c == '\n') { buf[i] = '\n'; ++i; break; }
        buf[i] = c; ++i;
    }
    buf[i] = '\0';
    return i;
}

static int32_t recv_n(int32_t fd, void* ssl, char* buf, int32_t n) {
    int32_t got = 0;
    int32_t ret_val{};
    bool ret_found = false;
    while (got < n) {
        int32_t r{};
        if (ssl != nullptr) { r = SSL_read(static_cast<SSL*>(ssl), &buf[got], n - got); }
        else     { r = static_cast<int>(::recv(fd, &buf[got], static_cast<size_t>(n - got), 0)); }
        if (r <= 0) { ret_val = got; ret_found = true; break; }
        got += r;
    }
    if (!ret_found) {
        ret_val = got;
    }
    return ret_val;
}
}  // namespace

/* AimlHttpMap (aiml_http_map_new/put/get/len/free) lives in http_map.cpp — a
 * portable translation unit so the WASM runtime (no HTTP server) can still link
 * sys.env, which returns one of these maps. */

/* ────────────────────────────────────────────────────────────────
 * URL parsing
 * ──────────────────────────────────────────────────────────────── */

extern "C" AimlUrl* aiml_url_parse(const char* raw) {
    if (raw == nullptr) { return nullptr; }
    AimlUrl* const u = static_cast<AimlUrl*>(aiml_xcalloc(1, sizeof(AimlUrl)));
    u->get_param = aiml_http_map_new();

    std::string s(raw);

    // Extract fragment
    const size_t frag = s.find('#');
    if (frag != std::string::npos) {
        u->fragment = xstrdup(s.substr(frag + 1).c_str());
        s = s.substr(0, frag);
    }

    // Extract query string
    const size_t qpos = s.find('?');
    if (qpos != std::string::npos) {
        std::string query = s.substr(qpos + 1);
        s = s.substr(0, qpos);
        // parse key=value pairs
        std::istringstream ss(query);
        std::string token;
        while (std::getline(ss, token, '&')) {
            const size_t eq = token.find('=');
            std::string k = url_decode(eq == std::string::npos ? token : token.substr(0, eq));
            std::string v = eq == std::string::npos ? "" : url_decode(token.substr(eq + 1));
            aiml_http_map_put(u->get_param, k.c_str(), v.c_str());
        }
    }

    // Extract scheme
    const size_t scheme_end = s.find("://");
    if (scheme_end != std::string::npos) {
        u->protocol = xstrdup(s.substr(0, scheme_end).c_str());
        s = s.substr(scheme_end + 3);
    } else {
        // relative or protocol-less
        u->path = xstrdup(s.c_str());
        return u;
    }

    // Extract path (after first /)
    const size_t slash = s.find('/');
    std::string authority;
    if (slash != std::string::npos) {
        u->path     = xstrdup(s.substr(slash).c_str());
        authority   = s.substr(0, slash);
    } else {
        u->path     = xstrdup("/");
        authority   = s;
    }

    // Extract credentials (user:pass@)
    const size_t at = authority.find('@');
    if (at != std::string::npos) {
        std::string creds = authority.substr(0, at);
        authority = authority.substr(at + 1);
        AimlUrlCredential* const c = static_cast<AimlUrlCredential*>(aiml::rt::mem_alloc_zeroed(1, sizeof(AimlUrlCredential)));
        const size_t colon = creds.find(':');
        if (colon != std::string::npos) {
            c->user = xstrdup(creds.substr(0, colon).c_str());
            c->pass = xstrdup(creds.substr(colon + 1).c_str());
        } else {
            c->user = xstrdup(creds.c_str());
        }
        u->credential = c;
    }

    // Extract port
    const size_t colon = authority.find(':');
    if (colon != std::string::npos) {
        u->port = atoi(authority.substr(colon + 1).c_str());
        u->host = xstrdup(authority.substr(0, colon).c_str());
    } else {
        u->host = xstrdup(authority.c_str());
        // Default ports
        if (u->protocol != nullptr && aiml::rt::str_compare(u->protocol, "https") == 0) { u->port = 443; }
        else if (u->protocol != nullptr && aiml::rt::str_compare(u->protocol, "http") == 0) { u->port = 80; } else {
            // No other case.
        }
    }

    return u;
}

// Frees an AimlUrl and all its heap fields (protocol/host/path/fragment, the query-param map,
// and the optional credential).  Ownership: aiml_http_client_new / aiml_http_new_request TAKE the
// url pointer, so aiml_http_client_free releases it through here — callers that parse a url and
// hand it to a client must NOT free it themselves (single owner).  Null-safe.
extern "C" void aiml_url_free(AimlUrl* u) {
    if (u == nullptr) { return; }
    aiml::rt::mem_release(u->protocol);
    aiml::rt::mem_release(u->host);
    aiml::rt::mem_release(u->path);
    aiml::rt::mem_release(u->fragment);
    aiml_http_map_free(u->get_param);
    if (u->credential != nullptr) {
        AimlUrlCredential* const c = static_cast<AimlUrlCredential*>(u->credential);
        aiml::rt::mem_release(c->user);
        aiml::rt::mem_release(c->pass);
        aiml::rt::mem_release(c);
    }
    aiml::rt::mem_release(u);
}

extern "C" char* aiml_url_to_string(const AimlUrl* u) {
    if (u == nullptr) { return xstrdup(""); }
    std::string s;
    if (u->protocol != nullptr) { s += u->protocol; s += "://"; }
    if (u->credential != nullptr) {
        AimlUrlCredential* const c = static_cast<AimlUrlCredential*>(u->credential);
        if (c->user != nullptr) { s += c->user; }
        if (c->pass != nullptr) { s += ':'; s += c->pass; }
        s += '@';
    }
    if (u->host != nullptr) { s += u->host; }
    if (u->port != 0 && u->port != 80 && u->port != 443) {
        s += ':'; s += std::to_string(u->port);
    }
    if (u->path != nullptr) { s += u->path; }
    // append query params
    if (u->get_param != nullptr && u->get_param->size > 0) {
        bool first = true;
        for (int32_t i = 0; i < u->get_param->capacity; ++i) {
            if (u->get_param->occupied[i] == 0) { continue; }
            s += first ? '?' : '&';
            first = false;
            s += u->get_param->keys[i];
            s += '=';
            s += u->get_param->values[i];
        }
    }
    if (u->fragment != nullptr) { s += '#'; s += u->fragment; }
    return xstrdup(s.c_str());
}

extern "C" int8_t aiml_url_is_https(const AimlUrl* u) {
    return u != nullptr && u->protocol != nullptr && aiml::rt::str_compare(u->protocol, "https") == 0;
}

extern "C" char*    aiml_url_protocol(const AimlUrl* u)   { return u != nullptr ? u->protocol : nullptr; }
extern "C" char*    aiml_url_host(const AimlUrl* u)        { return u != nullptr ? u->host : nullptr; }
extern "C" char*    aiml_url_path(const AimlUrl* u)        { return u != nullptr ? u->path : nullptr; }
extern "C" char*    aiml_url_fragment(const AimlUrl* u)    { return u != nullptr ? u->fragment : nullptr; }
extern "C" int32_t  aiml_url_port(const AimlUrl* u)        { return u != nullptr ? u->port : 0; }
extern "C" void*    aiml_url_get_param(const AimlUrl* u)   { return u != nullptr ? u->get_param : nullptr; }
extern "C" void*    aiml_url_credential(const AimlUrl* u)  { return u != nullptr ? u->credential : nullptr; }

// ── memV3 (spec/61 §4/§5) views of the request/url string tables ────────────
// The parser keeps params/query/cookies in an AimlHttpMap (open addressing,
// libc-strdup'd strings, no [rc][pad] header) and url parts as libc strings.
// Under memV3 an AIML map<string:string> is a refcounted HANDLE with
// aiml-managed strings, and a string local is managed too: handing out the raw
// table makes the caller's incref/drop touch 8 bytes before the block (heap
// corruption, valgrind "Invalid write"). These helpers build the managed form —
// same approach as sys.env (mem_runtime.cpp).

// Fresh map<string:string> handle (rc=1, dense store) copying an AimlHttpMap.
extern "C" void* aiml_http_map_to_handle(void* src_ptr) {
    void* const handle = aiml_map_handle_new();
    if (handle == nullptr) { return handle; }
    AimlHttpMap* const dst = static_cast<AimlHttpMap*>(handle);   // AimlHttpMap == AimlMapRaw layout
    AimlHttpMap* const src = static_cast<AimlHttpMap*>(src_ptr);
    if (src == nullptr || src->size <= 0 || src->keys == nullptr) { return handle; }
    const int32_t n = src->size;
    dst->keys     = static_cast<char**>(aiml::rt::mem_alloc_zeroed(static_cast<size_t>(n), sizeof(char*)));
    dst->values   = static_cast<char**>(aiml::rt::mem_alloc_zeroed(static_cast<size_t>(n), sizeof(char*)));
    dst->occupied = nullptr;                                 // dense store
    dst->capacity = n;
    if (dst->keys == nullptr || dst->values == nullptr) { dst->size = 0; return handle; }
    int32_t idx = 0;
    for (int32_t i = 0; i < src->capacity && idx < n; ++i) {
        const bool used = src->occupied != nullptr ? src->occupied[i] != 0 : i < src->size;
        if (!used || src->keys[i] == nullptr) { continue; }
        dst->keys[idx]   = aiml_str_dup(src->keys[i]);
        dst->values[idx] = aiml_str_dup(src->values[i] != nullptr ? src->values[i] : "");
        ++idx;
    }
    dst->size = idx;
    return handle;
}

// Managed copy of a libc string; nullptr stays nullptr (absent stays null).
extern "C" char* aiml_http_str_managed(const char* s) {
    return s != nullptr ? aiml_str_dup(s) : nullptr;
}

// Managed copy of a freshly malloc'd libc string, which is freed (adopted).
extern "C" char* aiml_http_str_adopt(char* s) {
    if (s == nullptr) { return nullptr; }
    char* const managed = aiml_str_dup(s);
    aiml::rt::mem_release(s);
    return managed;
}
extern "C" char*    aiml_url_cred_user(const AimlUrlCredential* c) { return c != nullptr ? c->user : nullptr; }
extern "C" char*    aiml_url_cred_pass(const AimlUrlCredential* c) { return c != nullptr ? c->pass : nullptr; }

/* ────────────────────────────────────────────────────────────────
 * HTTP/1.1 client helpers
 * ──────────────────────────────────────────────────────────────── */

namespace {
static int32_t tcp_connect(const char* host, int32_t port, int32_t timeout_ms) {
    std::array<char, 16> port_str{};
    aiml::rt::text_write(port_str.data(), sizeof(port_str), "%d", port);
    struct addrinfo hints{};
    struct addrinfo *res{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int32_t ret_val = -1;
    if (!(getaddrinfo(host, port_str.data(), &hints, &res) != 0)) {
        int32_t fd = -1;
        for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
            fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
            if (fd < 0) { continue; }
            if (timeout_ms > 0) {
                // non-blocking connect with timeout
                static_cast<void>(fcntl(fd, F_SETFL, O_NONBLOCK));
                if ((::connect(fd, p->ai_addr, p->ai_addrlen) != 0) && (aiml::rt::last_error() != EINPROGRESS)) {
                    static_cast<void>(::close(fd)); fd = -1; continue;
                }
                struct timeval tv;
                tv.tv_sec  = timeout_ms / 1000;
                tv.tv_usec = (timeout_ms % 1000) * 1000;
                fd_set fds; FD_ZERO(&fds); FD_SET(fd, &fds);
                if (select(fd + 1, nullptr, &fds, nullptr, &tv) <= 0) {
                    static_cast<void>(::close(fd)); fd = -1; continue;
                }
                // Writable also means "the connect FAILED" (refused, unreachable):
                // only SO_ERROR == 0 is a connection.  Without this check a refused
                // port produced an empty answer that read as HTTP 200.
                int32_t soerr = 0; socklen_t soerr_len = sizeof(soerr);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &soerr_len) != 0 || soerr != 0) {
                    static_cast<void>(::close(fd)); fd = -1; continue;
                }
                static_cast<void>(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK));
            } else {
                if (::connect(fd, p->ai_addr, p->ai_addrlen) < 0) {
                    static_cast<void>(::close(fd)); fd = -1; continue;
                }
            }
            break;
        }
        freeaddrinfo(res);
        ret_val = fd;
    }
    return ret_val;
}

/* ────────────────────────────────────────────────────────────────
 * HTTP/1.1 client (spec/32_2 §2.3a): proxy from the environment, redirects,
 * a 2xx body streamed into a file.  One exchange per connection
 * (`Connection: close`).
 * ──────────────────────────────────────────────────────────────── */


// Why the last client request on this thread got no answer ("" = it did).
static thread_local std::string g_http_client_error;

static void client_fail(const std::string& why) { g_http_client_error = why; }

// Where one request goes.
struct HttpTarget {
    bool        tls = false;
    std::string host;
    int32_t         port = 80;
    bool        explicit_port = false;
    std::string target = "/";      // origin-form: path + query
    std::string user;
    std::string pass;        // userinfo (used for proxy URLs only)
};

static HttpTarget target_of(const AimlUrl* u) {
    HttpTarget t;
    t.tls  = u->protocol != nullptr && aiml::rt::str_compare(u->protocol, "https") == 0;
    t.host = u->host != nullptr ? u->host : "";
    t.explicit_port = u->port != 0;
    t.port = u->port != 0 ? u->port : (t.tls ? 443 : 80);
    t.target = (u->path != nullptr && *u->path != 0) ? u->path : "/";
    if (u->get_param != nullptr && u->get_param->size > 0) {
        bool first = true;
        for (int32_t i = 0; i < u->get_param->capacity; ++i) {
            if (u->get_param->occupied[i] == 0) { continue; }
            t.target += first ? '?' : '&';
            first = false;
            t.target += u->get_param->keys[i];
            t.target += '=';
            t.target += u->get_param->values[i];
        }
    }
    return t;
}

static std::string host_header(const HttpTarget& t) {
    const bool dflt = (t.tls && t.port == 443) || (!t.tls && t.port == 80);
    return dflt ? t.host : t.host + ":" + std::to_string(t.port);
}

static std::string origin_of(const HttpTarget& t) {
    return std::string(t.tls ? "https://" : "http://") + host_header(t);
}

// "scheme://[user[:pass]@]host[:port][/path[?query]]" → t.  false = not an absolute http(s) URL.
static bool parse_absolute(const std::string& text, HttpTarget& t) {
    const size_t sep = text.find("://");
    if (sep == std::string::npos) { return false; }
    std::string scheme = str_tolower(text.substr(0, sep));
    if (scheme != "http" && scheme != "https") { return false; }
    t = HttpTarget();
    t.tls = scheme == "https";
    std::string rest = text.substr(sep + 3);
    const size_t slash = rest.find_first_of("/?#");
    std::string auth = rest.substr(0, slash);
    std::string tail = slash == std::string::npos ? "/" : rest.substr(slash);
    tail = tail.substr(0, tail.find('#'));
    if (tail.empty() || tail[0] == '?') { tail = "/" + tail; }
    t.target = tail;
    const size_t at = auth.rfind('@');
    if (at != std::string::npos) {
        std::string info = auth.substr(0, at);
        auth = auth.substr(at + 1);
        const size_t colon = info.find(':');
        t.user = url_decode(info.substr(0, colon));
        t.pass = colon == std::string::npos ? "" : url_decode(info.substr(colon + 1));
    }
    t.port = t.tls ? 443 : 80;
    std::string port_text;
    if (!auth.empty() && auth[0] == '[') {                 // [v6]:port
        const size_t close = auth.find(']');
        if (close == std::string::npos) { return false; }
        t.host = auth.substr(1, close - 1);
        if (close + 1 < auth.size() && auth[close + 1] == ':') { port_text = auth.substr(close + 2); }
    } else {
        const size_t colon = auth.rfind(':');
        t.host = auth.substr(0, colon);
        if (colon != std::string::npos) { port_text = auth.substr(colon + 1); }
    }
    if (!port_text.empty()) {
        t.port = atoi(port_text.c_str());
        t.explicit_port = true;
    }
    return !t.host.empty() && t.port > 0 && t.port < 65536;
}

/* ── proxy selection (spec/32_5 §6.1, the environment part) ────────────── */

struct ProxyChoice {
    bool        use = false;
    std::string host;
    int32_t         port = 0;
    std::string auth;      // "Basic …" or ""
};

static std::string env_first(const char* upper, const char* lower) {
    const char* v = getenv(upper);
    if (v == nullptr || *v == 0) { v = getenv(lower); }
    return v != nullptr ? std::string(v) : std::string();
}

static std::string base64_of(const std::string& in) {
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t n = (static_cast<uint32_t>(static_cast<uint8_t>(in[i])) << 16) | (static_cast<uint32_t>(static_cast<uint8_t>(in[i + 1])) << 8) | static_cast<uint8_t>(in[i + 2]);
        out += tbl[(n >> 18) & 63]; out += tbl[(n >> 12) & 63];
        out += tbl[(n >> 6) & 63];  out += tbl[n & 63];
    }
    const size_t left = in.size() - i;
    if (left > 0) {
        uint32_t n = static_cast<uint32_t>(static_cast<uint8_t>(in[i])) << 16;
        if (left == 2) { n |= static_cast<uint32_t>(static_cast<uint8_t>(in[i + 1])) << 8; }
        out += tbl[(n >> 18) & 63]; out += tbl[(n >> 12) & 63];
        out += left == 2 ? tbl[(n >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

static std::string trimmed(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t");
    std::string ret_val = "";
    if (a != std::string::npos) {
        const size_t b = s.find_last_not_of(" \t");
        ret_val = s.substr(a, b - a + 1);
    }
    return ret_val;
}

// One NO_PROXY entry: "*", "example.com" (also its subdomains), ".example.com",
// "*.example.com", an IP, an IPv4 CIDR "10.0.0.0/8", each optionally ":port".
static bool no_proxy_entry_matches(const std::string& raw, const std::string& host, int32_t port) {
    std::string e = str_tolower(trimmed(raw));
    if (e.empty()) { return false; }
    if (e == "*") { return true; }
    if (e[0] == '[') {                                      // [v6] or [v6]:port
        const size_t close = e.find(']');
        if (close == std::string::npos) { return false; }
        if (close + 1 < e.size() && e[close + 1] == ':' && atoi(&e.c_str()[close + 2]) != port) { return false; }
        e = e.substr(1, close - 1);
    } else if (std::count(e.begin(), e.end(), ':') == 1) {  // host:port (a bare v6 has more colons)
        const size_t colon = e.find(':');
        if (atoi(&e.c_str()[colon + 1]) != port) { return false; }
        e = e.substr(0, colon);
    } else {
        // No other case.
    }
    std::string h = str_tolower(host);
    const size_t slash = e.find('/');
    if (slash != std::string::npos) {                       // IPv4 CIDR
        struct in_addr net{};
        struct in_addr ip{};
        if (inet_pton(AF_INET, e.substr(0, slash).c_str(), &net) != 1) { return false; }
        if (inet_pton(AF_INET, h.c_str(), &ip) != 1) { return false; }
        const int32_t bits = std::min(32, std::max(0, atoi(&e.c_str()[slash + 1])));
        const uint32_t mask = bits == 0 ? 0U : ~0U << (32 - bits);
        return (ntohl(net.s_addr) & mask) == (ntohl(ip.s_addr) & mask);
    }
    if (e.rfind("*.", 0) == 0) { e = e.substr(1); }             // "*.x" → ".x"
    const bool suffix = h.size() > e.size() && h.compare(h.size() - e.size(), e.size(), e) == 0;
    if (e[0] == '.') { return suffix; }
    return h == e || (suffix && h[h.size() - e.size() - 1] == '.');
}

static bool no_proxy_matches(const std::string& list, const std::string& host, int32_t port) {
    std::stringstream ss(list);
    std::string entry;
    bool ret_val{};
    bool ret_found = false;
    while (std::getline(ss, entry, ',')) {
        if (no_proxy_entry_matches(entry, host, port)) { ret_val = true; ret_found = true; break; }
    }
    if (!ret_found) {
        ret_val = false;
    }
    return ret_val;
}

// The proxy for `t` from the client's setting:
//   NULL/"" → HTTPS_PROXY / HTTP_PROXY (by scheme), else ALL_PROXY; NO_PROXY exempts
//   "direct" → none;  any other text → exactly that proxy (the caller chose it)
// false = the setting is unusable (g_http_client_error says why).
static bool choose_proxy(const HttpTarget& t, const char* setting, ProxyChoice& out) {
    out = ProxyChoice();
    std::string spec = setting != nullptr ? setting : "";
    if (spec == "direct") { return true; }
    if (spec.empty()) {
        spec = t.tls ? env_first("HTTPS_PROXY", "https_proxy") : env_first("HTTP_PROXY", "http_proxy");
        if (spec.empty()) { spec = env_first("ALL_PROXY", "all_proxy"); }
        bool direct = spec.empty();
        if (!direct) { direct = no_proxy_matches(env_first("NO_PROXY", "no_proxy"), t.host, t.port); }
        if (direct) { return true; }
    }
    if (spec.find("://") == std::string::npos) { spec = "http://" + spec; }
    HttpTarget p;
    // the setting may carry credentials: never quote it in an error
    if (!parse_absolute(spec, p)) { client_fail("unusable proxy setting"); return false; }
    if (p.tls) { client_fail("an https:// proxy is not supported (spec/32_5 §3.5)"); return false; }
    out.use  = true;
    out.host = p.host;
    out.port = p.explicit_port ? p.port : 1080;             // curl's default proxy port
    if (!p.user.empty()) { out.auth = "Basic " + base64_of(p.user + ":" + p.pass); }
    return true;
}

/* ── one connection ──────────────────────────────────────────────────── */

struct HttpConn {
    int32_t      fd = -1;
    SSL_CTX* ctx = nullptr;
    SSL*     ssl = nullptr;
    bool     forward = false;      // plain http through a proxy: absolute-form target
    std::string proxy_auth;
    HttpConn() = default;
    HttpConn(const HttpConn&) = delete;
    HttpConn& operator=(const HttpConn&) = delete;
    HttpConn(HttpConn&&) = delete;
    HttpConn& operator=(HttpConn&&) = delete;
    ~HttpConn() {
        if (ssl != nullptr) { static_cast<void>(SSL_shutdown(ssl)); SSL_free(ssl); }
        if (ctx != nullptr) { SSL_CTX_free(ctx); }
        if (fd >= 0) { static_cast<void>(::close(fd)); }
    }
};

// Status line and headers (lower-cased keys into `headers`, if given).  0 = no HTTP answer.
static int32_t read_head(int32_t fd, SSL* ssl, AimlHttpMap* headers) {
    std::array<char, 8192> line{};
    int32_t ret_val = 0;
    if (!(recv_line(fd, ssl, line.data(), sizeof(line)) <= 0)) {
        int32_t status = 0;
        if (aiml::rt::text_scan(line.data(), "HTTP/%*s %d", &status) != 1) { status = 0; }
        while (true) {
            int32_t n = recv_line(fd, ssl, line.data(), sizeof(line));
            if (n <= 0) { break; }
            while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n')) { --n; line[n] = '\0'; }
            if (n == 0) { break; }                                  // blank line: end of the head
            char* const colon = aiml::rt::str_find_char(line.data(), ':');
            if (colon != nullptr && headers != nullptr) {          // a line without ':' is no header
                *colon = '\0';
                const char* v = &colon[1];
                while (*v == ' ' || *v == '\t') { ++v; }
                aiml_http_header_put(headers, str_tolower(line.data()).c_str(), v);
            }
        }
        ret_val = status;
    }
    return ret_val;
}

static bool start_tls(const HttpTarget& t, HttpConn& c) {
    SSL_library_init();
    c.ctx = SSL_CTX_new(TLS_client_method());
    if (c.ctx == nullptr) { client_fail(t.host + ": TLS: cannot create a context"); return false; }
    if (SSL_CTX_set_min_proto_version(c.ctx, TLS1_2_VERSION) != 1) {
        client_fail(t.host + ": TLS: cannot require TLS 1.2");
        return false;
    }
    // Without the system CA store the server certificate fails to verify below.
    static_cast<void>(SSL_CTX_set_default_verify_paths(c.ctx));
    const char* const https_ca = getenv("AIML_WSS_CA");           // shared client-TLS CA bundle
    if (https_ca != nullptr && *https_ca != 0) {
        if (SSL_CTX_load_verify_locations(c.ctx, https_ca, nullptr) != 1) {
            client_fail(t.host + ": TLS: cannot load the CA bundle " + https_ca + " (AIML_WSS_CA)");
            return false;
        }
    }
    // Verify the server cert (chain + hostname) by default → defeats active MITM.
    // Shares the client-TLS insecure toggle with the wss client
    // (mirror.tls_insecure(1) / AIML_WSS_INSECURE=1) for local dev.
    const bool insecure = aiml_ws_client_insecure() != 0;
    SSL_CTX_set_verify(c.ctx, insecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, nullptr);
    c.ssl = SSL_new(c.ctx);
    if (c.ssl == nullptr) { client_fail(t.host + ": TLS: cannot create a session"); return false; }
    bool ready = SSL_set_fd(c.ssl, c.fd) == 1;
    if (ready) { ready = SSL_set_tlsext_host_name(c.ssl, t.host.c_str()) == 1; }
    // A failed SSL_set1_host would leave the host name unchecked: give up instead.
    if (ready && !insecure) {
        SSL_set_hostflags(c.ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        ready = SSL_set1_host(c.ssl, t.host.c_str()) == 1;
    }
    if (!ready) { client_fail(t.host + ": TLS: cannot set up the session"); return false; }
    if (SSL_connect(c.ssl) > 0) { return true; }
    const intptr_t vr = SSL_get_verify_result(c.ssl);
    client_fail(t.host + ": TLS: " + (vr != X509_V_OK ? X509_verify_cert_error_string(vr) : "handshake failed"));
    return false;
}

// Connect to `t` directly, through a CONNECT tunnel (https) or a forward proxy (http).
static bool open_conn(const HttpTarget& t, const ProxyChoice& px, int32_t timeout_ms, HttpConn& c) {
    const std::string& dial_host = px.use ? px.host : t.host;
    const int32_t dial_port = px.use ? px.port : t.port;
    c.fd = tcp_connect(dial_host.c_str(), dial_port, timeout_ms > 0 ? timeout_ms : 10000);
    if (c.fd < 0) {
        client_fail(std::string(px.use ? "proxy " : "") + dial_host + ":" + std::to_string(dial_port)
                    + ": cannot connect");
        return false;
    }
    if (timeout_ms > 0) {                                   // the same limit for every read/write
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        static_cast<void>(setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
        static_cast<void>(setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
    }
    if (px.use && !t.tls) {
        c.forward = true;
        c.proxy_auth = px.auth;
        return true;
    }
    if (px.use) {
        std::string hp = t.host + ":" + std::to_string(t.port);
        std::string req = "CONNECT " + hp + " HTTP/1.1\r\nHost: " + hp + "\r\n";
        if (!px.auth.empty()) { req += "Proxy-Authorization: " + px.auth + "\r\n"; }
        req += "\r\n";
        const int32_t st = send_all_fd(c.fd, nullptr, req.c_str(), static_cast<int>(req.size())) < 0
                 ? 0 : read_head(c.fd, nullptr, nullptr);
        if (st < 200 || st >= 300) {
            client_fail("proxy " + px.host + ":" + std::to_string(px.port) + " refused CONNECT " + hp
                        + (st != 0 ? " (HTTP " + std::to_string(st) + ")" : " (no answer)"));
            return false;
        }
    }
    bool ok = true;
    if (t.tls) { ok = start_tls(t, c); }
    return ok;
}

// Where a response body goes: memory, or a file (download_to, 2xx only).
struct ClientBody {
    std::string mem;
    FILE*       fp = nullptr;
    int64_t     written = 0;
    bool put(const char* data, size_t n) {
        if (fp == nullptr) { mem.append(data, n); return true; }
        if (aiml::rt::file_write(data, 1, n, fp) != n) { return false; }
        written += static_cast<int64_t>(n);
        return true;
    }
};

// The body: chunked, Content-Length, or until the server closes.
// false = it ended early or the sink failed.
static bool read_body(HttpConn& c, const AimlHttpMap* headers, ClientBody& sink) {
    const char* const te = aiml_http_header_get(headers, "transfer-encoding");
    const char* const cl = aiml_http_header_get(headers, "content-length");
    std::vector<char> buf(1U << 16);
    if (te != nullptr && str_tolower(te).find("chunked") != std::string::npos) {
        std::array<char, 1024> line{};
        while (true) {
            if (recv_line(c.fd, c.ssl, line.data(), sizeof(line)) <= 0) { return false; }
            int64_t size = aiml::rt::text_to_long_long(line.data(), nullptr, 16);
            if (size <= 0) {
                while (recv_line(c.fd, c.ssl, line.data(), sizeof(line)) > 2) {}   // trailers
                return true;
            }
            while (size > 0) {
                const int32_t want = static_cast<int>(std::min<long long>(size, static_cast<int64_t>(buf.size())));
                const int32_t got = recv_n(c.fd, c.ssl, buf.data(), want);
                if (got > 0) {
                    if (!sink.put(buf.data(), static_cast<size_t>(got))) { return false; }
                }
                if (got < want) { return false; }
                size -= got;
            }
            std::array<char, 2> crlf{};
            if (recv_n(c.fd, c.ssl, crlf.data(), 2) != 2) { return false; }
        }
    }
    if (cl != nullptr) {
        int64_t left = aiml::rt::text_to_long_long(cl, nullptr, 10);
        while (left > 0) {
            const int32_t want = static_cast<int>(std::min<long long>(left, static_cast<int64_t>(buf.size())));
            const int32_t got = recv_n(c.fd, c.ssl, buf.data(), want);
            if (got > 0) {
                if (!sink.put(buf.data(), static_cast<size_t>(got))) { return false; }
            }
            if (got < want) { return false; }
            left -= got;
        }
        return true;
    }
    while (true) {                                          // neither: until the peer closes
        const int32_t got = c.ssl != nullptr ? SSL_read(c.ssl, buf.data(), static_cast<int>(buf.size()))
                        : static_cast<int>(::recv(c.fd, buf.data(), buf.size(), 0));
        if (got <= 0) { return true; }
        if (!sink.put(buf.data(), static_cast<size_t>(got))) { return false; }
    }
}

struct RequestSpec {
    std::string  method = "GET";
    AimlHttpMap* headers = nullptr;
    const char*  body_str = nullptr;
    const char*  body_file = nullptr;
    int32_t          timeout_ms = 0;
    const char*  download_to = nullptr;
    const char*  proxy = nullptr;
    int32_t          max_redirects = 0;
};

static bool is_redirect(int32_t status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

static bool send_request(HttpConn& c, const HttpTarget& t, const RequestSpec& rq, bool send_auth) {
    FILE* body_fp = nullptr;
    int64_t file_len = -1;
    if (rq.body_file != nullptr && *rq.body_file != 0) {
        body_fp = aiml::rt::file_open(rq.body_file, "rb");
        if (body_fp == nullptr) { client_fail(std::string("cannot read the body file ") + rq.body_file); return false; }
        if (aiml::rt::file_seek(body_fp, 0, SEEK_END) == 0) { file_len = aiml::rt::file_tell(body_fp); }
        bool rewound = false;
        if (file_len >= 0) { rewound = aiml::rt::file_seek(body_fp, 0, SEEK_SET) == 0; }
        if (!rewound) {
            static_cast<void>(aiml::rt::file_close(body_fp));
            client_fail(std::string("cannot get the size of the body file ") + rq.body_file);
            return false;
        }
    }
    std::string req = rq.method + " " + (c.forward ? origin_of(t) + t.target : t.target) + " HTTP/1.1\r\n";
    req += "Host: " + host_header(t) + "\r\nConnection: close\r\n";
    if (c.forward && !c.proxy_auth.empty()) { req += "Proxy-Authorization: " + c.proxy_auth + "\r\n"; }
    if (rq.headers != nullptr) {
        for (int32_t i = 0; i < rq.headers->capacity; ++i) {
            if (rq.headers->occupied[i] == 0) { continue; }
            const char* const k = rq.headers->keys[i];
            if (!send_auth && str_tolower(k) == "authorization") { continue; }
            req += k; req += ": "; req += rq.headers->values[i]; req += "\r\n";
        }
    }
    const size_t body_len = rq.body_str != nullptr ? aiml::rt::str_length(rq.body_str) : 0;
    if (body_fp != nullptr)           { req += "Content-Length: " + std::to_string(file_len) + "\r\n"; }
    else if (body_len > 0) { req += "Content-Length: " + std::to_string(body_len) + "\r\n"; } else {
        // No other case.
    }
    req += "\r\n";
    if (body_fp == nullptr && body_len > 0) { req += rq.body_str; }
    bool sent = send_all_fd(c.fd, c.ssl, req.c_str(), static_cast<int>(req.size())) >= 0;
    if (body_fp != nullptr) {
        std::vector<char> chunk(1U << 20);
        while (sent) {
            const size_t got = aiml::rt::file_read(chunk.data(), 1, chunk.size(), body_fp);
            if (got > 0) { sent = send_all_fd(c.fd, c.ssl, chunk.data(), static_cast<int>(got)) >= 0; }
            if (got < chunk.size()) { break; }
        }
        static_cast<void>(aiml::rt::file_close(body_fp));
    }
    if (!sent) { client_fail(host_header(t) + ": the request could not be sent"); }
    return sent;
}

// The body of `r` into memory or the download file.  false = no usable answer.
static bool receive_body(HttpConn& c, const HttpTarget& t, const RequestSpec& rq, AimlHttpResponse* r) {
    ClientBody sink;
    std::string part;
    if (r->ok != 0 && rq.download_to != nullptr && *rq.download_to != 0) {
        part = std::string(rq.download_to) + ".part";
        sink.fp = aiml::rt::file_open(part.c_str(), "wb");
        if (sink.fp == nullptr) { client_fail("cannot write " + part); return false; }
    }
    const bool complete = read_body(c, r->headers, sink);
    if (sink.fp != nullptr) {
        const bool closed = aiml::rt::file_close(sink.fp) == 0;
        bool moved = false;
        if (complete && closed) { moved = aiml::rt::file_rename(part.c_str(), rq.download_to) == 0; }
        if (moved) {
            r->raw_len = sink.written;
            return true;
        }
        static_cast<void>(aiml::rt::file_remove(part.c_str()));
        client_fail(host_header(t) + ": the download into " + rq.download_to + " broke off");
        return false;
    }
    if (!complete) { client_fail(host_header(t) + ": the answer broke off"); return false; }
    if (!sink.mem.empty()) {
        r->body = xstrdup(sink.mem.c_str());               // text view (stops at a NUL)
        r->raw_len = static_cast<int64_t>(sink.mem.size());
        r->raw_body = static_cast<char*>(aiml::rt::mem_alloc(sink.mem.size()));
        if (r->raw_body != nullptr) { aiml::rt::mem_copy(r->raw_body, sink.mem.data(), sink.mem.size()); }
        else { r->raw_len = 0; }
    }
    return true;
}

// One request on one connection.  nullptr = no answer (g_http_client_error says why).
static AimlHttpResponse* exchange(const HttpTarget& t, const RequestSpec& rq, bool send_auth) {
    ProxyChoice px;
    if (!choose_proxy(t, rq.proxy, px)) { return nullptr; }
    HttpConn c;
    if (!open_conn(t, px, rq.timeout_ms, c)) { return nullptr; }
    if (!send_request(c, t, rq, send_auth)) { return nullptr; }

    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(aiml_xcalloc(1, sizeof(AimlHttpResponse)));
    r->headers = aiml_http_map_new();
    r->conn_fd = -1;
    r->status = read_head(c.fd, c.ssl, r->headers);
    if (r->status == 0) {
        aiml_http_resp_free(r);
        client_fail(host_header(t) + ": no HTTP answer");
        return nullptr;
    }
    r->ok = (r->status >= 200 && r->status < 300) ? 1 : 0;
    r->final_url = xstrdup((origin_of(t) + t.target).c_str());
    // A response to HEAD has no body whatever Content-Length says (RFC 9110
    // §9.3.2), nor do 1xx/204/304.  A redirect that will be followed is not
    // read: the connection closes anyway.
    const bool followed = is_redirect(r->status) && rq.max_redirects > 0
                    && aiml_http_header_get(r->headers, "location") != nullptr;
    const bool bodiless = rq.method == "HEAD" || r->status < 200 || r->status == 204 || r->status == 304;
    bool received = true;
    if (!followed && !bodiless) { received = receive_body(c, t, rq, r); }
    if (!received) {
        aiml_http_resp_free(r);
        return nullptr;
    }
    return r;
}

// The Location of a redirect, resolved against the URL that answered.
static HttpTarget resolve_location(const HttpTarget& from, const std::string& loc) {
    HttpTarget next;
    if (parse_absolute(loc, next)) { return next; }
    if (loc.rfind("//", 0) == 0) {
        if (parse_absolute((from.tls ? "https:" : "http:") + loc, next)) {
            return next;                                    // scheme-relative
        }
    }
    next = from;
    std::string path = loc.substr(0, loc.find('#'));
    std::string dir = from.target.substr(0, from.target.find('?'));
    if (!path.empty() && path[0] == '/')      { next.target = path; }
    else if (!path.empty() && path[0] == '?') { next.target = dir + path; }
    else                                      { next.target = dir.substr(0, dir.rfind('/') + 1) + path; }
    return next;
}

// The request and its redirects (spec/32_2 §2.3a).
static AimlHttpResponse* http_request(const AimlUrl* u, RequestSpec rq) {
    g_http_client_error.clear();
    if (u == nullptr || u->host == nullptr) { client_fail("no URL"); return nullptr; }
    HttpTarget t = target_of(u);
    const std::string first_origin = origin_of(t);
    bool send_auth = true;
    for (int32_t hop = 0;; ++hop) {
        AimlHttpResponse* const r = exchange(t, rq, send_auth);
        if (r == nullptr) { return nullptr; }
        const char* const loc = aiml_http_header_get(r->headers, "location");
        if (!is_redirect(r->status) || loc == nullptr || rq.max_redirects <= 0) { return r; }
        if (hop >= rq.max_redirects) {
            aiml_http_resp_free(r);
            client_fail("more than " + std::to_string(rq.max_redirects) + " redirects");
            return nullptr;
        }
        HttpTarget next = resolve_location(t, loc);
        // 303, and 301/302 after a POST: continue with GET and without the body
        if (r->status == 303 || ((r->status == 301 || r->status == 302) && rq.method == "POST")) {
            if (rq.method != "HEAD") { rq.method = "GET"; }
            rq.body_str = nullptr;
            rq.body_file = nullptr;
        }
        // credentials stay with the origin they were given for
        if (origin_of(next) != first_origin) { send_auth = false; }
        aiml_http_resp_free(r);
        t = next;
    }
}

static AimlHttpResponse* do_http_request(const char* method, const AimlUrl* u, const char* body_str) {
    RequestSpec rq;
    rq.method = method;
    rq.body_str = body_str;
    rq.max_redirects = 10;
    return http_request(u, rq);
}
}  // namespace

/* ────────────────────────────────────────────────────────────────
 * http namespace — convenience functions
 * ──────────────────────────────────────────────────────────────── */

extern "C" void* aiml_http_get(void* url) {
    return do_http_request("GET", static_cast<AimlUrl*>(url), nullptr);
}
extern "C" void* aiml_http_post(void* url, const char* body) {
    return do_http_request("POST", static_cast<AimlUrl*>(url), body);
}
extern "C" void* aiml_http_put(void* url, const char* body) {
    return do_http_request("PUT", static_cast<AimlUrl*>(url), body);
}
extern "C" void* aiml_http_delete(void* url) {
    return do_http_request("DELETE", static_cast<AimlUrl*>(url), nullptr);
}
extern "C" void* aiml_http_head(void* url) {
    return do_http_request("HEAD", static_cast<AimlUrl*>(url), nullptr);
}

/* ────────────────────────────────────────────────────────────────
 * http_client_handle
 * ──────────────────────────────────────────────────────────────── */

extern "C" void* aiml_http_new_request(const char* method, void* url) {
    AimlHttpClient* const c = static_cast<AimlHttpClient*>(aiml_xcalloc(1, sizeof(AimlHttpClient)));
    c->headers = aiml_http_map_new();
    c->method  = xstrdup(method != nullptr ? method : "GET");
    c->url     = static_cast<AimlUrl*>(url);
    c->max_redirects = 10;
    return c;
}

extern "C" void* aiml_http_client_new(const char* method, void* url) {
    return aiml_http_new_request(method, url);
}

extern "C" void* aiml_http_client_send(void* client_ptr) {
    AimlHttpClient* const c = static_cast<AimlHttpClient*>(client_ptr);
    if (c == nullptr) { client_fail("no request"); return nullptr; }
    RequestSpec rq;
    rq.method        = c->method != nullptr ? c->method : "GET";
    rq.headers       = c->headers;
    rq.body_str      = c->body;
    rq.body_file     = c->body_file;
    rq.timeout_ms    = c->timeout > 0 ? c->timeout : 0;
    rq.download_to   = c->download_to;
    rq.proxy         = c->proxy;
    rq.max_redirects = c->max_redirects;
    return http_request(c->url, rq);
}

// http.last_error() — why the last request on this thread got no answer
// (null response); "" after one that was answered.  Never contains credentials.
extern "C" char* aiml_http_last_error(void) {
    return aiml_str_dup(g_http_client_error.c_str());
}

// resp.url — the URL that gave this answer (after redirects); "" server-side.
extern "C" char* aiml_http_resp_url(void* resp) {
    char* const u = resp != nullptr ? static_cast<AimlHttpResponse*>(resp)->final_url : nullptr;
    return aiml_str_dup(u != nullptr ? u : "");
}

extern "C" int32_t aiml_http_resp_status(void* resp) {
    return resp != nullptr ? static_cast<AimlHttpResponse*>(resp)->status : 0;
}
extern "C" int8_t aiml_http_resp_ok(void* resp) {
    return resp != nullptr ? static_cast<AimlHttpResponse*>(resp)->ok : 0;
}
extern "C" void* aiml_http_resp_headers(void* resp) {
    return resp != nullptr ? static_cast<AimlHttpResponse*>(resp)->headers : nullptr;
}
extern "C" char* aiml_http_resp_body(void* resp) {
    // Return a REFCOUNTED copy (aiml_str_dup) so the string's lifetime is managed
    // by the AIML runtime (decref frees it — no leak), independent of the response
    // object.  Handing out the internal ->body pointer caused a use-after-free
    // (garbage body once the caller did resp.free(), which frees ->body).
    char* const b = resp != nullptr ? static_cast<AimlHttpResponse*>(resp)->body : nullptr;
    return aiml_str_dup(b != nullptr ? b : "");
}
extern "C" void aiml_http_resp_free(void* resp) {
    if (resp == nullptr) { return; }
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp);
    aiml_http_map_free(r->headers);
    aiml::rt::mem_release(r->body);
    aiml::rt::mem_release(r->raw_body);
    aiml::rt::mem_release(r->final_url);
    aiml::rt::mem_release(r);
}

// resp.body_len — exact byte length of a received body (binary-safe).
extern "C" int64_t aiml_http_resp_body_len(void* resp) {
    return resp != nullptr ? static_cast<AimlHttpResponse*>(resp)->raw_len : 0;
}

// resp.save_to(path) — writes the received body byte-exact to `path`
// (staged as <path>.part, then renamed).  0 on success, -1 on error.
// An empty body creates an empty file.
extern "C" int32_t aiml_http_resp_save_to(void* resp, const char* path) {
    if (resp == nullptr || path == nullptr || *path == 0) { return -1; }
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp);
    std::string stage = std::string(path) + ".part";
    FILE* const fp = aiml::rt::file_open(stage.c_str(), "wb");
    if (fp == nullptr) { return -1; }
    bool ok = true;
    if (r->raw_body != nullptr && r->raw_len > 0) {
        ok = aiml::rt::file_write(r->raw_body, 1, static_cast<size_t>(r->raw_len), fp) == static_cast<size_t>(r->raw_len);
    }
    if (aiml::rt::file_close(fp) != 0) { ok = false; }
    if (!ok) { static_cast<void>(aiml::rt::file_remove(stage.c_str())); return -1; }
    if (aiml::rt::file_rename(stage.c_str(), path) != 0) { static_cast<void>(aiml::rt::file_remove(stage.c_str())); return -1; }
    return 0;
}

/* ────────────────────────────────────────────────────────────────
 * HTTP Server internals
 * ──────────────────────────────────────────────────────────────── */

namespace {
struct RouteEntry {
    std::string method;     // "GET", "*", etc.
    std::string pattern;    // "/users/:id", "/static/*"
    void*       handler;    // AimlHandlerFn (ignored if is_fs)
    void*       group_mw;   // group-level middleware fn (or nullptr)
    std::string prefix;     // group prefix (empty for root routes)
    // Filesystem mode (registered via srv.filesystem / route.filesystem):
    bool                     is_fs = false;
    std::vector<std::string> fs_dirs;
    std::string              fs_index = "index.html";
    bool                     fs_spa   = false;
    int32_t                  fs_cache_max_age = 0;
    std::string              fs_url_prefix; // url prefix to strip from path
};
}  // namespace

struct AimlHttpServer {
    int32_t         listen_fd   = -1;
    SSL_CTX*    ssl_ctx     = nullptr;
    std::vector<RouteEntry> routes;
    std::vector<void*>      global_mw; // middleware fn ptrs
    AimlHttpMap* default_headers = nullptr;
    volatile int32_t running    = 0;
    pthread_t    accept_tid = 0;
    pthread_mutex_t lock    = PTHREAD_MUTEX_INITIALIZER;
    int32_t          read_timeout_secs = 15; // per-recv + total request-read deadline (slowloris)
    intptr_t         max_body_bytes    = 8L * 1024 * 1024; // request body cap (srv.set_max_body)
    // Body spooling (srv.set_spool): bodies larger than spool_threshold — and
    // chunked bodies once they grow past it — are written to a temp file in
    // spool_dir instead of memory; spool_max caps them (0 = max_body_bytes).
    std::string  spool_dir;
    int64_t    spool_threshold   = 0;
    int64_t    spool_max         = 0;

    // ── Abuse resistance (spec/32_2 §3.12) ────────────────────────────────
    int32_t              max_conns = 0;          // 0 = unlimited concurrent connections
    std::atomic<int> active_conns{0};        // live handler threads
    int32_t              rate_max  = 0;          // 0 = per-IP rate limiting off
    int32_t              rate_window_secs = 60;  // fixed-window length
    std::unordered_map<std::string, std::pair<time_t,int>> rate_map; // ip → (window_start, count)
    std::mutex       rate_mtx;
};

struct AimlHttpRoute {
    AimlHttpServer* server;
    std::string prefix;
    void*       middleware; // single group middleware fn (nullptr if none)
};

namespace {
// Pattern matching: returns true + fills params if match
static bool match_pattern(const std::string& pattern, const std::string& path,
                           AimlHttpMap* params) {
    // Split both by '/'
    std::vector<std::string> pp;
    std::vector<std::string> rp;
    {
        std::istringstream ss(pattern);
        std::string seg;
        while (std::getline(ss, seg, '/')) { pp.push_back(seg); }
    }
    {
        std::istringstream ss(path);
        std::string seg;
        while (std::getline(ss, seg, '/')) { rp.push_back(seg); }
    }

    for (size_t i = 0; i < pp.size(); ++i) {
        if (pp[i] == "*") { return true; } // wildcard: match rest
        if (i >= rp.size()) { return false; }
        if (pp[i].size() > 0 && pp[i][0] == ':') {
            // Named segment
            aiml_http_map_put(params, pp[i].substr(1).c_str(), rp[i].c_str());
        } else if (pp[i] != rp[i]) {
            return false;
        } else {
            // No other case.
        }
    }
    return pp.size() == rp.size();
}

// Parse HTTP/1.1 request from fd/ssl
// ── Request body sink: memory, spilling to a temp file (srv.set_spool) ─────
struct BodySink {
    std::string mem;
    FILE*       file = nullptr;
    std::string path;
    int64_t   total = 0;
    const char* spool_dir = nullptr;
    int64_t   threshold = 0;     // 0 = never spool
    bool        failed = false;

    bool spill() {
        if (file != nullptr || spool_dir == nullptr || *spool_dir == 0) { return file != nullptr; }
        std::string tmpl = std::string(spool_dir) + "/aiml-body-XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end()); buf.push_back('\0');
        const int32_t tfd = mkstemp(buf.data());
        if (tfd < 0) { failed = true; return false; }
        file = fdopen(tfd, "wb");
        if (file == nullptr) { static_cast<void>(::close(tfd)); static_cast<void>(unlink(buf.data())); failed = true; return false; }
        path = buf.data();
        if (!mem.empty()) {
            if (aiml::rt::file_write(mem.data(), 1, mem.size(), file) != mem.size()) { failed = true; return false; }
        }
        mem.clear(); mem.shrink_to_fit();
        return true;
    }
    bool add(const char* data, size_t n) {
        if (n == 0) { return true; }
        if (file == nullptr && threshold > 0 && total + static_cast<int64_t>(n) > threshold) {
            if (!spill()) { return false; }
        }
        if (file != nullptr) { if (aiml::rt::file_write(data, 1, n, file) != n) { failed = true; return false; } }
        else { mem.append(data, n); }
        total += static_cast<int64_t>(n);
        return true;
    }
    void discard() {
        if (file != nullptr) { static_cast<void>(aiml::rt::file_close(file)); file = nullptr; }
        if (!path.empty()) { static_cast<void>(unlink(path.c_str())); path.clear(); }
    }
};

// Read exactly `n` bytes into the sink in bounded pieces (n may exceed INT_MAX).
static bool recv_into_sink(int32_t fd, void* ssl, BodySink& sink, int64_t n, time_t deadline) {
    std::array<char, 64 * 1024> buf{};
    while (n > 0) {
        if (time(nullptr) > deadline) { return false; }
        const int32_t want = static_cast<int>((n < static_cast<int64_t>(sizeof(buf)) ? n : static_cast<int64_t>(sizeof(buf))));
        const int32_t got = recv_n(fd, ssl, buf.data(), want);
        if (got <= 0) { return false; }
        if (!sink.add(buf.data(), static_cast<size_t>(got))) { return false; }
        n -= got;
        if (got < want) { return false; }
    }
    return true;
}

static AimlHttpRequest* parse_http_request(int32_t fd, void* ssl, int32_t timeout_secs, intptr_t max_body_bytes,
                                          const char* spool_dir = nullptr, int64_t spool_threshold = 0,
                                          int64_t spool_max = 0) {
    AimlHttpRequest* const req = static_cast<AimlHttpRequest*>(aiml_xcalloc(1, sizeof(AimlHttpRequest)));
    req->params      = aiml_http_map_new();
    req->req_headers = aiml_http_map_new();
    req->cookies     = aiml_http_map_new();
    // Total wall-clock deadline for reading the whole request (slowloris/drip-feed
    // defence — complements the per-recv SO_RCVTIMEO set on the socket).
    const time_t deadline = time(nullptr) + (timeout_secs > 0 ? timeout_secs : 15);

    std::array<char, 8192> line{};
    // A TLS ClientHello (record type 0x16) on a plain-HTTP listener: close at
    // once instead of waiting for a request line that never comes.  Clients
    // that probe https first (Go: docker, skopeo, podman) then fall back to
    // http immediately instead of after their 10 s TLS handshake timeout.
    if (ssl == nullptr) {
        unsigned char first = 0;
        if (::recv(fd, &first, 1, MSG_PEEK) == 1 && first == 0x16) {
            req->method = xstrdup("GET"); req->path = xstrdup("/");
            req->reject_status = -1;                   // close without a response
            return req;
        }
    }
    // Request line
    int32_t n = recv_line(fd, ssl, line.data(), sizeof(line));
    if (n <= 0) {
        // EOF / recv-timeout before any request line (bare connect, dropped peer,
        // slowloris).  Skip dispatch (null method would crash route matching).
        req->method = xstrdup("GET"); req->path = xstrdup("/");
        req->reject_status = 408;
        return req;
    }
    // recv_line truncates at the buffer size; a full buffer without a terminating
    // newline means the request line (method + URI) is over-long → reject.
    if (n >= static_cast<int>(sizeof(line)) - 1 && line[n-1] != '\n') {
        req->method = xstrdup("GET"); req->path = xstrdup("/");
        req->reject_status = 414;                      // URI Too Long
        return req;
    }
    while (n > 0 && (line[n-1] == '\r' || line[n-1] == '\n')) { --n; line[n] = '\0'; }

    std::array<char, 16> method = {};
    std::array<char, 4096> path_buf = {};
    if (aiml::rt::text_scan(line.data(), "%15s %4095s", method.data(), path_buf.data()) != 2) {   // no "METHOD PATH": malformed request line
        req->method = xstrdup("GET"); req->path = xstrdup("/");
        req->reject_status = 400;                      // Bad Request
        return req;
    }
    req->method = xstrdup(method.data());

    // Separate path from query
    std::string full_path(path_buf.data());
    std::string query_str;
    const size_t qpos = full_path.find('?');
    if (qpos != std::string::npos) {
        query_str = full_path.substr(qpos + 1);
        full_path = full_path.substr(0, qpos);
    }
    req->path = xstrdup(full_path.c_str());

    // Build url
    AimlUrl* const u = static_cast<AimlUrl*>(aiml::rt::mem_alloc_zeroed(1, sizeof(AimlUrl)));
    u->path      = xstrdup(full_path.c_str());
    u->get_param = aiml_http_map_new();
    // parse query
    if (!query_str.empty()) {
        std::istringstream ss(query_str);
        std::string token;
        while (std::getline(ss, token, '&')) {
            const size_t eq = token.find('=');
            std::string k = url_decode(eq == std::string::npos ? token : token.substr(0, eq));
            std::string v = eq == std::string::npos ? "" : url_decode(token.substr(eq + 1));
            aiml_http_map_put(u->get_param, k.c_str(), v.c_str());
        }
    }
    req->url = u;

    // ── Parser limits (DoS/abuse resistance, spec/32_2 §hardening) ─────────────
    //   Reject early instead of allocating unbounded memory or looping forever.
    constexpr int32_t    MAX_HEADER_COUNT = 100;         // # of header lines
    constexpr size_t MAX_HEADER_BYTES = 64 * 1024;   // total header bytes
    // Request body cap: server-configurable via srv.set_max_body (default 8 MiB).
    const intptr_t       MAX_BODY_BYTES   = max_body_bytes > 0 ? max_body_bytes : 8L * 1024 * 1024;
    // With spooling the cap is spool_max (bodies leave memory), else the memory cap.
    const bool       spooling   = spool_dir != nullptr && *spool_dir != 0 && spool_threshold > 0;
    const int64_t  BODY_CAP   = (spooling && spool_max > 0) ? spool_max : static_cast<int64_t>(MAX_BODY_BYTES);
    bool             chunked_te = false;
    bool             have_cl    = false;

    // Headers
    int64_t content_length = 0;
    int32_t    header_count   = 0;
    size_t header_bytes   = 0;
    while (true) {
        if (time(nullptr) > deadline) { req->reject_status = 408; return req; } // Request Timeout
        n = recv_line(fd, ssl, line.data(), sizeof(line));
        // raw recv_line == 0 means EOF/recv-timeout BEFORE the terminating blank
        // line — an incomplete request (slowloris / dropped peer), NOT end-of-headers.
        // A real blank line arrives as "\r\n" (raw >= 1) and strips to 0 below.
        if (n <= 0) { req->reject_status = 408; return req; }
        while (n > 0 && (line[n-1] == '\r' || line[n-1] == '\n')) { --n; line[n] = '\0'; }
        if (n == 0) { break; }   // terminating blank line → headers complete
        header_bytes += static_cast<size_t>(n) + 2;   // + CRLF
        if (++header_count > MAX_HEADER_COUNT || header_bytes > MAX_HEADER_BYTES) {
            req->reject_status = 431;                  // Request Header Fields Too Large
            return req;
        }
        char* const colon = aiml::rt::str_find_char(line.data(), ':');
        if (colon != nullptr) {
            *colon = '\0';
            const char* const k = line.data(); const char* v = &colon[1];
            while (*v == ' ') { ++v; }
            std::string lk = str_tolower(k);
            aiml_http_header_put(req->req_headers, lk.c_str(), v);
            if (lk == "content-length") {
                // Validate: a single, well-formed, non-negative integer within cap.
                aiml::rt::set_last_error(0);
                char* endp = nullptr;
                const int64_t cl = aiml::rt::text_to_long_long(v, &endp, 10);
                while (endp != nullptr && (*endp == ' ' || *endp == '\t')) { ++endp; }
                if (aiml::rt::last_error() != 0 || endp == nullptr || *endp != '\0' || cl < 0 || have_cl) {
                    req->reject_status = 400;          // Bad Request (malformed / repeated length)
                    return req;
                }
                if (cl > BODY_CAP) {
                    req->reject_status = 413;          // Payload Too Large
                    return req;
                }
                content_length = static_cast<long>(cl);
                have_cl = true;
            }
            if (lk == "transfer-encoding") {
                // Only "chunked" (case-insensitive) is understood; anything else
                // (gzip, chained codings) is refused rather than misread.
                std::string te = str_tolower(v);
                while (!te.empty() && (te.back() == ' ' || te.back() == '\t')) { te.pop_back(); }
                if (te != "chunked") { req->reject_status = 501; return req; }
                chunked_te = true;
            }
            if (lk == "cookie") {
                // Parse "key=val; key2=val2"
                std::string cookie_str(v);
                std::istringstream ss(cookie_str);
                std::string part;
                while (std::getline(ss, part, ';')) {
                    while (!part.empty() && part[0] == ' ') { part.erase(0, 1); }
                    const size_t eq = part.find('=');
                    if (eq != std::string::npos) {
                        aiml_http_map_put(req->cookies,
                            part.substr(0, eq).c_str(),
                            part.substr(eq + 1).c_str());
                    }
                }
            }
        }
    }

    // Content-Length together with Transfer-Encoding is the classic request-
    // smuggling ambiguity (RFC 9112 §6.1): refuse instead of picking one.
    if (chunked_te && have_cl) { req->reject_status = 400; return req; }

    // Body.  Stored binary-safe: in memory `body` keeps a trailing NUL for
    // string access and `body_len` holds the exact byte count (req.body_bytes);
    // spooled bodies (srv.set_spool) live in a temp file (`body_path`).
    BodySink sink;
    sink.spool_dir = spooling ? spool_dir : nullptr;
    sink.threshold = spooling ? spool_threshold : 0;
    if (chunked_te) {
        // chunk = size [;ext] CRLF data CRLF ; last-chunk = 0 CRLF ; trailers ; CRLF
        while (true) {
            if (time(nullptr) > deadline) { sink.discard(); req->reject_status = 408; return req; }
            n = recv_line(fd, ssl, line.data(), sizeof(line));
            if (n <= 0) { sink.discard(); req->reject_status = 400; return req; }
            while (n > 0 && (line[n-1] == '\r' || line[n-1] == '\n')) { --n; line[n] = '\0'; }
            char* const semi = aiml::rt::str_find_char(line.data(), ';');
            if (semi != nullptr) { *semi = '\0'; }
            if (line[0] == 0) { sink.discard(); req->reject_status = 400; return req; }
            int64_t size = 0;
            for (const char* q = line.data(); *q != 0; ++q) {
                const int32_t d = (*q >= '0' && *q <= '9') ? *q - '0'
                      : (*q >= 'a' && *q <= 'f') ? *q - 'a' + 10
                      : (*q >= 'A' && *q <= 'F') ? *q - 'A' + 10 : -1;
                if (d < 0 || size > (BODY_CAP >> 4)) { sink.discard(); req->reject_status = d < 0 ? 400 : 413; return req; }
                size = size * 16 + d;
            }
            if (size == 0) { break; }
            if (sink.total + size > BODY_CAP) { sink.discard(); req->reject_status = 413; return req; }
            if (!recv_into_sink(fd, ssl, sink, size, deadline)) {
                sink.discard(); req->reject_status = sink.failed ? 507 : 400; return req;
            }
            std::array<char, 2> crlf{};
            if (recv_n(fd, ssl, crlf.data(), 2) != 2 || crlf[0] != '\r' || crlf[1] != '\n') {
                sink.discard(); req->reject_status = 400; return req;
            }
        }
        // Trailer section: header lines up to the terminating blank line (ignored).
        for (int32_t t = 0; ; ++t) {
            n = recv_line(fd, ssl, line.data(), sizeof(line));
            if (n <= 0 || t > MAX_HEADER_COUNT) { sink.discard(); req->reject_status = 400; return req; }
            while (n > 0 && (line[n-1] == '\r' || line[n-1] == '\n')) { --n; line[n] = '\0'; }
            if (n == 0) { break; }
        }
    } else if (content_length > 0) {
        if (spooling && content_length > spool_threshold) {
            if (!sink.spill()) { sink.discard(); req->reject_status = 507; return req; }
        }
        if (!recv_into_sink(fd, ssl, sink, content_length, deadline)) {
            sink.discard(); req->reject_status = sink.failed ? 507 : 400; return req;
        }
    } else {
        // No other case.
    }

    if (sink.file != nullptr) {
        if (aiml::rt::file_close(sink.file) != 0) { sink.file = nullptr; sink.discard(); req->reject_status = 507; return req; }
        sink.file = nullptr;
        req->body_path = xstrdup(sink.path.c_str());
        req->body_len  = sink.total;
    } else if (sink.total > 0) {
        if (sink.total > static_cast<int64_t>(MAX_BODY_BYTES)) { req->reject_status = 413; return req; }
        char* const raw = static_cast<char*>(aiml::rt::mem_alloc(static_cast<size_t>(sink.total) + 1));
        if (raw == nullptr) { req->reject_status = 413; return req; }
        aiml::rt::mem_copy(raw, sink.mem.data(), static_cast<size_t>(sink.total));
        raw[sink.total] = '\0';
        req->body     = raw;
        req->body_len = sink.total;
    } else {
        // No other case.
    }

    return req;
}

static void free_request(AimlHttpRequest* req) {
    if (req != nullptr) {
        aiml::rt::mem_release(req->method); aiml::rt::mem_release(req->path); aiml::rt::mem_release(req->body);
        aiml_url_free(req->url);
        aiml_http_map_free(req->params);
        aiml_http_map_free(req->req_headers);
        aiml_http_map_free(req->cookies);
        aiml::rt::mem_release(req->peer_ip);
        aiml::rt::mem_release(req->peer_cert_pem);
        // A spooled body the handler did not move away is removed with the request.
        if (req->body_path != nullptr) { static_cast<void>(unlink(req->body_path)); aiml::rt::mem_release(req->body_path); }
        aiml::rt::mem_release(req);
    }
}

static void free_response(AimlHttpResponse* resp) {
    if (resp != nullptr) {
        aiml_http_map_free(resp->headers);
        aiml::rt::mem_release(resp->body); aiml::rt::mem_release(resp->body_file); aiml::rt::mem_release(resp->req_range); aiml::rt::mem_release(resp->req_inm);
        for (int32_t i = 0; i < resp->n_set_cookies; ++i) { aiml::rt::mem_release(resp->set_cookies[i]); }
        aiml::rt::mem_release(resp->set_cookies);
        aiml::rt::mem_release(resp);
    }
}

// Standard reason phrase for the status line (RFC 9110 §15); "" for unknown codes.
static const char* http_reason(int32_t status) {
    switch (status) {
        case 200: return "OK";             case 201: return "Created";
        case 202: return "Accepted";       case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently"; case 302: return "Found";
        case 303: return "See Other";      case 304: return "Not Modified";
        case 307: return "Temporary Redirect"; case 308: return "Permanent Redirect";
        case 400: return "Bad Request";    case 401: return "Unauthorized";
        case 403: return "Forbidden";      case 404: return "Not Found";
        case 405: return "Method Not Allowed"; case 408: return "Request Timeout";
        case 409: return "Conflict";       case 411: return "Length Required";
        case 413: return "Content Too Large"; case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type"; case 416: return "Range Not Satisfiable";
        case 422: return "Unprocessable Content"; case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error"; case 501: return "Not Implemented";
        case 502: return "Bad Gateway";    case 503: return "Service Unavailable";
        case 507: return "Insufficient Storage";
        default:  return "";
    }
}

// Format and send a full HTTP/1.1 response
static void send_response(AimlHttpResponse* resp) {
    if (resp != nullptr && !(resp->resp_sent != 0) && !(resp->conn_fd < 0)) {
        resp->resp_sent = 1;

        const int32_t fd = resp->conn_fd;
        void* const ssl = resp->ssl;

        // Status line
        std::string out = "HTTP/1.1 ";
        out += std::to_string(resp->status);
        out += " ";
        out += http_reason(resp->status);
        out += "\r\n";

        // Default headers
        if (aiml_http_header_get(resp->headers, "content-type") == nullptr) {
            aiml_http_header_put(resp->headers, "content-type", "text/plain");
        }

        // body_file: read and serve
        std::string file_body;
        if (resp->body_file != nullptr && resp->body == nullptr && resp->head_only == 0) {
            FILE* const f = aiml::rt::file_open(resp->body_file, "rb");
            if (f != nullptr) {
                // ftell gives -1 on failure; a short read must not send zero bytes as content.
                const intptr_t sz = (aiml::rt::file_seek(f, 0, SEEK_END) == 0) ? aiml::rt::file_tell(f) : -1;
                bool rewound = false;
                if (sz > 0) { rewound = aiml::rt::file_seek(f, 0, SEEK_SET) == 0; }
                if (rewound) {
                    file_body.resize(static_cast<size_t>(sz));
                    file_body.resize(aiml::rt::file_read(&file_body[0], 1, static_cast<size_t>(sz), f));
                }
                static_cast<void>(aiml::rt::file_close(f));
            }
        }
        const char* const body_ptr  = !file_body.empty() ? file_body.c_str() : resp->body;
        size_t      body_size = body_ptr != nullptr ? aiml::rt::str_length(body_ptr) : 0;
        if (!file_body.empty()) { body_size = file_body.size(); }

        std::array<char, 32> cl{};
        aiml::rt::text_write(cl.data(), sizeof(cl), "%zu", body_size);
        aiml_http_header_put(resp->headers, "content-length", cl.data());
        // The server closes every connection after one response (no keep-alive);
        // say so, or HTTP/1.1 clients (Go's net/http) send the next request on
        // this connection and read EOF instead of a response.
        aiml_http_header_put(resp->headers, "connection", "close");

        // User headers
        for (int32_t i = 0; i < resp->headers->capacity; ++i) {
            if (resp->headers->occupied[i] == 0) { continue; }
            out += resp->headers->keys[i]; out += ": ";
            out += resp->headers->values[i]; out += "\r\n";
        }
        // Set-Cookie headers — kept out of the header map because a client may receive
        // several, and the map holds one value per key. Emitted as distinct lines.
        for (int32_t i = 0; i < resp->n_set_cookies; ++i) {
            if (resp->set_cookies[i] == nullptr) { continue; }
            out += "Set-Cookie: "; out += resp->set_cookies[i]; out += "\r\n";
        }
        out += "\r\n";

        // A client that is gone gets no body either; the connection is closed after the response.
        if (!(send_all_fd(fd, ssl, out.c_str(), static_cast<int>(out.size())) < 0)) {
            // HEAD (RFC 9110 §9.3.2): same headers, including Content-Length, no body.
            if (body_ptr != nullptr && body_size > 0 && resp->head_only == 0) {
                static_cast<void>(send_all_fd(fd, ssl, body_ptr, static_cast<int>(body_size)));
            }
        }
    }
}

static void serve_file(AimlHttpResponse* resp,
                        const std::string& file_path,
                        const RouteEntry& route,
                        const char* range_header = nullptr);
}  // namespace

// server-side response methods
// A handler that set `resp.body_file` (and no text body) gets the same
// streamed, range-aware file delivery as srv.filesystem (spec/32_2: "File as
// body — streamed during send"). Without this the file was read fully into
// memory and its length taken with strlen, truncating binary files.
extern "C" void aiml_http_resp_send(void* resp_ptr) {
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp_ptr);
    if (r != nullptr && r->resp_sent == 0 && r->conn_fd >= 0 && r->body_file != nullptr && r->body == nullptr) {
        RouteEntry plain;   // no cache max-age → ETag revalidation
        serve_file(r, r->body_file, plain, r->req_range);
        return;
    }
    send_response(r);
}

extern "C" void aiml_http_resp_set_body_file(void* resp_ptr, const char* file_path) {
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp_ptr);
    if (r == nullptr) { return; }
    aiml::rt::mem_release(r->body_file);
    r->body_file = (file_path != nullptr && file_path[0] != 0) ? xstrdup(file_path) : nullptr;
}

// One chunk of a chunked response: size line, data, CRLF; stops at the first failed send.
namespace {
static void send_chunk(const AimlHttpResponse* r, const char* data, size_t len) {
    std::array<char, 16> sz{}; aiml::rt::text_write(sz.data(), sizeof(sz), "%zx\r\n", len);
    if (!(send_all_fd(r->conn_fd, r->ssl, sz.data(), static_cast<int>(aiml::rt::str_length(sz.data()))) < 0)) {
        if (!(send_all_fd(r->conn_fd, r->ssl, data, static_cast<int>(len)) < 0)) {
            static_cast<void>(send_all_fd(r->conn_fd, r->ssl, "\r\n", 2));
        }
    }
}
}  // namespace

extern "C" void aiml_http_resp_write(void* resp_ptr, const char* chunk) {
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp_ptr);
    if (r == nullptr || r->conn_fd < 0) { return; }
    if (r->resp_sent == 0) {
        // Start chunked transfer
        r->resp_sent = 1;
        r->chunked = 1;
        std::string hdr = "HTTP/1.1 ";
        hdr += std::to_string(r->status);
        hdr += " \r\nTransfer-Encoding: chunked\r\n";
        if (aiml_http_header_get(r->headers, "content-type") == nullptr) {
            aiml_http_header_put(r->headers, "content-type", "text/plain");
        }
        for (int32_t i = 0; i < r->headers->capacity; ++i) {
            if (r->headers->occupied[i] == 0) { continue; }
            hdr += r->headers->keys[i]; hdr += ": ";
            hdr += r->headers->values[i]; hdr += "\r\n";
        }
        hdr += "\r\n";
        if (send_all_fd(r->conn_fd, r->ssl, hdr.c_str(), static_cast<int>(hdr.size())) < 0) { return; }
    }
    if (chunk == nullptr) { return; }
    send_chunk(r, chunk, aiml::rt::str_length(chunk));
}

namespace {
struct AimlBuf { int32_t sz; int32_t cap; int32_t rIdx; int32_t wIdx; char* data; };
}  // namespace

extern "C" void aiml_http_resp_write_bytes(void* resp_ptr, void* buf) {
    // buf = AimlBuffer*: { i32 size, i32 cap, i32 rIdx, i32 wIdx, char* data }
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp_ptr);
    AimlBuf* const b = static_cast<AimlBuf*>(buf);
    if (r == nullptr || b == nullptr || r->conn_fd < 0) { return; }
    // Ensure chunked is started
    if (r->resp_sent == 0) {
        aiml_http_resp_write(resp_ptr, nullptr); // start chunked, send headers
    }
    send_chunk(r, b->data, static_cast<size_t>(b->wIdx > 0 ? b->wIdx : b->sz));
}

extern "C" void aiml_http_resp_flush(void* resp_ptr) {
    // no-op for now (kernel handles buffering)
    (void)resp_ptr;
}

extern "C" void aiml_http_resp_close(void* resp_ptr) {
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp_ptr);
    if (r == nullptr || r->conn_fd < 0) { return; }
    if (r->chunked != 0) {
        // terminal chunk
        static_cast<void>(send_all_fd(r->conn_fd, r->ssl, "0\r\n\r\n", 5));
    }
    r->resp_sent = 1;
}

// Request header/cookie access
extern "C" char* aiml_http_req_header(void* req_ptr, const char* name) {
    AimlHttpRequest* const req = static_cast<AimlHttpRequest*>(req_ptr);
    if (req == nullptr || name == nullptr) { return nullptr; }
    std::string lname = str_tolower(name);
    // Refcounted copy so the value outlives the request (no UAF after req free).
    // A missing header is the EMPTY string — nullptr made the example from
    // spec/32_3 §2.2 (`set: [auth, req.header("Authorization")]`) crash.
    const char* const v = aiml_http_header_get(req->req_headers, lname.c_str());
    return aiml_str_dup(v != nullptr ? v : "");
}

extern "C" char* aiml_http_req_cookie(void* req_ptr, const char* name) {
    AimlHttpRequest* const req = static_cast<AimlHttpRequest*>(req_ptr);
    if (req == nullptr || name == nullptr) { return nullptr; }
    const char* const v = aiml_http_map_get(req->cookies, name);
    return v != nullptr ? aiml_str_dup(v) : nullptr;   // refcounted copy; nullptr if absent
}

// req.client_ip() — the trusted socket peer IP (dotted), captured at accept time.
// It deliberately IGNORES X-Forwarded-For / X-Real-IP: those are attacker-controlled
// unless the app explicitly reads and validates them behind a trusted proxy. Returns
// a refcounted string ("" if unknown, e.g. a client-side response object).
extern "C" char* aiml_http_req_client_ip(void* req_ptr) {
    AimlHttpRequest* const req = static_cast<AimlHttpRequest*>(req_ptr);
    if (req == nullptr || req->peer_ip == nullptr) { return aiml_str_dup(""); }
    return aiml_str_dup(req->peer_ip);
}

// req.peer_cert() — the verified client certificate as a map (x509.info keys plus
// "pem"), or an empty map when the client presented none (spec/32_2 §3.11).
extern "C" void* aiml_http_req_peer_cert(void* req_ptr) {
    AimlHttpRequest* const req = static_cast<AimlHttpRequest*>(req_ptr);
    const char* const pem = (req != nullptr) ? req->peer_cert_pem : nullptr;
    return aiml_x509_peer_map(pem);
}

/* ────────────────────────────────────────────────────────────────
 * Static file serving (srv.filesystem / route.filesystem)
 * ──────────────────────────────────────────────────────────────── */

// Minimal MIME type table. Default is application/octet-stream.
namespace {
static const char* mime_for_ext(const std::string& path) {
    const char* const dot = aiml::rt::str_find_last_char(path.c_str(), '.');
    if (dot == nullptr) { return "application/octet-stream"; }
    std::string ext = str_tolower(dot);
    if (ext == ".html" || ext == ".htm") { return "text/html; charset=utf-8"; }
    if (ext == ".js"   || ext == ".mjs") { return "application/javascript"; }
    if (ext == ".wasm")                  { return "application/wasm"; }
    if (ext == ".css")                   { return "text/css; charset=utf-8"; }
    if (ext == ".json")                  { return "application/json"; }
    if (ext == ".svg")                   { return "image/svg+xml"; }
    if (ext == ".png")                   { return "image/png"; }
    if (ext == ".jpg" || ext == ".jpeg") { return "image/jpeg"; }
    if (ext == ".gif")                   { return "image/gif"; }
    if (ext == ".ico")                   { return "image/x-icon"; }
    if (ext == ".webp")                  { return "image/webp"; }
    if (ext == ".txt" || ext == ".md")   { return "text/plain; charset=utf-8"; }
    if (ext == ".xml")                   { return "application/xml"; }
    if (ext == ".pdf")                   { return "application/pdf"; }
    if (ext == ".data")                  { return "application/octet-stream"; }
    if (ext == ".woff")                  { return "font/woff"; }
    if (ext == ".woff2")                 { return "font/woff2"; }
    return "application/octet-stream";
}

// Reject (already URL-decoded) relative paths that could escape the served root:
// any ".." segment, a leading "/" (absolute), a NUL byte (truncation attack), or a
// backslash (Windows-style separator).  The realpath containment check in
// resolve_under is the definitive backstop; this rejects the obvious cases early.
static bool path_is_safe(const std::string& rel) {
    bool ret_val{};
    if (rel.find("..")   != std::string::npos) {
        ret_val = false;
    } else {
        if (rel.find('\0')   != std::string::npos) {
            ret_val = false;
        } else {
            if (rel.find('\\')   != std::string::npos) {
                ret_val = false;
            } else {
                if (!rel.empty() && rel[0] == '/') {
                    ret_val = false;
                } else {
                    ret_val = true;
                }
            }
        }
    }
    return ret_val;
}

// Strip the route's URL prefix from the request path; returns relative path.
// Empty prefix or "/" → return request path without leading slash.
static std::string strip_url_prefix(const std::string& url_prefix,
                                     const std::string& req_path) {
    std::string rel = req_path;
    if (!url_prefix.empty() && url_prefix != "/") {
        if (rel.rfind(url_prefix, 0) == 0) {
            rel = rel.substr(url_prefix.size());
        }
    }
    while (!rel.empty() && rel[0] == '/') { rel.erase(0, 1); }
    return rel;
}

static bool is_directory(const std::string& path) {
    struct stat st;
    bool ret_val = false;
    if (!(stat(path.c_str(), &st) != 0)) {
        ret_val = S_ISDIR(st.st_mode);
    }
    return ret_val;
}

static bool is_regular_file(const std::string& path) {
    struct stat st;
    bool ret_val = false;
    if (!(stat(path.c_str(), &st) != 0)) {
        ret_val = S_ISREG(st.st_mode);
    }
    return ret_val;
}

// Try to resolve a candidate file under one root directory.
// Returns absolute path on success, empty string otherwise.
// Canonical-containment backstop: resolve symlinks/./.. in BOTH paths and confirm
// the resolved file really lives under the resolved root.  Catches symlink escapes
// and any traversal that slipped past the string checks.  Both must exist.
static bool path_within_root(const std::string& root, const std::string& candidate) {
    char* const rp_root = realpath(root.c_str(), nullptr);
    bool ret_val{};
    if (rp_root == nullptr) {
        ret_val = false;
    } else {
        char* const rp_cand = realpath(candidate.c_str(), nullptr);
        if (rp_cand == nullptr) {
            aiml::rt::mem_release(rp_root);
            ret_val = false;
        } else {
            std::string r(rp_root);
            std::string c(rp_cand);
            aiml::rt::mem_release(rp_root); aiml::rt::mem_release(rp_cand);
            // the root itself
            if (c == r) {
                ret_val = true;
            } else {
                if (!r.empty() && r.back() != '/') { r += '/'; }
                ret_val = c.rfind(r, 0) == 0;                      // c starts with "<root>/"
            }
        }
    }
    return ret_val;
}

static std::string resolve_under(const std::string& root,
                                  const std::string& rel_path,
                                  const std::string& index_file) {
    std::string candidate = root;
    if (!candidate.empty() && candidate.back() != '/') { candidate += '/'; }
    candidate += rel_path;
    // Directory request → append index file
    bool directory_request = rel_path.empty() || (rel_path.back() == '/');
    if (!directory_request) { directory_request = is_directory(candidate); }
    if (directory_request) {
        if (!candidate.empty() && candidate.back() != '/') { candidate += '/'; }
        candidate += index_file;
    }
    // Must be a regular file AND canonically inside the served root (symlink-safe).
    if (is_regular_file(candidate)) {
        if (path_within_root(root, candidate)) { return candidate; }
    }
    return std::string();
}

// If-None-Match (RFC 9110 §13.1.2): `*`, or any listed tag equal to ours
// under weak comparison (a leading W/ is ignored).
static bool etag_matches(const char* header, const char* etag) {
    std::string h(header);
    size_t pos = 0;
    while (pos <= h.size()) {
        const size_t comma = h.find(',', pos);
        std::string tok = h.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        const size_t a = tok.find_first_not_of(" \t");
        const size_t b = tok.find_last_not_of(" \t");
        if (a != std::string::npos) {
            tok = tok.substr(a, b - a + 1);
            if (tok == "*") { return true; }
            if (tok.compare(0, 2, "W/") == 0) { tok = tok.substr(2); }
            if (tok == etag) { return true; }
        }
        if (comma == std::string::npos) { break; }
        pos = comma + 1;
    }
    return false;
}

// Serve a single file: status 200 + content-type + cache-control + body.
static void serve_file(AimlHttpResponse* resp,
                        const std::string& file_path,
                        const RouteEntry& route,
                        const char* range_header) {
    // Open + stat the file. We stream via sendfile() rather than reading
    // into a userspace buffer — this avoids per-request 10–100 MB heap
    // allocations and lets the kernel handle TCP back-pressure cleanly,
    // which matters when browsers (Firefox/Chrome fetch streams) drain
    // slowly. The previous read-all-then-send-all path worked for curl
    // but reliably broke browser fetch on bundles > ~30 MB.
    const int32_t ffd = ::open(file_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (ffd < 0) {
        resp->status = 500;
        resp->body   = xstrdup("file open failed");
        send_response(resp);
        return;
    }
    struct stat st;
    if (::fstat(ffd, &st) != 0 || !S_ISREG(st.st_mode)) {
        static_cast<void>(::close(ffd));
        resp->status = 500;
        resp->body   = xstrdup("file stat failed");
        send_response(resp);
        return;
    }
    const size_t total = static_cast<size_t>(st.st_size);
    bool not_modified = false;

    // A content-type chosen by the handler (resp.body_file path) wins over the
    // extension guess; srv.filesystem responses start without one.
    if (aiml_http_header_get(resp->headers, "content-type") == nullptr) {
        aiml_http_header_put(resp->headers, "content-type", mime_for_ext(file_path));
    }
    // We don't support keep-alive yet — tell HTTP/1.1 clients explicitly
    // so they don't try to reuse the connection.
    aiml_http_header_put(resp->headers, "connection", "close");
    // Advertise byte-range support so clients can resume / chunk large bundles
    // (the WASM client streams client.data in ranged chunks — big single
    // fetches OOM/abort on mobile browsers).
    aiml_http_header_put(resp->headers, "accept-ranges", "bytes");
    // Version tag (size + mtime) so a client can skip re-downloading an unchanged
    // file.  The WASM client caches the big bundle in IndexedDB keyed by this ETag;
    // browsers also use it for If-None-Match / If-Modified-Since revalidation.
    {
        std::array<char, 80> etag{};
        aiml::rt::text_write(etag.data(), sizeof(etag), "\"%llx-%llx\"",
                 static_cast<unsigned long long>(st.st_size),
                 static_cast<unsigned long long>(st.st_mtime));
        aiml_http_header_put(resp->headers, "etag", etag.data());
        // F32-2-66: a matching If-None-Match (the tag itself, one of a comma
        // list, a weak W/ form of it, or `*`) gets 304 with no body.
        if (resp->req_inm != nullptr && etag_matches(resp->req_inm, etag.data())) {
            not_modified = true;
        }
        std::array<char, 48> lm{}; struct tm gmt;
        const time_t mt = static_cast<time_t>(st.st_mtime);
        if (gmtime_r(&mt, &gmt) != nullptr) {
            static_cast<void>(strftime(lm.data(), sizeof(lm), "%a, %d %b %Y %H:%M:%S GMT", &gmt));
            aiml_http_header_put(resp->headers, "last-modified", lm.data());
        }
    }
    if (route.fs_cache_max_age > 0) {
        std::array<char, 64> cache_val{};
        aiml::rt::text_write(cache_val.data(), sizeof(cache_val),
                 "max-age=%d", route.fs_cache_max_age);
        aiml_http_header_put(resp->headers, "cache-control", cache_val.data());
    } else {
        // No explicit max-age → force ETag revalidation on every request rather
        // than letting the browser heuristically reuse a stale copy.  Without this,
        // a rebuilt client.js (loaded via a <script> tag) is served from cache while
        // the fresh client.wasm is fetched → EM_ASM address mismatch → crash.
        aiml_http_header_put(resp->headers, "cache-control", "no-cache");
    }

    if (not_modified) {
        static_cast<void>(::close(ffd));
        resp->status = 304;
        resp->head_only = 1;
        send_response(resp);
        return;
    }

    // ── Parse a single `Range: bytes=START-END` (START or END may be empty;
    // a "-N" suffix range means the last N bytes).  Multi-range is not
    // supported — we serve the whole file in that case.
    size_t range_start = 0;
    size_t range_end = (total > 0 ? total - 1 : 0);
    bool is_range = false;
    bool unsatisfiable = false;
    if (range_header != nullptr && total > 0) {
        const char* p = aiml::rt::str_find(range_header, "bytes=");
        if (p != nullptr && aiml::rt::str_find_char(range_header, ',') == nullptr) {
            p = &p[6];
            int64_t s = -1;
            int64_t e = -1;
            char* endp = nullptr;
            if (*p != '-') { s = aiml::rt::text_to_long_long(p, &endp, 10); p = endp; }
            if (*p == '-') { p++; if (*p != 0 && *p != ' ') { e = aiml::rt::text_to_long_long(p, &endp, 10); } }
            if (s < 0 && e >= 0) {                       // suffix: last e bytes
                const int64_t len = e > static_cast<int64_t>(total) ? static_cast<int64_t>(total) : e;
                range_start = total - static_cast<size_t>(len); range_end = total - 1;
                is_range = true;
            } else if (s >= 0) {
                range_start = static_cast<size_t>(s);
                range_end = (e >= 0 && static_cast<size_t>(e) < total) ? static_cast<size_t>(e) : total - 1;
                if (range_start >= total || range_start > range_end) { unsatisfiable = true; }
                else { is_range = true; }
            } else {
                // No other case.
            }
        }
    }

    resp->resp_sent = 1;
    const int32_t fd = resp->conn_fd;
    void* const ssl = resp->ssl;
    std::array<char, 32> cl_buf{};

    if (unsatisfiable) {
        resp->status = 416;
        std::array<char, 64> cr{}; aiml::rt::text_write(cr.data(), sizeof(cr), "bytes */%zu", total);
        aiml_http_header_put(resp->headers, "content-range", cr.data());
        aiml_http_header_put(resp->headers, "content-length", "0");
    } else {
        resp->status = is_range ? 206 : 200;
        if (is_range) {
            std::array<char, 96> cr{};
            aiml::rt::text_write(cr.data(), sizeof(cr), "bytes %zu-%zu/%zu",
                     range_start, range_end, total);
            aiml_http_header_put(resp->headers, "content-range", cr.data());
        }
        const size_t body_len = is_range ? (range_end - range_start + 1) : total;
        aiml::rt::text_write(cl_buf.data(), sizeof(cl_buf), "%zu", body_len);
        aiml_http_header_put(resp->headers, "content-length", cl_buf.data());
    }

    // Build + send the status line + headers.
    const char* const reason = http_reason(resp->status);
    std::string head = "HTTP/1.1 ";
    head += std::to_string(resp->status); head += " "; head += reason; head += "\r\n";
    for (int32_t i = 0; i < resp->headers->capacity; ++i) {
        if (resp->headers->occupied[i] == 0) { continue; }
        head += resp->headers->keys[i];
        head += ": ";
        head += resp->headers->values[i];
        head += "\r\n";
    }
    head += "\r\n";
    const bool head_sent = send_all_fd(fd, ssl, head.c_str(), static_cast<int>(head.size())) >= 0;

    if (!head_sent || unsatisfiable || resp->head_only != 0) { static_cast<void>(::close(ffd)); return; }

    // Stream the (possibly ranged) body. sendfile() needs a non-SSL fd; for
    // TLS routes we fall back to a read+SSL_write loop with a small buffer.
    const size_t body_off = is_range ? range_start : 0;
    const size_t body_len = is_range ? (range_end - range_start + 1) : total;
    if (body_len > 0) {
        if (ssl != nullptr) {
            std::array<char, 64 * 1024> buf{};
            // A failed seek would send the wrong bytes: send nothing, the client sees a short body.
            bool at_offset = true;
            if (body_off != 0) { at_offset = ::lseek(ffd, static_cast<off_t>(body_off), SEEK_SET) >= 0; }
            size_t remaining = at_offset ? body_len : 0;
            while (remaining > 0) {
                const ssize_t r = ::read(ffd, buf.data(),
                    remaining < sizeof(buf) ? remaining : sizeof(buf));
                if (r <= 0) { if (r < 0 && aiml::rt::last_error() == EINTR) { continue; } break; }
                if (send_all_fd(fd, ssl, buf.data(), static_cast<int>(r)) < 0) { break; }
                remaining -= static_cast<size_t>(r);
            }
        } else {
            off_t off = static_cast<off_t>(body_off);
            size_t remaining = body_len;
            while (remaining > 0) {
                const ssize_t n = ::sendfile(fd, ffd, &off, remaining);
                if (n < 0) {
                    if (aiml::rt::last_error() == EINTR || aiml::rt::last_error() == EAGAIN) { continue; }
                    // EPIPE / ECONNRESET / etc. — peer closed mid-stream.
                    aiml::rt::err_print(
                        "[http] serve_file: sendfile aborted at %zu/%zu "
                        "errno=%d (%s) path=%s\n",
                        body_len - remaining, body_len, aiml::rt::last_error(), aiml::rt::error_text(aiml::rt::last_error()),
                        file_path.c_str());
                    break;
                }
                if (n == 0) {
                    aiml::rt::err_print(
                        "[http] serve_file: sendfile returned 0 at %zu/%zu "
                        "path=%s\n", body_len - remaining, body_len,
                        file_path.c_str());
                    break;
                }
                remaining -= static_cast<size_t>(n);
            }
        }
    }
    static_cast<void>(::close(ffd));
}

static void fs_handle(const AimlHttpRequest* req, AimlHttpResponse* resp,
                       const RouteEntry& route) {
    std::string req_path = req->path != nullptr ? req->path : "/";
    // URL-decode BEFORE the traversal check so percent-encoded escapes
    // (e.g. %2e%2e%2f = "../", %00 = NUL) cannot slip past path_is_safe.
    std::string rel = url_decode(strip_url_prefix(route.fs_url_prefix, req_path));
    if (!path_is_safe(rel)) {
        resp->status = 400;
        resp->body   = xstrdup("Bad Request");
        send_response(resp);
        return;
    }
    const char* const range = aiml_http_header_get(req->req_headers, "range");

    // Try each directory in order, first hit wins.
    for (const auto& dir : route.fs_dirs) {
        std::string found = resolve_under(dir, rel, route.fs_index);
        if (!found.empty()) {
            serve_file(resp, found, route, range);
            return;
        }
    }

    // SPA fallback: serve the index from the first directory.
    if (route.fs_spa && !route.fs_dirs.empty()) {
        std::string found =
            resolve_under(route.fs_dirs.front(), "", route.fs_index);
        if (!found.empty()) {
            serve_file(resp, found, route, range);
            return;
        }
    }

    resp->status = 404;
    resp->body   = xstrdup("Not Found");
    send_response(resp);
}

/* ────────────────────────────────────────────────────────────────
 * Per-connection handler thread
 * ──────────────────────────────────────────────────────────────── */

struct ConnCtx {
    int32_t             fd;
    SSL*            ssl;
    AimlHttpServer* server;
    std::string     peer_ip;   // dotted/colon form of the connecting socket (v4 or v6)
};

// Decrements the live-connection counter on scope exit (both handler return paths).
struct ConnGuard {
    ConnGuard() = default;
    ConnGuard(const ConnGuard&) = delete;
    ConnGuard& operator=(const ConnGuard&) = delete;
    ConnGuard(ConnGuard&&) = delete;
    ConnGuard& operator=(ConnGuard&&) = delete;
    AimlHttpServer* srv;
    ~ConnGuard() { srv->active_conns.fetch_sub(1, std::memory_order_relaxed); }
};

// Non-blocking SSL_accept bounded by a total deadline (spec/32_2 §3.10).
static bool tls_accept_deadline(SSL* ssl, int32_t fd, int32_t timeout_ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const int32_t fl = fcntl(fd, F_GETFL, 0);
    static_cast<void>(fcntl(fd, F_SETFL, fl | O_NONBLOCK));
    bool ok = false;
    for (;;) {
        ERR_clear_error();
        const int32_t r = SSL_accept(ssl);
        if (r == 1) { ok = true; break; }
        const int32_t e = SSL_get_error(ssl, r);
        const int16_t ev = e == SSL_ERROR_WANT_READ ? POLLIN : e == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
        if (ev == 0) { break; }
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
            end - std::chrono::steady_clock::now()).count();
        struct pollfd pfd = { fd, ev, 0 };
        bool expired = rem <= 0;
        if (!expired) { expired = ::poll(&pfd, 1, static_cast<int>(rem)) <= 0; }
        if (expired) { break; }
    }
    static_cast<void>(fcntl(fd, F_SETFL, fl));
    return ok;
}

static void* handle_connection(void* arg) {
    ConnCtx* ctx = static_cast<ConnCtx*>(arg);
    int32_t fd = ctx->fd;
    SSL* ssl = ctx->ssl;
    AimlHttpServer* srv = ctx->server;
    std::string peer_ip = ctx->peer_ip;
    delete ctx;
    ConnGuard conn_guard{srv};   // decrements active_conns on every return path

    // Per-recv read timeout on the connection socket: a client that opens a
    // connection and then stalls will not pin this handler thread forever.
    int32_t to_secs = srv->read_timeout_secs > 0 ? srv->read_timeout_secs : 15;
    struct timeval rtv = { to_secs, 0 };
    static_cast<void>(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv)));

    // TLS handshake here, not on the accept loop: a silent client only stalls its own thread.
    if (srv->ssl_ctx != nullptr) {
        ssl = SSL_new(srv->ssl_ctx);
        bool accepted = ssl != nullptr;
        if (accepted) { accepted = SSL_set_fd(ssl, fd) == 1; }
        if (accepted) { accepted = tls_accept_deadline(ssl, fd, to_secs * 1000); }
        if (!accepted) {
            SSL_free(ssl); static_cast<void>(::close(fd));
            return nullptr;
        }
    }

    AimlHttpRequest* req = parse_http_request(fd, ssl, to_secs, srv->max_body_bytes,
                                              srv->spool_dir.c_str(), srv->spool_threshold, srv->spool_max);

    // Record the trusted socket peer IP (dotted) so req.client_ip() never has to
    // trust a spoofable X-Forwarded-For header. struct in_addr wants network order.
    req->peer_ip = xstrdup(peer_ip.c_str());

    // The client certificate, only when the handshake verified it against the
    // server's client CA (spec/32_2 §3.11).  Without a client CA configured
    // OpenSSL does not ask for one, so there is nothing here.
    bool peer_verified = false;
    if (ssl != nullptr) { peer_verified = SSL_get_verify_result(ssl) == X509_V_OK; }
    if (peer_verified) {
        X509* const pc = SSL_get1_peer_certificate(ssl);
        if (pc != nullptr) {
            req->peer_cert_pem = aiml_x509_pem_of(pc);
            X509_free(pc);
        }
    }

    // TLS on the plain listener (see parse_http_request): just close.
    if (req->reject_status == -1) {
        if (ssl != nullptr) { static_cast<void>(SSL_shutdown(ssl)); SSL_free(ssl); }
        static_cast<void>(::close(fd));
        free_request(req);
        return nullptr;
    }
    // Parser limit hit → send a clean protocol error and skip dispatch entirely.
    if (req->reject_status != 0) {
        AimlHttpResponse* er = static_cast<AimlHttpResponse*>(aiml_xcalloc(1, sizeof(AimlHttpResponse)));
        er->status  = req->reject_status;
        er->headers = aiml_http_map_new();
        er->conn_fd = fd;
        er->ssl     = ssl;
        // Security/default headers apply to parser-reject errors too (consistency).
        if (srv->default_headers != nullptr) {
            for (int32_t i = 0; i < srv->default_headers->capacity; ++i) {
                if (srv->default_headers->occupied[i] == 0) { continue; }
                aiml_http_header_put(er->headers, srv->default_headers->keys[i],
                                  srv->default_headers->values[i]);
            }
        }
        const char* msg = req->reject_status == 413 ? "Payload Too Large"
                        : req->reject_status == 431 ? "Request Header Fields Too Large"
                        : req->reject_status == 414 ? "URI Too Long"
                        : req->reject_status == 408 ? "Request Timeout"
                        : req->reject_status == 501 ? "Not Implemented"
                        : req->reject_status == 507 ? "Insufficient Storage"
                        : "Bad Request";
        er->body = xstrdup(msg);
        send_response(er);
        if (ssl != nullptr) { static_cast<void>(SSL_shutdown(ssl)); SSL_free(ssl); }
        static_cast<void>(::close(fd));
        free_response(er);
        free_request(req);
        return nullptr;
    }

    // Find matching route
    RouteEntry* matched = nullptr;
    for (auto& re : srv->routes) {
        if (re.method != "*" && re.method != req->method) { continue; }
        // Full pattern = prefix + pattern
        std::string full_pat = re.prefix + re.pattern;
        if (full_pat.empty()) { full_pat = "/"; }
        if (match_pattern(full_pat, req->path != nullptr ? req->path : "/", req->params)) {
            matched = &re;
            break;
        }
    }

    // Build response
    AimlHttpResponse* resp = static_cast<AimlHttpResponse*>(aiml_xcalloc(1, sizeof(AimlHttpResponse)));
    resp->status  = 200;
    resp->headers = aiml_http_map_new();
    resp->conn_fd = fd;
    resp->ssl     = ssl;
    if (const char* rng = aiml_http_header_get(req->req_headers, "range"); rng != nullptr) {
        resp->req_range = xstrdup(rng);
    }
    if (const char* inm = aiml_http_header_get(req->req_headers, "if-none-match"); inm != nullptr) {
        resp->req_inm = xstrdup(inm);
    }
    resp->head_only = (req->method != nullptr && aiml::rt::str_compare(req->method, "HEAD") == 0) ? 1 : 0;

    // Apply default server headers
    if (srv->default_headers != nullptr) {
        for (int32_t i = 0; i < srv->default_headers->capacity; ++i) {
            if (srv->default_headers->occupied[i] == 0) { continue; }
            aiml_http_header_put(resp->headers,
                srv->default_headers->keys[i],
                srv->default_headers->values[i]);
        }
    }

    // Run global middlewares
    for (void* mw : srv->global_mw) {
        if (resp->resp_sent != 0) { break; }
        (reinterpret_cast<AimlHandlerFn>(mw))(req, resp);
    }

    if (resp->resp_sent == 0 && matched != nullptr) {
        // Run group middleware
        if (matched->group_mw != nullptr) {
            if (resp->resp_sent == 0) {
                (reinterpret_cast<AimlHandlerFn>(matched->group_mw))(req, resp);
            }
        }
        // Run handler — filesystem route or regular function pointer.
        if (resp->resp_sent == 0) {
            if (matched->is_fs) {
                fs_handle(req, resp, *matched);
            } else if (matched->handler != nullptr) {
                (reinterpret_cast<AimlHandlerFn>(matched->handler))(req, resp);
            } else {
                // No other case.
            }
        }
    }

    // Auto-send 404 or 500 if nothing sent
    if (resp->resp_sent == 0) {
        resp->status = matched != nullptr ? 500 : 404;
        resp->body   = matched != nullptr ? xstrdup("Internal Server Error")
                               : xstrdup("Not Found");
        send_response(resp);
    }

    // Close connection — graceful half-close pattern. Without this,
    // ::close(fd) on a socket where the kernel receive queue still
    // contains any unread bytes (e.g. trailing newlines / pipelined
    // bytes from HTTP/1.1 clients) triggers a TCP RST instead of FIN.
    // RST mid-stream aborts the peer's fetch body reader — visible in
    // browsers as "Unexpected error while handling …" when downloading
    // large response bodies. curl is tolerant of this and works
    // anyway; Firefox/Chrome fetch streams are not.
    if (ssl != nullptr) {
        static_cast<void>(SSL_shutdown(ssl));
        SSL_free(ssl);
    }
    static_cast<void>(::shutdown(fd, SHUT_WR));
    {
        struct timeval tv = {1, 0};
        static_cast<void>(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
        std::array<char, 256> drain{};
        while (::recv(fd, drain.data(), sizeof(drain), 0) > 0) { /* discard */ }
    }
    static_cast<void>(::close(fd));

    free_request(req);
    free_response(resp);
    return nullptr;
}

/* ────────────────────────────────────────────────────────────────
 * http_server_handle API
 * ──────────────────────────────────────────────────────────────── */

// Minimal one-shot status line for connections rejected before dispatch (plain
// HTTP only — on a TLS listener the client speaks TLS first, so we just close).
static void send_raw_status(int32_t fd, int32_t code, const char* reason) {
    std::array<char, 160> buf{};
    const int32_t n = aiml::rt::text_format(buf.data(), sizeof(buf),
        "HTTP/1.1 %d %s\r\nConnection: close\r\nContent-Length: 0\r\n\r\n", code, reason);
    // Best effort: the connection is closed right after, a lost status line changes nothing.
    if (n > 0) { static_cast<void>(::send(fd, buf.data(), static_cast<size_t>(n), MSG_NOSIGNAL)); }
}

/* Peer address → string, any family.  A dual-stack listener (spec/32_4 §1.1)
 * delivers IPv4 peers V4-MAPPED (::ffff:a.b.c.d); unwrap those so a rate-limit
 * key or client_ip() reads the same whichever stack the client arrived on. */
static std::string http_render_peer_ip(const struct sockaddr* sa) {
    std::array<char, INET6_ADDRSTRLEN> buf = {0};
    std::string ret_val{};
    if (sa == nullptr) {
        ret_val = std::string();
    } else {
        if (sa->sa_family == AF_INET) {
            const auto* const a4 = reinterpret_cast<const struct sockaddr_in*>(sa);
            static_cast<void>(inet_ntop(AF_INET, &a4->sin_addr, buf.data(), sizeof(buf)));
        } else if (sa->sa_family == AF_INET6) {
            const auto* const a6 = reinterpret_cast<const struct sockaddr_in6*>(sa);
            if (IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr)) {
                struct in_addr v4{};
                aiml::rt::mem_copy(&v4, &reinterpret_cast<const uint8_t*>(&a6->sin6_addr)[12], 4);
                static_cast<void>(inet_ntop(AF_INET, &v4, buf.data(), sizeof(buf)));
            } else {
                static_cast<void>(inet_ntop(AF_INET6, &a6->sin6_addr, buf.data(), sizeof(buf)));
            }
        } else {
            // No other case.
        }
        ret_val = std::string(buf.data());
    }
    return ret_val;
}

// Per-IP fixed-window rate limit. Returns true if the connection is allowed.
// Prunes stale windows when the table grows, so unique-IP floods stay bounded.
static bool rate_allow(AimlHttpServer* srv, const std::string& ip) {
    bool ret_val = true;
    if (!(srv->rate_max <= 0)) {
        const time_t now = time(nullptr);
        std::lock_guard<std::mutex> g(srv->rate_mtx);
        if (srv->rate_map.size() > 4096) {
            for (auto it = srv->rate_map.begin(); it != srv->rate_map.end(); ) {
                if (now - it->second.first >= srv->rate_window_secs) { it = srv->rate_map.erase(it); }
                else { ++it; }
            }
        }
        auto& e = srv->rate_map[ip];
        if (now - e.first >= srv->rate_window_secs) { e.first = now; e.second = 0; }
        e.second++;
        ret_val = e.second <= srv->rate_max;
    }
    return ret_val;
}

/* One accepted connection: rejected by the per-IP rate limit or the connection
   cap, otherwise handed to its own thread. */
static void accept_one(AimlHttpServer* srv, int32_t cfd, const sockaddr_storage& addr) {
    const std::string peer_ip = http_render_peer_ip(reinterpret_cast<const sockaddr*>(&addr));
    if (!rate_allow(srv, peer_ip)) {
        // Per-IP rate limit — reject before spending a thread or TLS handshake.
        if (srv->ssl_ctx == nullptr) { send_raw_status(cfd, 429, "Too Many Requests"); }
        static_cast<void>(::close(cfd));
        aiml::rt::err_print("[http] rate-limit: rejected %s (>%d/%ds)\n",
                peer_ip.c_str(), srv->rate_max, srv->rate_window_secs);
    } else if (srv->max_conns > 0 &&
               srv->active_conns.load(std::memory_order_relaxed) >= srv->max_conns) {
        // Concurrent-connection cap — bound thread/resource growth under load.
        if (srv->ssl_ctx == nullptr) { send_raw_status(cfd, 503, "Service Unavailable"); }
        static_cast<void>(::close(cfd));
        aiml::rt::err_print("[http] conn-cap: rejected %s (active=%d max=%d)\n",
                peer_ip.c_str(),
                srv->active_conns.load(std::memory_order_relaxed), srv->max_conns);
    } else {
        srv->active_conns.fetch_add(1, std::memory_order_relaxed);
        ConnCtx* c = new ConnCtx{cfd, nullptr, srv, peer_ip};
        pthread_t tid{};
        if (pthread_create(&tid, nullptr, &handle_connection, c) != 0) {
            // No thread for the connection: hand back its slot and close it.
            srv->active_conns.fetch_sub(1, std::memory_order_relaxed);
            static_cast<void>(::close(cfd));
            delete c;
        } else {
            static_cast<void>(pthread_detach(tid));
        }
    }
}

static void* accept_loop(void* arg) {
    AimlHttpServer* srv = static_cast<AimlHttpServer*>(arg);
    while (srv->running != 0) {
        struct sockaddr_storage addr{};
        socklen_t len = sizeof(addr);
        const int32_t cfd = ::accept4(srv->listen_fd, reinterpret_cast<sockaddr*>(&addr), &len, SOCK_CLOEXEC);
        if (cfd >= 0) {
            accept_one(srv, cfd, addr);
        } else if (srv->running == 0) {
            break;                              // accept failed because the server stops
        } else {
            // A failed accept while running: try the next one.
        }
    }
    return nullptr;
}
}  // namespace

extern "C" void* aiml_http_server(const char* host, int32_t port) {
    static_cast<void>(signal(SIGPIPE, SIG_IGN));
    /* spec/32_4 §1.1: a wildcard bind opens ONE dual-stack AF_INET6 socket so the
     * host answers on both stacks.  AF_INET-only meant a page served under a name
     * with an AAAA record was refused over IPv6 — silently, because the connection
     * never reached this server. */
    const bool wildcard = host == nullptr || *host == 0 || aiml::rt::str_compare(host, "0.0.0.0") == 0
                       || aiml::rt::str_compare(host, "::") == 0 || aiml::rt::str_compare(host, "*") == 0;
    int32_t fd = -1;
    if (wildcard) {
        fd = ::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            int32_t yes = 1;
            int32_t no = 0;
            static_cast<void>(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)));
            static_cast<void>(setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no)));
            struct sockaddr_in6 a6{};
            a6.sin6_family = AF_INET6;
            a6.sin6_addr   = in6addr_any;
            a6.sin6_port   = htons(static_cast<uint16_t>(port));
            bool listening = ::bind(fd, reinterpret_cast<sockaddr*>(&a6), sizeof(a6)) >= 0;
            if (listening) { listening = ::listen(fd, 128) >= 0; }
            if (!listening) { static_cast<void>(::close(fd)); fd = -1; }
        }
    }
    if (fd < 0) {
        char ps[16]{}; aiml::rt::text_write(ps, sizeof(ps), "%d", port);
        struct addrinfo hints{};
        struct addrinfo *res = nullptr;
        hints.ai_family   = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags    = AI_PASSIVE;
        if (getaddrinfo(wildcard ? nullptr : host, ps, &hints, &res) != 0 || res == nullptr) { return nullptr; }
        for (struct addrinfo* ai = res; ai != nullptr && fd < 0; ai = ai->ai_next) {
            const int32_t cand = ::socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (cand < 0) { continue; }
            int32_t yes = 1;
            static_cast<void>(setsockopt(cand, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)));
            bool listening = ::bind(cand, ai->ai_addr, ai->ai_addrlen) == 0;
            if (listening) { listening = ::listen(cand, 128) == 0; }
            if (listening) { fd = cand; }
            else { static_cast<void>(::close(cand)); }
        }
        freeaddrinfo(res);
    }
    if (fd < 0) { return nullptr; }
    AimlHttpServer* const srv = new AimlHttpServer();
    srv->listen_fd       = fd;
    srv->default_headers = aiml_http_map_new();
    return srv;
}

extern "C" void* aiml_http_server_tls(const char* host, int32_t port,
                                       const char* cert_path, const char* key_path) {
    AimlHttpServer* const srv = static_cast<AimlHttpServer*>(aiml_http_server(host, port));
    if (srv == nullptr) { return nullptr; }
    // Modern, thread-safe one-time OpenSSL init (mirrors tls_runtime.cpp).
    static std::once_flag s_http_ssl_init;
    std::call_once(s_http_ssl_init, []{
        static_cast<void>(OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS | OPENSSL_INIT_LOAD_CRYPTO_STRINGS, nullptr));
    });
    SSL_CTX* const ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == nullptr) { delete srv; return nullptr; }
    // Hardened server defaults shared with the WSS server (see tls_runtime.cpp):
    // min TLS 1.2, no SSLv2/3/TLS1.0/1.1, no compression, server cipher preference.
    aiml_tls_harden_server_ctx(ctx);
    bool loaded = SSL_CTX_use_certificate_chain_file(ctx, cert_path) > 0;
    if (loaded) { loaded = SSL_CTX_use_PrivateKey_file(ctx, key_path, SSL_FILETYPE_PEM) > 0; }
    if (!loaded) {
        SSL_CTX_free(ctx); delete srv; return nullptr;
    }
    srv->ssl_ctx = ctx;
    return srv;
}

// Enable mutual-TLS on an HTTPS server: require every client to present a
// certificate signed by the CA bundle at `ca_path` (PEM). Must be called on a
// server created via aiml_http_server_tls (an SSL_CTX must already exist).
// Returns 0 on success, -1 if the server is non-TLS or the CA cannot be loaded.
extern "C" int32_t aiml_http_server_require_client_cert(void* srv_ptr, const char* ca_path) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr || s->ssl_ctx == nullptr) { return -1; }
    return aiml_tls_require_client_cert(s->ssl_ctx, ca_path);
}

extern "C" int32_t aiml_http_server_request_client_cert(void* srv_ptr, const char* ca_path) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr || s->ssl_ctx == nullptr) { return -1; }
    return aiml_tls_request_client_cert(s->ssl_ctx, ca_path);
}

extern "C" void aiml_http_server_route(void* srv_ptr, const char* method,
                                        const char* pattern, void* handler_fn) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr || handler_fn == nullptr) { return; }
    RouteEntry re;
    re.method   = method != nullptr ? method : "*";
    re.pattern  = pattern != nullptr ? pattern : "/";
    re.handler  = handler_fn;
    re.group_mw = nullptr;
    s->routes.push_back(re);
}

extern "C" void aiml_http_server_use(void* srv_ptr, void* mw_fn) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr || mw_fn == nullptr) { return; }
    s->global_mw.push_back(mw_fn);
}

extern "C" void* aiml_http_server_group(void* srv_ptr, const char* prefix,
                                         void* mw_fn) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr) { return nullptr; }
    AimlHttpRoute* const r = new AimlHttpRoute();
    r->server     = s;
    r->prefix     = prefix != nullptr ? prefix : "";
    r->middleware = mw_fn;
    return r;
}

extern "C" void aiml_http_server_set_header(void* srv_ptr, const char* name, const char* val) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr || name == nullptr) { return; }
    aiml_http_header_put(s->default_headers, name, val);
}

// Configure the request-read timeout (seconds): the per-recv socket timeout AND
// the total request-read deadline (slowloris defence).  <= 0 keeps the default.
extern "C" void aiml_http_server_set_timeout(void* srv_ptr, int32_t secs) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr || secs <= 0) { return; }
    s->read_timeout_secs = secs;
}

// Configure the request body cap in bytes (default 8 MiB). Values above
// INT32_MAX-1 are clamped because AIML buffers carry an i32 size. <= 0 keeps
// the current cap.
extern "C" void aiml_http_server_set_max_body(void* srv_ptr, int64_t bytes) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr || bytes <= 0) { return; }
    const int64_t cap = static_cast<int64_t>(INT32_MAX) - 1;
    s->max_body_bytes = static_cast<long>(bytes > cap ? cap : bytes);
}

// Spool request bodies above `threshold` bytes (and chunked bodies once they
// grow past it) to temp files in `dir`; `max_bytes` caps spooled bodies
// (<= 0 keeps the memory cap from set_max_body).  threshold <= 0 or an empty
// dir turns spooling off.
extern "C" void aiml_http_server_set_spool(void* srv_ptr, const char* dir,
                                           int64_t threshold, int64_t max_bytes) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr) { return; }
    s->spool_dir       = dir != nullptr ? dir : "";
    s->spool_threshold = threshold > 0 ? threshold : 0;
    s->spool_max       = max_bytes > 0 ? max_bytes : 0;
}

// Cap concurrent handler threads. n <= 0 → unlimited. Over the cap, new
// connections are rejected (503 on plain HTTP, immediate close on TLS) without
// spawning a thread — bounds resource growth under load / connection floods.
extern "C" void aiml_http_server_set_max_connections(void* srv_ptr, int32_t n) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr) { return; }
    s->max_conns = n > 0 ? n : 0;
}

// Per-IP fixed-window rate limit: at most max_per_window connections per
// window_secs from one IP; excess is rejected (429 on plain HTTP) before any
// thread/TLS work. max_per_window <= 0 disables it; window_secs <= 0 → 60s.
extern "C" void aiml_http_server_set_rate_limit(void* srv_ptr,
                                                 int32_t max_per_window, int32_t window_secs) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr) { return; }
    s->rate_max          = max_per_window > 0 ? max_per_window : 0;
    s->rate_window_secs  = window_secs > 0 ? window_secs : 60;
}

// Enable a conservative bundle of browser-facing security response headers on every
// response (opt-in, since e.g. X-Frame-Options can break legitimate embedding).
// hsts != 0 also adds Strict-Transport-Security (only meaningful behind HTTPS/TLS).
// Existing values set via set_header win (put-if-absent), so callers can override.
extern "C" void aiml_http_server_secure_headers(void* srv_ptr, int32_t hsts) {
    AimlHttpServer* s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr) { return; }
    if (s->default_headers == nullptr) { s->default_headers = aiml_http_map_new(); }
    auto put_if_absent = [&](const char* k, const char* v) {
        if (aiml_http_header_get(s->default_headers, k) == nullptr) {
            aiml_http_header_put(s->default_headers, k, v);
        }
    };
    put_if_absent("X-Content-Type-Options", "nosniff");
    put_if_absent("X-Frame-Options",        "DENY");
    put_if_absent("Referrer-Policy",        "no-referrer");
    if (hsts != 0) {
        put_if_absent("Strict-Transport-Security", "max-age=31536000; includeSubDomains");
    }
}

extern "C" void aiml_http_server_start(void* srv_ptr) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr || s->listen_fd < 0) { return; }
    s->running = 1;
    static_cast<void>(accept_loop(s)); // blocking
}

extern "C" void* aiml_http_server_start_async(void* srv_ptr) {
    // Returns a thread_handle* — matching layout {i64 tid, i8 joined, i8 detached}
    struct ThreadHandle { int64_t tid; int8_t joined; int8_t detached; };
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr) { return nullptr; }
    s->running = 1;
    ThreadHandle* const h = static_cast<ThreadHandle*>(aiml_xcalloc(1, sizeof(ThreadHandle)));
    pthread_t tid{};
    if (pthread_create(&tid, nullptr, &accept_loop, s) != 0) {
        // No thread: the handle counts as detached, so a join raises
        // InvalidThreadStateException instead of joining thread id 0.
        static_cast<void>(aiml::rt::file_print(stderr, "[aiml] http: cannot start the server thread\n"));
        s->running = 0;
        h->detached = 1;
        return h;
    }
    s->accept_tid = tid;
    h->tid = static_cast<int64_t>(tid);
    return h;
}

extern "C" void aiml_http_server_stop(void* srv_ptr) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr) { return; }
    s->running = 0;
    static_cast<void>(::shutdown(s->listen_fd, SHUT_RDWR));
    static_cast<void>(::close(s->listen_fd));
    s->listen_fd = -1;
}

// Build a RouteEntry for filesystem serving from prefix/dirs/opts.
// dirs_list is an AimlList of `path` (char* per entry).
namespace {
static RouteEntry build_fs_route(const char* prefix, void* dirs_list,
                                  void* opts, const std::string& group_prefix,
                                  void* group_mw) {
    struct AimlList { int32_t size; int32_t capacity; void* data; };
    RouteEntry re;
    re.method   = "GET";
    re.is_fs    = true;
    re.handler  = nullptr;
    re.group_mw = group_mw;
    re.prefix   = group_prefix;
    re.fs_url_prefix = group_prefix + (prefix != nullptr ? prefix : "/");

    // Route pattern: prefix + /* (catch-all under prefix)
    std::string pat = prefix != nullptr ? prefix : "/";
    if (pat.empty()) { pat = "/"; }
    if (pat.back() == '/') { pat += "*"; }
    else { pat += "/*"; }
    re.pattern = pat;

    // Copy directory list
    if (dirs_list != nullptr) {
        AimlList* const l = static_cast<AimlList*>(dirs_list);
        char** const items = static_cast<char**>(l->data);
        for (int32_t i = 0; i < l->size; ++i) {
            if (items != nullptr && items[i] != nullptr) { re.fs_dirs.emplace_back(items[i]); }
        }
    }

    // Copy fs_options
    if (opts != nullptr) {
        AimlFsOptions* const o = static_cast<AimlFsOptions*>(opts);
        if (o->index != nullptr && *o->index != 0) { re.fs_index = o->index; }
        re.fs_spa = (o->spa != 0);
        re.fs_cache_max_age = o->cache_max_age;
    }
    return re;
}
}  // namespace

extern "C" void aiml_http_server_filesystem(void* srv_ptr, const char* prefix,
                                              void* dirs_list, void* opts) {
    AimlHttpServer* const s = static_cast<AimlHttpServer*>(srv_ptr);
    if (s == nullptr) { return; }
    RouteEntry re = build_fs_route(prefix, dirs_list, opts,
                                     /*group_prefix=*/"", /*group_mw=*/nullptr);
    s->routes.push_back(re);
}

/* ────────────────────────────────────────────────────────────────
 * http_route_handle API
 * ──────────────────────────────────────────────────────────────── */

extern "C" void aiml_http_route_route(void* route_ptr, const char* method,
                                       const char* pattern, void* handler_fn) {
    AimlHttpRoute* const r = static_cast<AimlHttpRoute*>(route_ptr);
    if (r == nullptr || r->server == nullptr || handler_fn == nullptr) { return; }
    RouteEntry re;
    re.method   = method != nullptr ? method : "*";
    re.pattern  = pattern != nullptr ? pattern : "/";
    re.handler  = handler_fn;
    re.group_mw = r->middleware;
    re.prefix   = r->prefix;
    r->server->routes.push_back(re);
}

extern "C" void aiml_http_route_use(void* route_ptr, void* mw_fn) {
    AimlHttpRoute* const r = static_cast<AimlHttpRoute*>(route_ptr);
    if (r == nullptr || r->server == nullptr) { return; }
    r->server->global_mw.push_back(mw_fn); // add to global for now
}

extern "C" void* aiml_http_route_group(void* route_ptr, const char* prefix,
                                        void* mw_fn) {
    AimlHttpRoute* const r = static_cast<AimlHttpRoute*>(route_ptr);
    if (r == nullptr) { return nullptr; }
    AimlHttpRoute* const sub = new AimlHttpRoute();
    sub->server     = r->server;
    sub->prefix     = r->prefix + (prefix != nullptr ? prefix : "");
    sub->middleware = mw_fn;
    return sub;
}

extern "C" void aiml_http_route_filesystem(void* route_ptr, const char* prefix,
                                             void* dirs_list, void* opts) {
    AimlHttpRoute* const r = static_cast<AimlHttpRoute*>(route_ptr);
    if (r == nullptr || r->server == nullptr) { return; }
    RouteEntry re = build_fs_route(prefix, dirs_list, opts,
                                     r->prefix, r->middleware);
    r->server->routes.push_back(re);
}

/* ────────────────────────────────────────────────────────────────
 * fs_options
 * ──────────────────────────────────────────────────────────────── */

extern "C" void* aiml_fs_options_new(void) {
    AimlFsOptions* const o = static_cast<AimlFsOptions*>(aiml_xcalloc(1, sizeof(AimlFsOptions)));
    o->index         = xstrdup("index.html");
    o->spa           = 0;
    o->cache_max_age = 0;
    return o;
}

extern "C" void aiml_fs_options_set_index(void* opts, const char* index) {
    if (opts == nullptr) { return; }
    AimlFsOptions* const o = static_cast<AimlFsOptions*>(opts);
    aiml::rt::mem_release(o->index);
    o->index = xstrdup(index);
}

extern "C" void aiml_fs_options_set_spa(void* opts, int8_t spa) {
    if (opts == nullptr) { return; }
    static_cast<AimlFsOptions*>(opts)->spa = spa;
}

extern "C" void aiml_fs_options_set_cache_max_age(void* opts, int32_t max_age) {
    if (opts == nullptr) { return; }
    static_cast<AimlFsOptions*>(opts)->cache_max_age = max_age;
}

/* ────────────────────────────────────────────────────────────────
 * http_response_handle setters (server-side)
 * ──────────────────────────────────────────────────────────────── */

extern "C" void aiml_http_resp_set_status(void* resp, int32_t status) {
    if (resp == nullptr) { return; }
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp);
    r->status = status;
    r->ok     = (status >= 200 && status < 300) ? 1 : 0;
}

extern "C" void aiml_http_resp_set_body(void* resp, const char* body) {
    if (resp == nullptr) { return; }
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp);
    aiml::rt::mem_release(r->body);
    r->body = xstrdup(body);
}

// A cookie name/value must not carry control chars or the delimiters we use to
// build the header — otherwise an attacker-controlled value could inject extra
// headers (HTTP response splitting) or forge attributes.
namespace {
static bool cookie_token_safe(const char* s) {
    if (s == nullptr) { return false; }
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p != 0; ++p) {
        if (*p < 0x20 || *p == 0x7f) { return false; }   // CTLs incl. CR/LF
        if (*p == ';' || *p == ',' || *p == ' ')     { return false; }   // cookie delimiters
    }
    return true;
}
}  // namespace

// resp.set_cookie(name, value, max_age, same_site): append a Set-Cookie header with
// secure-by-default attributes — Path=/, HttpOnly, Secure, SameSite (default "Lax").
// max_age >= 0 → persistent cookie with Max-Age; max_age < 0 → session cookie.
// Rejects (no-op) names/values that would allow header injection.
extern "C" void aiml_http_resp_set_cookie(void* resp, const char* name, const char* value,
                                          int32_t max_age, const char* same_site) {
    AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp);
    if (r == nullptr || !cookie_token_safe(name) || !cookie_token_safe(value)) { return; }

    const char* ss = (same_site != nullptr && *same_site != 0) ? same_site : "Lax";
    // Only allow the three valid SameSite tokens; anything else falls back to Lax.
    if (aiml::rt::str_compare(ss, "Strict") != 0 && aiml::rt::str_compare(ss, "Lax") != 0 && aiml::rt::str_compare(ss, "None") != 0) {
        ss = "Lax";
    }

    std::string c = std::string(name) + "=" + value + "; Path=/; HttpOnly; Secure; SameSite=" + ss;
    if (max_age >= 0) { c += "; Max-Age="; c += std::to_string(max_age); }

    char** const grown = static_cast<char**>(
        aiml::rt::mem_resize(r->set_cookies, sizeof(char*) * (r->n_set_cookies + 1)));
    if (grown == nullptr) { return; }
    r->set_cookies = grown;
    r->set_cookies[r->n_set_cookies] = xstrdup(c.c_str()); ++r->n_set_cookies;
}

extern "C" void aiml_http_resp_set_body_bytes(void* resp, void* buf) {
    if (resp == nullptr) { return; }
    static_cast<AimlHttpResponse*>(resp)->body_bytes = buf;
}

extern "C" void* aiml_http_resp_get_headers(void* resp) {
    if (resp == nullptr) { return nullptr; }
    return static_cast<AimlHttpResponse*>(resp)->headers;
}

/* ────────────────────────────────────────────────────────────────
 * http_request_handle getters
 * ──────────────────────────────────────────────────────────────── */

// method/path/body: return refcounted copies (aiml_str_dup) so they are lifetime-
// safe if referenced past the request's own free — consistent with aiml_http_resp_body.
// NEVER nullptr: for "nothing there" an aiml `string` has the EMPTY string.  A
// request without Content-Length (every GET) left `req->body` null, and a perfectly
// correct `- set: [body, req.body]` then died in strlen(nullptr).
extern "C" char* aiml_http_req_method(void* req) {
    const char* const v = req != nullptr ? static_cast<AimlHttpRequest*>(req)->method : nullptr;
    return aiml_str_dup(v != nullptr ? v : "");
}

extern "C" char* aiml_http_req_path(void* req) {
    const char* const v = req != nullptr ? static_cast<AimlHttpRequest*>(req)->path : nullptr;
    return aiml_str_dup(v != nullptr ? v : "");
}

// req.body_path — temp file of a spooled body (srv.set_spool), or NULL when the
// body is in memory.  The file is removed after the handler returns unless the
// handler moved it (io.rename) — that is how a large upload is kept.
extern "C" char* aiml_http_req_body_path(void* req) {
    AimlHttpRequest* const r = static_cast<AimlHttpRequest*>(req);
    return (r != nullptr && r->body_path != nullptr) ? xstrdup(r->body_path) : nullptr;
}

// req.body_len — exact body length in bytes (in memory or spooled).
extern "C" int64_t aiml_http_req_body_len(void* req) {
    AimlHttpRequest* const r = static_cast<AimlHttpRequest*>(req);
    return r != nullptr ? r->body_len : 0;
}

extern "C" char* aiml_http_req_body(void* req) {
    const char* const v = req != nullptr ? static_cast<AimlHttpRequest*>(req)->body : nullptr;
    return aiml_str_dup(v != nullptr ? v : "");
}

// req.body_bytes — binary-safe copy of the raw request body as a fresh
// AimlBuffer header { i32 size, i32 cap, i32 rIdx, i32 wIdx, char* data }.
// The caller copies the header by value and frees it; `data` is owned by the
// resulting AIML buffer<u8>. An empty body yields a zero-length buffer.
extern "C" void* aiml_http_req_body_bytes(void* req) {
    AimlHttpRequest* const r = static_cast<AimlHttpRequest*>(req);
    int64_t len = (r != nullptr && r->body != nullptr) ? r->body_len : 0;
    // Spooled body: load the file (the caller asked for bytes in memory).
    std::string spooled;
    if (r != nullptr && r->body == nullptr && r->body_path != nullptr && r->body_len > 0 && r->body_len < INT32_MAX - 1) {
        FILE* const f = aiml::rt::file_open(r->body_path, "rb");
        if (f != nullptr) {
            spooled.resize(static_cast<size_t>(r->body_len));
            const size_t got = aiml::rt::file_read(&spooled[0], 1, spooled.size(), f);
            static_cast<void>(aiml::rt::file_close(f));
            spooled.resize(got);
            len = static_cast<int64_t>(got);
        }
    }
    if (len < 0 || len > INT32_MAX - 1) { len = 0; }
    AimlBuf* const b = static_cast<AimlBuf*>(aiml::rt::mem_alloc_zeroed(1, sizeof(AimlBuf)));
    if (b == nullptr) { return nullptr; }
    b->data = static_cast<char*>(aiml::rt::mem_alloc(static_cast<size_t>(len) + 1));
    if (b->data == nullptr) { aiml::rt::mem_release(b); return nullptr; }
    if (len > 0) { aiml::rt::mem_copy(b->data, spooled.empty() ? r->body : spooled.data(), static_cast<size_t>(len)); }
    b->data[len] = '\0';
    b->sz   = static_cast<int32_t>(len);
    b->cap  = static_cast<int32_t>(len);
    b->wIdx = static_cast<int32_t>(len);
    return b;
}

extern "C" void* aiml_http_req_url(void* req) {
    return req != nullptr ? static_cast<AimlHttpRequest*>(req)->url : nullptr;
}

extern "C" void* aiml_http_req_params(void* req) {
    return req != nullptr ? static_cast<AimlHttpRequest*>(req)->params : nullptr;
}

extern "C" void* aiml_http_req_cookies(void* req) {
    return req != nullptr ? static_cast<AimlHttpRequest*>(req)->cookies : nullptr;
}

/* ────────────────────────────────────────────────────────────────
 * http_client_handle setters
 * ──────────────────────────────────────────────────────────────── */

extern "C" void aiml_http_client_set_body(void* client, const char* body) {
    if (client == nullptr) { return; }
    AimlHttpClient* const c = static_cast<AimlHttpClient*>(client);
    aiml::rt::mem_release(c->body);
    c->body = xstrdup(body);
}

// client.free() — releases a request handle (headers, body, method, body_file).
// The url belongs to the caller's `url` value and is not touched.  Null-safe.
extern "C" void aiml_http_client_free(void* client) {
    if (client == nullptr) { return; }
    AimlHttpClient* const c = static_cast<AimlHttpClient*>(client);
    aiml_http_map_free(c->headers);
    aiml_url_free(c->url);   // client_new took ownership of the parsed url (spec/32_2)
    aiml::rt::mem_release(c->body);
    aiml::rt::mem_release(c->method);
    aiml::rt::mem_release(c->body_file);
    aiml::rt::mem_release(c->download_to);
    aiml::rt::mem_release(c->proxy);
    aiml::rt::mem_release(c);
}

namespace {
static void replace_text(char*& slot, const char* text) {
    aiml::rt::mem_release(slot);
    slot = (text != nullptr && *text != 0) ? xstrdup(text) : nullptr;
}
}  // namespace

// client.download_to = path — a 2xx body is streamed into `path` (staged as
// <path>.part, renamed when complete); other answers stay in memory.
extern "C" void aiml_http_client_set_download_to(void* client, const char* path) {
    if (client != nullptr) { replace_text(static_cast<AimlHttpClient*>(client)->download_to, path); }
}

// client.proxy = "" (environment) | "direct" | "http://[user:pass@]host:port"
extern "C" void aiml_http_client_set_proxy(void* client, const char* proxy) {
    if (client != nullptr) { replace_text(static_cast<AimlHttpClient*>(client)->proxy, proxy); }
}

// client.max_redirects = n — redirects followed (0 = the 3xx is the answer).
extern "C" void aiml_http_client_set_max_redirects(void* client, int32_t count) {
    if (client != nullptr) { static_cast<AimlHttpClient*>(client)->max_redirects = count < 0 ? 0 : count; }
}

// client.body_file = path — stream the request body from a file (binary-safe).
extern "C" void aiml_http_client_set_body_file(void* client, const char* path) {
    if (client != nullptr) { replace_text(static_cast<AimlHttpClient*>(client)->body_file, path); }
}

extern "C" void aiml_http_client_set_timeout(void* client, int32_t timeout_ms) {
    if (client == nullptr) { return; }
    static_cast<AimlHttpClient*>(client)->timeout = timeout_ms;
}

extern "C" void aiml_http_client_set_stream(void* client, int8_t stream) {
    if (client == nullptr) { return; }
    static_cast<AimlHttpClient*>(client)->stream = stream;
}

extern "C" void* aiml_http_client_get_headers(void* client) {
    if (client == nullptr) { return nullptr; }
    return static_cast<AimlHttpClient*>(client)->headers;
}
