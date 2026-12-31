#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ────────────────────────────────────────────────────────────────
 * AimlMap shim — matches the LLVM struct layout used by map<K:V>:
 *   { i32 size, i32 capacity, i8* occupied, i8* keys, i8* values }
 * The HTTP runtime builds these for headers / params / cookies so
 * AIML map methods (get, put, …) work on them transparently.
 * ──────────────────────────────────────────────────────────────── */
typedef struct AimlHttpMap {
    int32_t  size;
    int32_t  capacity;
    int8_t*  occupied;   /* bool[] */
    char**   keys;
    char**   values;
} AimlHttpMap;

/* ─── url ─────────────────────────────────────────────────────── */
typedef struct AimlUrl {
    char*        protocol;    /* "http", "https", … */
    char*        host;        /* "example.com" */
    char*        path;        /* "/api/users" */
    char*        fragment;    /* "section1" or NULL */
    int32_t      port;        /* 0 = use default */
    AimlHttpMap* get_param;   /* query params map, never NULL */
    void*        credential;  /* AimlUrlCredential* or NULL */
} AimlUrl;

typedef struct AimlUrlCredential {
    char* user;
    char* pass;
} AimlUrlCredential;

/* ─── http_response_handle ────────────────────────────────────── */
typedef struct AimlHttpResponse {
    int32_t      status;       /* 200, 404, … (default 200) */
    int8_t       ok;           /* status >= 200 && < 300 */
    AimlHttpMap* headers;      /* always initialised, never NULL */
    char*        body;         /* text body or NULL */
    void*        body_bytes;   /* AimlBuffer* or NULL */
    char*        body_file;    /* path or NULL */
    /* --- internal (server-side) --- */
    int32_t          conn_fd;      /* -1 for client-side responses */
    void*        ssl;          /* SSL* or NULL */
    int8_t       resp_sent;    /* 1 after send/write/close */
    int8_t       chunked;      /* 1 while chunked transfer active */
    char**       set_cookies;  /* NULL or malloc'd array of full Set-Cookie header values */
    int32_t          n_set_cookies;/* count in set_cookies (0 → none). calloc-zeroed. */
    char*        req_range;    /* server-side: the request's Range header (or NULL), for body_file */
    /* client-side: the received body, binary-safe (`body` stops at the first NUL) */
    char*        raw_body;     /* malloc'd, NULL when empty */
    int64_t      raw_len;      /* exact byte length of raw_body */
    int8_t       head_only;    /* server-side: answering a HEAD request — headers only, no body */
    char*        final_url;    /* client-side: the URL that answered (after redirects), malloc'd */
    char*        req_inm;      /* server-side: the request's If-None-Match header (or NULL) */
} AimlHttpResponse;

/* ─── http_request_handle ─────────────────────────────────────── */
typedef struct AimlHttpRequest {
    char*        method;       /* "GET", "POST", … */
    char*        path;         /* "/api/users/42" */
    AimlUrl*     url;          /* fully parsed URL */
    AimlHttpMap* params;       /* named path segments, never NULL */
    char*        body;         /* request body string or NULL */
    void*        body_bytes;   /* AimlBuffer* or NULL */
    AimlHttpMap* req_headers;  /* all request headers, never NULL */
    AimlHttpMap* cookies;      /* parsed Cookie: header, never NULL */
    int32_t          reject_status; /* 0 = ok; else an HTTP error to send instead of
                                 * dispatching (413/431/414/400) — parser limit hit */
    char*        peer_ip;      /* trusted socket peer IP (dotted), set server-side; NULL client-side */
    int64_t      body_len;     /* exact byte length of body (binary-safe; body may contain NULs) */
    char*        body_path;    /* spooled body: temp file holding the body (srv.set_spool), else NULL.
                                * Removed after the handler returns unless the handler moved it. */
    char*        peer_cert_pem; /* server-side, TLS: the client certificate as PEM when one was
                                 * presented AND verified against the server's client CA
                                 * (srv.require_client_cert / srv.request_client_cert), else NULL */
} AimlHttpRequest;

/* ─── http_client_handle ──────────────────────────────────────── */
typedef struct AimlHttpClient {
    AimlHttpMap* headers;      /* request headers, never NULL */
    char*        body;         /* request body or NULL */
    void*        body_bytes;   /* AimlBuffer* or NULL */
    int32_t      timeout;      /* ms, 0 = no timeout */
    int8_t       stream;       /* streaming mode */
    char*        method;       /* set internally */
    AimlUrl*     url;          /* set internally */
    char*        body_file;    /* request body streamed from this file (binary-safe) or NULL */
    char*        download_to;  /* 2xx response body streamed into this file, or NULL (spec/32_2 §2.3a) */
    char*        proxy;        /* NULL/"" = from the environment, "direct" = none, else a proxy URL */
    int32_t      max_redirects;/* redirects followed (default 10, 0 = none) */
} AimlHttpClient;

/* ─── Route handler function pointer ─────────────────────────── */
typedef void (*AimlHandlerFn)(void* req, void* resp);

/* ─── http_server_handle (opaque) ─────────────────────────────── */
typedef struct AimlHttpServer AimlHttpServer;

/* ─── http_route_handle (opaque) ──────────────────────────────── */
typedef struct AimlHttpRoute AimlHttpRoute;

/* ─── fs_options ──────────────────────────────────────────────── */
typedef struct AimlFsOptions {
    char*   index;         /* default: "index.html" */
    int8_t  spa;           /* SPA fallback */
    int32_t cache_max_age; /* Cache-Control max-age, 0 = off */
} AimlFsOptions;

/* ══════════════════════════════════════════════════════════════
 * url API
 * ════════════════════════════════════════════════════════════ */
AimlUrl*  aiml_url_parse(const char* raw);
void      aiml_url_free(AimlUrl* u);   /* frees a parsed url + all heap fields (spec/32_2) */
char*     aiml_url_to_string(const AimlUrl* u);
int8_t    aiml_url_is_https(const AimlUrl* u);
/* member reads — return pointers directly (no copy) */
char*     aiml_url_protocol(const AimlUrl* u);
char*     aiml_url_host(const AimlUrl* u);
char*     aiml_url_path(const AimlUrl* u);
char*     aiml_url_fragment(const AimlUrl* u);
int32_t   aiml_url_port(const AimlUrl* u);
void*     aiml_url_get_param(const AimlUrl* u);   /* AimlHttpMap* */
void*     aiml_url_credential(const AimlUrl* u);  /* AimlUrlCredential* or NULL */

/* ══════════════════════════════════════════════════════════════
 * url_credential API
 * ════════════════════════════════════════════════════════════ */
char*     aiml_url_cred_user(const AimlUrlCredential* c);
char*     aiml_url_cred_pass(const AimlUrlCredential* c);

/* ══════════════════════════════════════════════════════════════
 * AimlHttpMap API (used internally + exposed for header/param access)
 * ════════════════════════════════════════════════════════════ */
AimlHttpMap* aiml_http_map_new(void);
void         aiml_http_map_put(AimlHttpMap* m, const char* key, const char* val);
char*        aiml_http_map_get(const AimlHttpMap* m, const char* key);
/* header maps: names match in any case (RFC 9110 §5.1) */
void         aiml_http_header_put(AimlHttpMap* m, const char* key, const char* val);
char*        aiml_http_header_get(const AimlHttpMap* m, const char* key);
int32_t      aiml_http_map_len(const AimlHttpMap* m);
void         aiml_http_map_free(AimlHttpMap* m);

/* ══════════════════════════════════════════════════════════════
 * http namespace — convenience client functions
 * ════════════════════════════════════════════════════════════ */
void* aiml_http_get(void* url);      /* AimlUrl* → AimlHttpResponse* */
void* aiml_http_post(void* url, const char* body);
void* aiml_http_put(void* url, const char* body);
void* aiml_http_delete(void* url);
void* aiml_http_head(void* url);
void* aiml_http_new_request(const char* method, void* url); /* → AimlHttpClient* */

/* ══════════════════════════════════════════════════════════════
 * http_client_handle API
 * ════════════════════════════════════════════════════════════ */
void* aiml_http_client_new(const char* method, void* url); /* → AimlHttpClient* */
void* aiml_http_client_send(void* client_ptr);                 /* → AimlHttpResponse* */

/* ══════════════════════════════════════════════════════════════
 * http_response_handle API (client-side reads)
 * ════════════════════════════════════════════════════════════ */
int32_t aiml_http_resp_status(void* resp);
int8_t  aiml_http_resp_ok(void* resp);
void*   aiml_http_resp_headers(void* resp);   /* AimlHttpMap* */
char*   aiml_http_resp_body(void* resp);
void    aiml_http_resp_free(void* resp);
int64_t aiml_http_resp_body_len(void* resp);
char*   aiml_http_resp_url(void* resp);        /* final URL after redirects */
char*   aiml_http_last_error(void);            /* why the last request got no answer */
int32_t aiml_http_resp_save_to(void* resp, const char* path);

/* ══════════════════════════════════════════════════════════════
 * http.server / http.server_tls
 * ════════════════════════════════════════════════════════════ */
void* aiml_http_server(const char* host, int32_t port);
void* aiml_http_server_tls(const char* host, int32_t port,
                            const char* cert_path, const char* key_path);
/* mTLS: require a client cert signed by the CA bundle at ca_path (PEM).
 * Server must be TLS. Returns 0 on success, -1 on error. */
int32_t   aiml_http_server_require_client_cert(void* srv_ptr, const char* ca_path);
int32_t   aiml_http_server_request_client_cert(void* srv_ptr, const char* ca_path);

/* ══════════════════════════════════════════════════════════════
 * http_server_handle API
 * ════════════════════════════════════════════════════════════ */
void  aiml_http_server_route(void* srv_ptr, const char* method, const char* pattern, void* handler_fn);
void  aiml_http_server_use(void* srv_ptr, void* mw_fn);
void* aiml_http_server_group(void* srv_ptr, const char* prefix, void* mw_fn);   /* → AimlHttpRoute* */
void  aiml_http_server_set_header(void* srv_ptr, const char* name, const char* val);
void  aiml_http_server_start(void* srv_ptr);              /* blocking */
void* aiml_http_server_start_async(void* srv_ptr);        /* → thread_handle* */
void  aiml_http_server_stop(void* srv_ptr);
void  aiml_http_server_filesystem(void* srv_ptr, const char* prefix, void* dirs_list, void* opts);

/* ══════════════════════════════════════════════════════════════
 * http_route_handle API
 * ════════════════════════════════════════════════════════════ */
void  aiml_http_route_route(void* route_ptr, const char* method, const char* pattern, void* handler_fn);
void  aiml_http_route_use(void* route_ptr, void* mw_fn);
void* aiml_http_route_group(void* route_ptr, const char* prefix, void* mw_fn);    /* → AimlHttpRoute* */
void  aiml_http_route_filesystem(void* route_ptr, const char* prefix, void* dirs_list, void* opts);

/* ══════════════════════════════════════════════════════════════
 * http_request_handle API (server-side reads)
 * ════════════════════════════════════════════════════════════ */
char*  aiml_http_req_header(void* req_ptr, const char* name);
char*  aiml_http_req_cookie(void* req_ptr, const char* name);

/* ══════════════════════════════════════════════════════════════
 * http_response_handle API (server-side writes)
 * ════════════════════════════════════════════════════════════ */
void  aiml_http_resp_send(void* resp_ptr);
void  aiml_http_resp_write(void* resp_ptr, const char* chunk);
void  aiml_http_resp_write_bytes(void* resp_ptr, void* buf);
void  aiml_http_resp_flush(void* resp_ptr);
void  aiml_http_resp_close(void* resp_ptr);

/* ══════════════════════════════════════════════════════════════
 * http_response_handle setters (server-side member writes)
 * ════════════════════════════════════════════════════════════ */
void aiml_http_resp_set_status(void* resp, int32_t status);
void aiml_http_resp_set_body(void* resp, const char* body);
void aiml_http_resp_set_body_bytes(void* resp, void* buf);

/* ══════════════════════════════════════════════════════════════
 * http_request_handle getters (member reads)
 * ════════════════════════════════════════════════════════════ */
char*  aiml_http_req_method(void* req);
char*  aiml_http_req_path(void* req);
char*  aiml_http_req_body(void* req);
char*  aiml_http_req_body_path(void* req);   /* spooled body file or NULL */
int64_t aiml_http_req_body_len(void* req);   /* exact body length in bytes */
void   aiml_http_server_set_spool(void* srv_ptr, const char* dir, int64_t threshold, int64_t max_bytes);
void*  aiml_http_req_body_bytes(void* req); /* fresh AimlBuffer* copy of the raw body */
void   aiml_http_server_set_max_body(void* srv_ptr, int64_t bytes);
void   aiml_http_resp_set_body_file(void* resp_ptr, const char* file_path);
void*  aiml_http_map_to_handle(void* src_ptr);      /* memV3 map<string:string> handle copy */
char*  aiml_http_str_managed(const char* s);    /* memV3 managed string copy, null stays null */
char*  aiml_http_str_adopt(char* s);            /* memV3 managed copy, frees the malloc'd source */
void*  aiml_http_req_url(void* req);      /* AimlUrl* */
void*  aiml_http_req_params(void* req);   /* AimlHttpMap* */
void*  aiml_http_req_cookies(void* req);  /* AimlHttpMap* */

/* ══════════════════════════════════════════════════════════════
 * http_client_handle setters (member writes)
 * ════════════════════════════════════════════════════════════ */
void aiml_http_client_set_body(void* client, const char* body);
void aiml_http_client_set_body_file(void* client, const char* path);
void aiml_http_client_set_timeout(void* client, int32_t timeout_ms);
void aiml_http_client_set_download_to(void* client, const char* path);
void aiml_http_client_set_proxy(void* client, const char* proxy);
void aiml_http_client_set_max_redirects(void* client, int32_t count);
void aiml_http_client_set_stream(void* client, int8_t stream);
void* aiml_http_client_get_headers(void* client);   /* AimlHttpMap* */
void  aiml_http_client_free(void* client);

/* ══════════════════════════════════════════════════════════════
 * http_response_handle getters (client-side)
 * ════════════════════════════════════════════════════════════ */
void* aiml_http_resp_get_headers(void* resp);  /* AimlHttpMap* */

/* ══════════════════════════════════════════════════════════════
 * fs_options
 * ════════════════════════════════════════════════════════════ */
void* aiml_fs_options_new(void);   /* → AimlFsOptions* (defaults) */
void  aiml_fs_options_set_index(void* opts, const char* index);
void  aiml_fs_options_set_spa(void* opts, int8_t spa);
void  aiml_fs_options_set_cache_max_age(void* opts, int32_t max_age);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of http_runtime.cpp that compiled AIML code calls by name. */
char* aiml_http_req_client_ip(void* req_ptr);
void* aiml_http_req_peer_cert(void* req_ptr);   /* map<string:string>, empty without a verified client cert */
void aiml_http_server_set_timeout(void* srv_ptr, int32_t secs);
void aiml_http_server_set_max_connections(void* srv_ptr, int32_t n);
void aiml_http_server_set_rate_limit(void* srv_ptr, int32_t max_per_window, int32_t window_secs);
void aiml_http_server_secure_headers(void* srv_ptr, int32_t hsts);
void aiml_http_resp_set_cookie(void* resp, const char* name, const char* value, int32_t max_age, const char* same_site);
#ifdef __cplusplus
}
#endif

