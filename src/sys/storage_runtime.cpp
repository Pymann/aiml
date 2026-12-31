/*
 * storage_runtime.cpp — see storage_runtime.h for the API contract.
 *
 * The native backend uses a JSON-like flat file at
 * `${XDG_DATA_HOME:-~/.local/share}/aiml/storage.json`. The on-disk format is
 * intentionally trivial:
 *
 *     key1\tvalue1
 *     key2\tvalue2
 *     ...
 *
 * Tab-separated lines, one per entry. Keys must not contain `\t` or `\n`;
 * values must not contain `\n` (the loader is line-based). This is good
 * enough for tokens and short preferences — for anything richer use the db
 * namespace instead.
 *
 * The web backend (Emscripten) bypasses all of this and forwards to
 * `localStorage` directly via EM_JS. The native file path is therefore not
 * code-coupled to the web path: web users get the browser's quota and
 * eviction semantics, native users get the file.
 */
#include <array>
#include "storage_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt

#include <string>
#include <unordered_map>
#include <unistd.h>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef __EMSCRIPTEN__
#  include <emscripten.h>
#endif

#ifdef __EMSCRIPTEN__
/* ── Emscripten backend: localStorage via EM_JS ─────────────────────────── */

EM_JS(char*, js_storage_get, (const char* key), {
    const k = UTF8ToString(key);
    let v;
    try { v = window.localStorage.getItem(k); } catch (e) { v = null; }
    /* spec/71 §3: a missing key is the null string (0), so storage.get(k, d)
     * falls back to d in the browser as it does natively. */
    if (v === null) return 0;
    const len = lengthBytesUTF8(v) + 1;
    const ptr = _malloc(len);
    stringToUTF8(v, ptr, len);
    return ptr;
});

EM_JS(void, js_storage_set, (const char* key, const char* value), {
    try {
        window.localStorage.setItem(UTF8ToString(key), UTF8ToString(value));
    } catch (e) {
        console.warn("storage.set failed:", e);
    }
});

EM_JS(void, js_storage_remove, (const char* key), {
    try { window.localStorage.removeItem(UTF8ToString(key)); }
    catch (e) {}
});

EM_JS(int, js_storage_has, (const char* key), {
    try { return window.localStorage.getItem(UTF8ToString(key)) === null ? 0 : 1; }
    catch (e) { return 0; }
});

EM_JS(void, js_storage_clear, (), {
    try { window.localStorage.clear(); }
    catch (e) {}
});

EM_JS(char*, js_storage_host, (), {
    const v = window.location.hostname || "localhost";
    const len = lengthBytesUTF8(v) + 1;
    const ptr = _malloc(len);
    stringToUTF8(v, ptr, len);
    return ptr;
});

EM_JS(int, js_storage_is_secure, (), {
    return (window.location.protocol === "https:") ? 1 : 0;
});

/* The EM_JS getter returns a malloc'd pointer; we cache it per key so the
 * returned C-string stays valid until the next call mutates that key. */
static std::unordered_map<std::string, char*>& g_emjs_cache() {
    static std::unordered_map<std::string, char*> m;
    return m;
}

// spec/71 §3: a missing key yields the zero value of string — the null pointer.
extern "C" const char* aiml_storage_get(const char* key) {
    if (!key) return nullptr;
    auto& cache = g_emjs_cache();
    auto it = cache.find(key);
    if (it != cache.end()) { aiml::rt::mem_release(it->second); cache.erase(it); }
    char* p = js_storage_get(key);
    if (!p) return nullptr;
    cache[key] = p;
    return p;
}

extern "C" void aiml_storage_set(const char* key, const char* value) {
    if (!key) return;
    auto& cache = g_emjs_cache();
    auto it = cache.find(key);
    if (it != cache.end()) { aiml::rt::mem_release(it->second); cache.erase(it); }
    js_storage_set(key, value ? value : "");
}

// spec/71 §1.2: delete(k) → 1 if k was there, else 0.
extern "C" int32_t aiml_storage_delete(const char* key) {
    if (!key) return 0;
    auto& cache = g_emjs_cache();
    auto it = cache.find(key);
    if (it != cache.end()) { aiml::rt::mem_release(it->second); cache.erase(it); }
    int32_t had = js_storage_has(key) ? 1 : 0;
    js_storage_remove(key);
    return had;
}

extern "C" int32_t aiml_storage_has(const char* key) {
    return key ? js_storage_has(key) : 0;
}

extern "C" void aiml_storage_clear(void) {
    auto& cache = g_emjs_cache();
    for (auto& kv : cache) aiml::rt::mem_release(kv.second);
    cache.clear();
    js_storage_clear();
}

extern "C" const char* aiml_storage_host(void) {
    static char* last = nullptr;
    if (last) { aiml::rt::mem_release(last); last = nullptr; }
    last = js_storage_host();
    return last ? last : "localhost";
}

extern "C" int32_t aiml_storage_is_secure(void) {
    return js_storage_is_secure();
}


/* ── Session store and URL fragment (spec/23_2, kontor web_ui.md FW-93) ─── */

EM_JS(char*, js_session_get, (const char* key), {
    let v;
    try { v = window.sessionStorage.getItem(UTF8ToString(key)); } catch (e) { v = null; }
    /* spec/71 §3: a missing key is the null string (0), so storage.get(k, d)
     * falls back to d in the browser as it does natively. */
    if (v === null) return 0;
    const len = lengthBytesUTF8(v) + 1;
    const ptr = _malloc(len);
    stringToUTF8(v, ptr, len);
    return ptr;
});

EM_JS(void, js_session_set, (const char* key, const char* value), {
    try { window.sessionStorage.setItem(UTF8ToString(key), UTF8ToString(value)); }
    catch (e) { console.warn("storage.session_set failed:", e); }
});

EM_JS(void, js_session_remove, (const char* key), {
    try { window.sessionStorage.removeItem(UTF8ToString(key)); } catch (e) {}
});

EM_JS(char*, js_location_hash, (), {
    let v = window.location.hash || "";
    if (v.startsWith("#")) v = v.slice(1);
    const len = lengthBytesUTF8(v) + 1;
    const ptr = _malloc(len);
    stringToUTF8(v, ptr, len);
    return ptr;
});

EM_JS(void, js_set_location_hash, (const char* value), {
    const v = UTF8ToString(value);
    const base = window.location.pathname + window.location.search;
    try { history.replaceState(history.state, "", v.length ? base + "#" + v : base); }
    catch (e) {}
});

static std::unordered_map<std::string, char*>& g_session_cache() {
    static std::unordered_map<std::string, char*> m;
    return m;
}

extern "C" const char* aiml_storage_session_get(const char* key) {
    if (!key) return nullptr;
    auto& cache = g_session_cache();
    auto it = cache.find(key);
    if (it != cache.end()) { aiml::rt::mem_release(it->second); cache.erase(it); }
    char* p = js_session_get(key);
    if (!p) return nullptr;
    cache[key] = p;
    return p;
}

extern "C" void aiml_storage_session_set(const char* key, const char* value) {
    if (!key) return;
    js_session_set(key, value ? value : "");
}

extern "C" int32_t aiml_storage_session_delete(const char* key) {
    if (!key) return 0;
    auto& cache = g_session_cache();
    auto it = cache.find(key);
    if (it != cache.end()) { aiml::rt::mem_release(it->second); cache.erase(it); }
    char* p = js_session_get(key);
    int32_t had = p ? 1 : 0;
    aiml::rt::mem_release(p);
    js_session_remove(key);
    return had;
}

extern "C" const char* aiml_storage_hash(void) {
    static char* last = nullptr;
    if (last) { aiml::rt::mem_release(last); last = nullptr; }
    last = js_location_hash();
    return last ? last : "";
}

extern "C" void aiml_storage_set_hash(const char* value) {
    js_set_location_hash(value ? value : "");
}

#else
/* ── Native POSIX backend: in-memory map mirrored to a flat file ────────── */

namespace {
static std::mutex g_storage_mtx;
static std::unordered_map<std::string, std::string>& g_storage_map() {
    static std::unordered_map<std::string, std::string> m;
    return m;
}
static bool g_loaded = false;

static std::string storage_file_path() {
    /* Use XDG_DATA_HOME if present, else ~/.local/share. */
    const char* const xdg = getenv("XDG_DATA_HOME");
    std::string base;
    if (xdg != nullptr && *xdg != 0) { base = xdg; }
    else {
        const char* home = getenv("HOME");
        if (home == nullptr || *home == 0) { home = "/tmp"; }
        base = std::string(home) + "/.local/share";
    }
    base += "/aiml";
    /* mkdir -p the directory; ignore errors (probably already exists). */
    static_cast<void>(mkdir(base.c_str(), (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH)));
    return base + "/storage.json";
}

static void load_locked_unsafe() {
    if (!g_loaded) {
        g_loaded = true;
        FILE* const f = aiml::rt::file_open(storage_file_path().c_str(), "r");
        if (f != nullptr) {
            // Values have any length (save games): one line can take many reads.
            // A line without a tab continues the value before it, which had a newline.
            std::array<char, 8192> part{};
            std::string line;
            std::string* last = nullptr;
            bool more = true;
            while (more) {
                more = aiml::rt::file_get_text(part.data(), sizeof(part), f) != nullptr;
                if (more) { line += part.data(); }
                const bool complete = !line.empty() && line.back() == '\n';
                if (complete || (!more && !line.empty())) {
                    if (complete) { line.pop_back(); }
                    const size_t tab = line.find('\t');
                    if (tab != std::string::npos) {
                        last = &g_storage_map()[line.substr(0, tab)];
                        *last = line.substr(tab + 1);
                    } else if (last != nullptr) {
                        *last += '\n';
                        *last += line;
                    } else {
                        // A continuation of nothing is no entry.
                    }
                    line.clear();
                }
            }
            static_cast<void>(aiml::rt::file_close(f));
        }
    }
}

static void persist_locked_unsafe() {
    std::string p = storage_file_path();
    std::string tmp = p + ".tmp";
    FILE* const f = aiml::rt::file_open(tmp.c_str(), "w");
    if (f == nullptr) {
        aiml::rt::err_print("[storage] cannot open %s for write\n", tmp.c_str());
        return;
    }
    for (auto& kv : g_storage_map()) {
        /* Skip entries with tabs/newlines in key — they would corrupt the file. */
        if (kv.first.find('\t') != std::string::npos ||
            kv.first.find('\n') != std::string::npos) { continue; }
        static_cast<void>(aiml::rt::file_print(f, "%s\t%s\n", kv.first.c_str(), kv.second.c_str()));
    }
    // Only a completely written file replaces the old one: after a failed write
    // (full disk) the old contents stay instead of a truncated copy.
    const bool write_failed = aiml::rt::file_error(f) != 0;
    if (aiml::rt::file_close(f) != 0 || write_failed) {
        aiml::rt::err_print("[storage] cannot write %s; keeping %s\n", tmp.c_str(), p.c_str());
        static_cast<void>(unlink(tmp.c_str()));
        return;
    }
    if (aiml::rt::file_rename(tmp.c_str(), p.c_str()) != 0) {
        aiml::rt::err_print("[storage] cannot replace %s\n", p.c_str());
    }
}
}  // namespace

// spec/71 §3: a missing key yields the zero value of string — the null pointer.
extern "C" const char* aiml_storage_get(const char* key) {
    if (key == nullptr) { return nullptr; }
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    load_locked_unsafe();
    auto it = g_storage_map().find(key);
    return it == g_storage_map().end() ? nullptr : it->second.c_str();
}

extern "C" void aiml_storage_set(const char* key, const char* value) {
    if (key == nullptr) { return; }
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    load_locked_unsafe();
    g_storage_map()[key] = value != nullptr ? value : "";
    persist_locked_unsafe();
}

// spec/71 §1.2: delete(k) → 1 if k was there, else 0.
extern "C" int32_t aiml_storage_delete(const char* key) {
    if (key == nullptr) { return 0; }
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    load_locked_unsafe();
    if (g_storage_map().erase(key) == 0) { return 0; }
    persist_locked_unsafe();
    return 1;
}

extern "C" int32_t aiml_storage_has(const char* key) {
    if (key == nullptr) { return 0; }
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    load_locked_unsafe();
    return g_storage_map().count(key) != 0 ? 1 : 0;
}

extern "C" void aiml_storage_clear(void) {
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    g_storage_map().clear();
    persist_locked_unsafe();
}

extern "C" const char* aiml_storage_host(void) {
    return "localhost";
}

extern "C" int32_t aiml_storage_is_secure(void) {
    return 0;   /* native has no page protocol */
}


/* Session store: this process only, never on disk (spec/23_2). */
namespace {
static std::unordered_map<std::string, std::string>& g_session_map() {
    static std::unordered_map<std::string, std::string> m;
    return m;
}
static std::string& g_hash_value() {
    static std::string h;
    return h;
}
}  // namespace

extern "C" const char* aiml_storage_session_get(const char* key) {
    if (key == nullptr) { return nullptr; }
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    auto it = g_session_map().find(key);
    return it == g_session_map().end() ? nullptr : it->second.c_str();
}

extern "C" void aiml_storage_session_set(const char* key, const char* value) {
    if (key == nullptr) { return; }
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    g_session_map()[key] = value != nullptr ? value : "";
}

extern "C" int32_t aiml_storage_session_delete(const char* key) {
    if (key == nullptr) { return 0; }
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    return g_session_map().erase(key) != 0 ? 1 : 0;
}

extern "C" const char* aiml_storage_hash(void) {
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    return g_hash_value().c_str();
}

extern "C" void aiml_storage_set_hash(const char* value) {
    std::lock_guard<std::mutex> lk(g_storage_mtx);
    g_hash_value() = value != nullptr ? value : "";
}

#endif
