#pragma once
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

// ── ws_handle: opaque AimlWs* ─────────────────────────────────────────────────
// Used for both ws:// (plain TCP) and wss:// (TLS) WebSockets.
// Client frames are masked (RFC 6455 §5.3); server frames are unmasked.

// ── Client ────────────────────────────────────────────────────────────────────
void*   aiml_ws_connect(const char* host, int32_t port, const char* path);
// Same, but the whole connect (TCP + HTTP upgrade, + TLS for wss) is bounded by
// timeout_ms.  mirror.connect_timeout routes through these (spec/44_5 §3.3).
void*   aiml_ws_connect_to(const char* host, int32_t port, const char* path, int32_t timeout_ms);
void*   aiml_wss_connect_to(const char* host, int32_t port, const char* path, int32_t timeout_ms);
void*   aiml_wss_connect(const char* host, int32_t port, const char* path);

// ── Server ────────────────────────────────────────────────────────────────────
void*   aiml_ws_server(const char* host, int32_t port);
void*   aiml_wss_server(const char* host, int32_t port, const char* cert, const char* key);
// Blocks until a client arrives; performs HTTP Upgrade handshake (+ TLS if server is wss).
void*   aiml_ws_accept(void* srv);
const char* aiml_ws_peer_ip(void* ws);   /* dotted peer IP of an accepted client; "" if unknown */
void    aiml_ws_set_client_insecure(int32_t on);  /* 1 = disable wss server-cert verification (dev only) */
int32_t aiml_ws_client_insecure(void);            /* current insecure flag (shared by http client) */

// ── I/O ───────────────────────────────────────────────────────────────────────
int32_t     aiml_ws_send(void* ws, const char* text);        // UTF-8 text frame
int32_t     aiml_ws_send_binary(void* ws, void* buf_ptr);    // binary frame from buffer
char*   aiml_ws_recv(void* ws);                          // recv next text/binary payload (malloc'd)
int32_t     aiml_ws_ping(void* ws);                          // send ping frame

// ── Raw binary I/O (used by mirror transport) ────────────────────────────────
int32_t     aiml_ws_send_raw(void* ws, const void* data, int32_t len); // binary frame from raw ptr+len
void*   aiml_ws_recv_raw(void* ws, int32_t* out_len);              // recv next frame, sets length (caller frees)

// ── Media transport (chunked artwork streaming) ──────────────────────────────
int32_t aiml_ws_recv_binary(void* ws, void* dst_buf);              // recv frame into AIML buffer; ret len / 0 close / -1 err / -2 overflow
int32_t aiml_ws_recv_append(void* ws, void* dst_buf);             // recv frame appended at wIdx (reassemble N chunks)
int32_t aiml_ws_send_kv_blob(void* ws, void* kv, const char* key); // zero-copy: stream a KV blob (mmap) as one binary frame

// ── Common ────────────────────────────────────────────────────────────────────
int32_t     aiml_ws_close(void* ws);   // send close frame, shutdown, free
int32_t aiml_ws_fd(void* ws);      // raw TCP fd
int32_t     aiml_ws_poll(void* ws, int32_t timeout_ms);          // 1=data ready, 0=timeout, -1=error
int32_t     aiml_ws_poll_listener(void* srv, int32_t timeout_ms); // 1=handshaken client ready, 0=timeout, -1=error
int32_t aiml_ws_set_timeout(void* ws, int32_t ms);           // listener: handshake timeout; conn: recv/send timeout
const char* aiml_ws_last_error(void* ws);  // why the last read/poll gave up (spec/44_5 §8); never null

#ifdef __cplusplus
}
#endif
