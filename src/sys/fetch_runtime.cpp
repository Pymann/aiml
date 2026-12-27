// http.fetch_text(url) → string — a one-shot HTTP GET that returns the response
// body as text. One API, two backends:
//   - WASM (browser): window.fetch via EM_ASYNC_JS (Asyncify) — the browser client
//     has no AIML HTTP client (http_runtime is native-only), only WebSocket + fetch.
//   - Native: reuses aiml_http_get (http_runtime) and returns the body.
// Returns "" on any error (never null). The result is a refcounted AIML string.
//
// This is what lets the browser client read a discovery endpoint such as
// GET /servers.json and pick a game server, without hard-coding one.

// http.fetch(method, url, headers, body) → string and http.fetch_status() → i32
// (spec/32_2 F32-2-60…F32-2-65): the general form for a browser client of a
// REST API — any method, "Name: value" header lines, a text body; the body
// comes back whatever the status, the status from fetch_status().

// http.fetch_start / fetch_poll / fetch_status_of / fetch_result / fetch_header_of /
// fetch_free (spec/32_2 F32-2-67…F32-2-73): the same request without blocking the
// caller.  fetch_start returns a job number at once; the frame loop polls it.
//   - WASM: window.fetch(...).then(...) via EM_JS -- no Asyncify, the frame goes on;
//     the result waits in a JS table until fetch_free.
//   - Native: one detached thread per job; the result waits in a locked table.
#include "fetch_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "string_runtime.h"   // aiml_str_dup — refcounted result
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <string>
#ifndef __EMSCRIPTEN__
#include "http_runtime.h"    // aiml_url_parse / aiml_http_get / AimlHttpResponse
#include <map>                 // non-blocking fetch, native: a detached thread per job
#include <memory>
#include <mutex>
#include <thread>
#endif

// Status of the last http.fetch on this thread (0 = no answer / none yet).
namespace {
static thread_local int32_t g_fetch_status = 0;
}  // namespace

extern "C" int32_t aiml_fetch_status(void) { return g_fetch_status; }

namespace {
static std::string fetch_upper(const char* method) {
    std::string m = (method != nullptr && *method != 0) ? method : "GET";
    for (auto& ch : m) { ch = static_cast<char>(aiml::ascii_toupper(static_cast<unsigned char>(ch))); }
    return m;
}

static std::string fetch_trim(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) { ++a; }
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) { --b; }
    return s.substr(a, b - a);
}

// Calls `put(name, value)` for every "Name: value" line (F32-2-61).
template <typename Put>
static void fetch_each_header(const char* headers, Put put) {
    if (headers != nullptr) {
        std::string all = headers;
        size_t pos = 0;
        while (pos <= all.size()) {
            size_t nl = all.find('\n', pos);
            std::string line = all.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name = fetch_trim(line.substr(0, colon));
                std::string value = fetch_trim(line.substr(colon + 1));
                if (!name.empty()) { put(name, value); }
            }
            if (nl == std::string::npos) { break; }
            pos = nl + 1;
        }
    }
}
}  // namespace

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

// Async browser fetch. Returns a _malloc'd C string (caller frees) or 0 on error.
EM_ASYNC_JS(char*, js_fetch_text, (const char* url), {
    try {
        const u = UTF8ToString(url);
        const resp = await fetch(u);
        if (!resp.ok) return 0;
        const text = await resp.text();
        const len = lengthBytesUTF8(text) + 1;
        const ptr = _malloc(len);
        stringToUTF8(text, ptr, len);
        return ptr;
    } catch (e) {
        return 0;
    }
});

extern "C" char* aiml_fetch_text(const char* url) {
    if (!url) return aiml_str_dup("");
    char* raw = js_fetch_text(url);          // JS-malloc'd
    if (!raw) return aiml_str_dup("");
    char* out = aiml_str_dup(raw);           // refcounted copy for AIML
    aiml::rt::mem_release(raw);
    return out;
}


// Browser: window.fetch with method, headers and body; no cookies (F32-2-64).
// Returns a _malloc'd "<status>\n<body>" or 0 when there was no answer.
EM_ASYNC_JS(char*, js_fetch_full, (const char* method, const char* url, const char* headers, const char* body), {
    try {
        const m = UTF8ToString(method);
        const h = new Headers();
        for (const line of UTF8ToString(headers).split("\n")) {
            const c = line.indexOf(":");
            if (c <= 0) continue;
            const name = line.slice(0, c).trim();
            if (name) h.append(name, line.slice(c + 1).trim());
        }
        const init = { method: m, headers: h, credentials: "omit" };
        const b = UTF8ToString(body);
        if (b.length > 0 && m !== "GET" && m !== "HEAD") init.body = b;
        const resp = await fetch(UTF8ToString(url), init);
        const text = String(resp.status) + "\n" + await resp.text();
        const len = lengthBytesUTF8(text) + 1;
        const ptr = _malloc(len);
        stringToUTF8(text, ptr, len);
        return ptr;
    } catch (e) {
        return 0;
    }
});

extern "C" char* aiml_fetch(const char* method, const char* url, const char* headers, const char* body) {
    g_fetch_status = 0;
    if (!url) return aiml_str_dup("");
    std::string m = fetch_upper(method);
    char* raw = js_fetch_full(m.c_str(), url, headers ? headers : "", body ? body : "");
    if (!raw) return aiml_str_dup("");
    char* nl = aiml::rt::str_find_char(raw, '\n');
    if (!nl) { aiml::rt::mem_release(raw); return aiml_str_dup(""); }
    *nl = '\0';
    g_fetch_status = (int32_t)atoi(raw);
    char* out = aiml_str_dup(nl + 1);
    aiml::rt::mem_release(raw);
    return out;
}

// ── non-blocking fetch, browser: fetch().then() fills a JS table ───────────
// No Asyncify: fetch_start returns at once, the promise settles while the frame
// loop yields.  Module.aimlFetchJobs[id] = {done, status, body, headers}.
EM_JS(int32_t, js_fetch_start, (int32_t id, const char* method, const char* url, const char* headers, const char* body), {
    const jobs = Module.aimlFetchJobs || (Module.aimlFetchJobs = {});
    const job = { done: 0, status: 0, body: "", headers: null };
    jobs[id] = job;
    try {
        const m = UTF8ToString(method);
        const h = new Headers();
        for (const line of UTF8ToString(headers).split("\n")) {
            const c = line.indexOf(":");
            if (c <= 0) continue;
            const name = line.slice(0, c).trim();
            if (name) h.append(name, line.slice(c + 1).trim());
        }
        const init = { method: m, headers: h, credentials: "omit" };
        const b = UTF8ToString(body);
        if (b.length > 0 && m !== "GET" && m !== "HEAD") init.body = b;
        fetch(UTF8ToString(url), init)
            .then(async (resp) => {
                job.status = resp.status;
                job.headers = resp.headers;
                job.body = await resp.text();
                job.done = 1;
            })
            .catch(() => { job.done = 1; });
    } catch (e) {
        job.done = 1;
    }
    return id;
});

EM_JS(int32_t, js_fetch_poll, (int32_t id), {
    const job = (Module.aimlFetchJobs || {})[id];
    return job ? job.done : -1;
});

EM_JS(int32_t, js_fetch_status_of, (int32_t id), {
    const job = (Module.aimlFetchJobs || {})[id];
    return job ? job.status : 0;
});

// Returns a _malloc'd string (caller frees); `name` "" = the body.
EM_JS(char*, js_fetch_text_of, (int32_t id, const char* name), {
    const job = (Module.aimlFetchJobs || {})[id];
    let text = "";
    if (job) {
        const n = UTF8ToString(name);
        if (n.length === 0) text = job.body;
        else if (job.headers) text = job.headers.get(n) || "";
    }
    const len = lengthBytesUTF8(text) + 1;
    const ptr = _malloc(len);
    stringToUTF8(text, ptr, len);
    return ptr;
});

EM_JS(void, js_fetch_free, (int32_t id), {
    if (Module.aimlFetchJobs) delete Module.aimlFetchJobs[id];
});

namespace {
int32_t g_next_job = 1;
char* fetch_take(char* raw) {
    if (raw == nullptr) { return aiml_str_dup(""); }
    char* out = aiml_str_dup(raw);
    aiml::rt::mem_release(raw);
    return out;
}
}  // namespace

extern "C" int32_t aiml_fetch_start(const char* method, const char* url, const char* headers, const char* body) {
    if (url == nullptr || *url == 0) { return 0; }
    const int32_t id = g_next_job++;
    std::string m = fetch_upper(method);
    return js_fetch_start(id, m.c_str(), url, headers != nullptr ? headers : "", body != nullptr ? body : "");
}

extern "C" int32_t aiml_fetch_poll(int32_t id) { return js_fetch_poll(id); }
extern "C" int32_t aiml_fetch_status_of(int32_t id) { return js_fetch_status_of(id); }
extern "C" char* aiml_fetch_result(int32_t id) { return fetch_take(js_fetch_text_of(id, "")); }
extern "C" char* aiml_fetch_header_of(int32_t id, const char* name) {
    if (name == nullptr || *name == 0) { return aiml_str_dup(""); }
    return fetch_take(js_fetch_text_of(id, name));
}
extern "C" void aiml_fetch_free(int32_t id) { js_fetch_free(id); }

#else

extern "C" char* aiml_fetch_text(const char* url) {
    AimlUrl* const parsed = (url != nullptr) ? aiml_url_parse(url) : nullptr;   // aiml_http_get expects AimlUrl*
    void* const resp = (parsed != nullptr) ? aiml_http_get(parsed) : nullptr;   // → AimlHttpResponse*
    char* out = nullptr;
    if (resp != nullptr) {
        const AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp);
        out = aiml_str_dup(r->body != nullptr ? r->body : "");
        aiml_http_resp_free(resp);
    } else {
        out = aiml_str_dup("");
    }
    return out;
}


extern "C" char* aiml_fetch(const char* method, const char* url, const char* headers, const char* body) {
    g_fetch_status = 0;
    AimlUrl* const parsed = (url != nullptr) ? aiml_url_parse(url) : nullptr;
    void* resp = nullptr;
    if (parsed != nullptr) {
        const std::string m = fetch_upper(method);
        void* const client = aiml_http_client_new(m.c_str(), parsed);
        if (client != nullptr) {
            AimlHttpMap* hmap = static_cast<AimlHttpMap*>(aiml_http_client_get_headers(client));
            fetch_each_header(headers, [&](const std::string& name, const std::string& value) {
                if (hmap != nullptr) { aiml_http_header_put(hmap, name.c_str(), value.c_str()); }
            });
            if (body != nullptr && *body != 0) { aiml_http_client_set_body(client, body); }
            resp = aiml_http_client_send(client);
            aiml_http_client_free(client);
        }
    }
    char* out = nullptr;
    if (resp != nullptr) {
        const AimlHttpResponse* const r = static_cast<AimlHttpResponse*>(resp);
        g_fetch_status = r->status;
        out = aiml_str_dup(r->body != nullptr ? r->body : "");
        aiml_http_resp_free(resp);
    } else {
        out = aiml_str_dup("");
    }
    return out;
}


// ── non-blocking fetch, native: a detached thread per job ──────────────────

namespace {
struct FetchJob {
    std::mutex mu;
    int32_t done = 0;                  // 1 once the thread has finished
    int32_t status = 0;                // 0 = no answer
    AimlHttpResponse* resp = nullptr;  // owned; freed with the job
    FetchJob() = default;
    FetchJob(const FetchJob&) = delete;
    FetchJob(FetchJob&&) = delete;
    FetchJob& operator=(const FetchJob&) = delete;
    FetchJob& operator=(FetchJob&&) = delete;
    ~FetchJob() { if (resp != nullptr) { aiml_http_resp_free(resp); } }
};

std::mutex g_jobs_mu;
std::map<int32_t, std::shared_ptr<FetchJob>> g_jobs;
int32_t g_next_job = 1;

std::shared_ptr<FetchJob> find_fetch_job(int32_t id) {
    std::lock_guard<std::mutex> lock(g_jobs_mu);
    auto it = g_jobs.find(id);
    return it == g_jobs.end() ? nullptr : it->second;
}

void fetch_run(std::shared_ptr<FetchJob> job, std::string method, std::string url,
               std::string headers, std::string body) {
    AimlHttpResponse* r = nullptr;
    AimlUrl* const parsed = aiml_url_parse(url.c_str());
    if (parsed != nullptr) {
        void* const client = aiml_http_client_new(method.c_str(), parsed);
        if (client != nullptr) {
            AimlHttpMap* hmap = static_cast<AimlHttpMap*>(aiml_http_client_get_headers(client));
            fetch_each_header(headers.c_str(), [&](const std::string& name, const std::string& value) {
                if (hmap != nullptr) { aiml_http_header_put(hmap, name.c_str(), value.c_str()); }
            });
            if (!body.empty()) { aiml_http_client_set_body(client, body.c_str()); }
            r = static_cast<AimlHttpResponse*>(aiml_http_client_send(client));
            aiml_http_client_free(client);
        }
    }
    std::lock_guard<std::mutex> lock(job->mu);
    job->resp = r;
    job->status = r != nullptr ? r->status : 0;
    job->done = 1;
}
}  // namespace

extern "C" int32_t aiml_fetch_start(const char* method, const char* url, const char* headers, const char* body) {
    int32_t id = 0;                         // 0: no URL, no job
    if (url != nullptr && *url != 0) {
        auto job = std::make_shared<FetchJob>();
        {
            std::lock_guard<std::mutex> lock(g_jobs_mu);
            id = g_next_job;
            ++g_next_job;
            g_jobs[id] = job;
        }
        std::thread(fetch_run, job, fetch_upper(method), std::string(url),
                    std::string(headers != nullptr ? headers : ""),
                    std::string(body != nullptr ? body : "")).detach();
    }
    return id;
}

extern "C" int32_t aiml_fetch_poll(int32_t id) {
    int32_t done = -1;                      // -1: unknown job
    auto job = find_fetch_job(id);
    if (job != nullptr) {
        std::lock_guard<std::mutex> lock(job->mu);
        done = job->done;
    }
    return done;
}

extern "C" int32_t aiml_fetch_status_of(int32_t id) {
    int32_t status = 0;
    auto job = find_fetch_job(id);
    if (job != nullptr) {
        std::lock_guard<std::mutex> lock(job->mu);
        status = job->status;
    }
    return status;
}

extern "C" char* aiml_fetch_result(int32_t id) {
    char* out = nullptr;
    auto job = find_fetch_job(id);
    if (job != nullptr) {
        std::lock_guard<std::mutex> lock(job->mu);
        const char* const text = (job->resp != nullptr) ? job->resp->body : nullptr;
        out = aiml_str_dup(text != nullptr ? text : "");
    } else {
        out = aiml_str_dup("");
    }
    return out;
}

extern "C" char* aiml_fetch_header_of(int32_t id, const char* name) {
    char* out = nullptr;
    auto job = find_fetch_job(id);
    if (job != nullptr && name != nullptr) {
        std::string key = name;
        for (auto& ch : key) { ch = static_cast<char>(aiml::ascii_tolower(static_cast<unsigned char>(ch))); }
        std::lock_guard<std::mutex> lock(job->mu);
        const char* const value = (job->resp != nullptr) ? aiml_http_header_get(job->resp->headers, key.c_str()) : nullptr;
        out = aiml_str_dup(value != nullptr ? value : "");
    } else {
        out = aiml_str_dup("");
    }
    return out;
}

// Forgets the job.  A job still running finishes in its thread and is freed then.
extern "C" void aiml_fetch_free(int32_t id) {
    std::lock_guard<std::mutex> lock(g_jobs_mu);
    g_jobs.erase(id);
}

#endif
