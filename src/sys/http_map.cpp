// AimlHttpMap — a tiny string→string map with the exact memory layout AIML's
// map<K:V> expects ({ size, capacity, occupied, keys, values }). It backs both
// HTTP header/cookie maps AND `sys.env` (see mem_runtime.cpp).
//
// It lives in its own translation unit — separate from http_runtime.cpp — so the
// WASM runtime (which has no HTTP server, sockets, or OpenSSL) can still link
// `sys.env`. http_runtime.cpp is native-only; this shim is portable (malloc/str*
// only) and is compiled into both the native library (source glob) and the WASM
// runtime (explicit source list in exodus-wasm-runtime.json).

#include "http_runtime.h"   // AimlHttpMap + aiml_http_map_* declarations
#include "rt_libc.h"  // C library access goes through aiml::rt
#include <cstdint>
#include "checked_alloc.h"

namespace {
// Header names are case-insensitive (RFC 9110 §5.1); query parameters, cookies
// and environment variables are not.
static char fold(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
static bool same_key(const char* lhs, const char* rhs, bool any_case) {
    if (!any_case) { return aiml::rt::str_compare(lhs, rhs) == 0; }
    while (*lhs != '\0' && fold(*lhs) == fold(*rhs)) { ++lhs; ++rhs; }
    return fold(*lhs) == fold(*rhs);
}
static char* map_strdup(const char* s) { return s != nullptr ? aiml::rt::str_duplicate(s) : nullptr; }
}  // namespace

extern "C" AimlHttpMap* aiml_http_map_new(void) {
    AimlHttpMap* const m = static_cast<AimlHttpMap*>(aiml_xcalloc(1, sizeof(AimlHttpMap)));
    const int32_t init_cap = 8;
    m->capacity = init_cap;
    m->occupied = static_cast<int8_t*>(aiml::rt::mem_alloc_zeroed(init_cap, 1));
    m->keys     = static_cast<char**>(aiml::rt::mem_alloc_zeroed(init_cap, sizeof(char*)));
    m->values   = static_cast<char**>(aiml::rt::mem_alloc_zeroed(init_cap, sizeof(char*)));
    return m;
}

namespace {
static void map_grow(AimlHttpMap* m) {
    const int32_t new_cap = m->capacity * 2;
    m->occupied = static_cast<int8_t*>(aiml::rt::mem_resize(m->occupied, new_cap));
    m->keys     = static_cast<char**>(aiml::rt::mem_resize(m->keys, new_cap * sizeof(char*)));
    m->values   = static_cast<char**>(aiml::rt::mem_resize(m->values, new_cap * sizeof(char*)));
    aiml::rt::mem_fill(&m->occupied[m->capacity], 0, new_cap - m->capacity);
    m->capacity = new_cap;
}

static void map_put(AimlHttpMap* m, const char* key, const char* val, bool any_case) {
    if (m == nullptr || key == nullptr) { return; }
    // Update existing
    for (int32_t i = 0; i < m->capacity; ++i) {
        if (m->occupied[i] != 0 && m->keys[i] != nullptr && same_key(m->keys[i], key, any_case)) {
            aiml::rt::mem_release(m->values[i]);
            m->values[i] = map_strdup(val);
            return;
        }
    }
    // Insert new
    if (m->size >= m->capacity * 3 / 4) { map_grow(m); }
    for (int32_t i = 0; i < m->capacity; ++i) {
        if (m->occupied[i] == 0) {
            m->occupied[i] = 1;
            m->keys[i]   = map_strdup(key);
            m->values[i] = map_strdup(val);
            m->size++;
            return;
        }
    }
}

static char* map_get(const AimlHttpMap* m, const char* key, bool any_case) {
    if (m == nullptr || key == nullptr) { return nullptr; }
    for (int32_t i = 0; i < m->capacity; ++i) {
        if (m->occupied[i] != 0 && m->keys[i] != nullptr && same_key(m->keys[i], key, any_case)) {
            return m->values[i];
        }
    }
    return nullptr;
}
}  // namespace

extern "C" void aiml_http_map_put(AimlHttpMap* m, const char* key, const char* val) { map_put(m, key, val, false); }
extern "C" char* aiml_http_map_get(const AimlHttpMap* m, const char* key) { return map_get(m, key, false); }

// The same for a map of HTTP headers: `Content-Type` and `content-type` are one
// entry.  It keeps the spelling it was first set with.
extern "C" void aiml_http_header_put(AimlHttpMap* m, const char* key, const char* val) { map_put(m, key, val, true); }
extern "C" char* aiml_http_header_get(const AimlHttpMap* m, const char* key) { return map_get(m, key, true); }

extern "C" int32_t aiml_http_map_len(const AimlHttpMap* m) {
    return m != nullptr ? m->size : 0;
}

extern "C" void aiml_http_map_free(AimlHttpMap* m) {
    if (m == nullptr) { return; }
    for (int32_t i = 0; i < m->capacity; ++i) {
        if (m->occupied[i] != 0) { aiml::rt::mem_release(m->keys[i]); aiml::rt::mem_release(m->values[i]); }
    }
    aiml::rt::mem_release(m->occupied); aiml::rt::mem_release(m->keys); aiml::rt::mem_release(m->values); aiml::rt::mem_release(m);
}
