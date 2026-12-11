// zim_runtime.cpp — the ZIM entry points inside libaiml (spec/33_2 §6).
//
// These are forwarders.  The libzim code lives in libaiml_zim.so and is loaded on FIRST USE,
// for the reason spelled out in zim_runtime.h: libzim drags in libxapian, and linking it into
// libaiml made libxapian a transitive dependency of every aiml program — which broke the link
// of projects that never touch a ZIM file.  A program that never calls compress.zim_* never
// loads the module and pays nothing.
//
// Without the module every call reports a ZimError naming what is missing, rather than failing
// as a null dereference somewhere in generated code.

#include "string_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "zim_runtime.h"

#include <array>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#if !defined(__wasm__) && !defined(__EMSCRIPTEN__)
#include <dlfcn.h>
#endif


namespace {

// The reason the module could not be loaded, and the error state for calls made anyway.
// Per thread, like the module's own error state, so two readers cannot overwrite each other.
thread_local int32_t g_stub_code = AIML_ZIM_OK;
thread_local char    g_stub_msg[512];

void stub_fail(int32_t code, const char* msg) {
    g_stub_code = code;
    aiml::rt::text_write(g_stub_msg, sizeof(g_stub_msg), "%s", msg != nullptr ? msg : "");
}

const char* g_load_error = nullptr;

// Load libaiml_zim.so once.  Returns nullptr when it is not there, and remembers why.
const AimlZimApi* module_api() {
#if defined(__wasm__) || defined(__EMSCRIPTEN__)
    g_load_error = "ZIM archives need libzim, which is not available in a wasm build";
    return nullptr;
#else
    static const AimlZimApi* api = nullptr;
    static bool tried = false;
    if (tried) { return api; }
    tried = true;

    // Relative to libaiml itself first: dladdr gives the path of the object this code is in, so
    // the module is found whatever the caller's rpath looks like.  Two layouts: installed side
    // by side in one lib directory, and the build tree, where each config writes into its own
    // out/<name>/ folder.
    void* handle = nullptr;
    Dl_info info;
    if (dladdr(reinterpret_cast<void*>(&module_api), &info) != 0 && info.dli_fname != nullptr) {
        const char* slash = aiml::rt::str_find_last_char(info.dli_fname, '/');
        if (slash != nullptr) {
            size_t dir = static_cast<size_t>((slash - info.dli_fname)) + 1;
            static const std::array<const char*, 2> rel = { "libaiml_zim.so",
                                                          "../libaiml_zim/libaiml_zim.so" };
            for (size_t i = 0; i < rel.size() && handle == nullptr; i++) {
                std::array<char, 4096> path{};
                size_t n = aiml::rt::str_length(rel[i]) + 1;
                if (dir + n > sizeof(path)) { continue; }
                aiml::rt::mem_copy(path.data(), info.dli_fname, dir);
                aiml::rt::mem_copy(&path[dir], rel[i], n);
                handle = dlopen(path.data(), RTLD_NOW | RTLD_LOCAL);
            }
        }
    }
    // Then the ordinary search (rpath, LD_LIBRARY_PATH, ld.so.conf).
    if (handle == nullptr) { handle = dlopen("libaiml_zim.so", RTLD_NOW | RTLD_LOCAL); }
    if (handle == nullptr) {
        g_load_error = "ZIM support is not installed: libaiml_zim.so could not be loaded "
                       "(build it with `aiml build --all`, which also fetches "
                       "libzim)";
        return nullptr;
    }

    typedef const AimlZimApi* (*api_fn)(void);
    api_fn get = reinterpret_cast<api_fn>(dlsym(handle, "aiml_zim_module_api"));
    if (get == nullptr) {
        g_load_error = "libaiml_zim.so does not export aiml_zim_module_api — a stale module";
        return nullptr;
    }
    const AimlZimApi* candidate = get();
    if (candidate == nullptr || candidate->version != AIML_ZIM_API_VERSION) {
        g_load_error = "libaiml_zim.so was built against a different ZIM API version";
        return nullptr;
    }
    api = candidate;
    return api;
#endif
}

// Report "no module" in the shape every caller already handles.
const AimlZimApi* api_or_fail(int32_t code) {
    const AimlZimApi* const api = module_api();
    if (api == nullptr) { stub_fail(code, g_load_error); }
    return api;
}

} // namespace

extern "C" int32_t aiml_zim_last_code(void) {
    const AimlZimApi* const api = module_api();
    return api != nullptr ? api->last_code() : g_stub_code;
}

extern "C" char* aiml_zim_last_message(void) {
    const AimlZimApi* const api = module_api();
    if (api != nullptr) { return api->last_message(); }
    return aiml_str_dup(g_stub_msg);
}

extern "C" void* aiml_zim_open(const char* path) {
    g_stub_code = AIML_ZIM_OK;
    const AimlZimApi* const api = api_or_fail(AIML_ZIM_E_OPEN);
    return api != nullptr ? api->open(path) : nullptr;
}

extern "C" void aiml_zim_close(void* handle) {
    const AimlZimApi* const api = module_api();
    if (api != nullptr) { api->close(handle); }
}

extern "C" int64_t aiml_zim_entry_count(void* handle) {
    const AimlZimApi* const api = module_api();
    return api != nullptr ? api->entry_count(handle) : 0;
}

extern "C" int64_t aiml_zim_article_count(void* handle) {
    const AimlZimApi* const api = module_api();
    return api != nullptr ? api->article_count(handle) : 0;
}

extern "C" int64_t aiml_zim_scan_count(void* handle) {
    const AimlZimApi* const api = module_api();
    return api != nullptr ? api->scan_count(handle) : 0;
}

extern "C" char* aiml_zim_uuid(void* handle) {
    const AimlZimApi* const api = module_api();
    return api != nullptr ? api->uuid(handle) : aiml_str_dup("");
}

extern "C" char* aiml_zim_metadata(void* handle, const char* key) {
    const AimlZimApi* const api = module_api();
    return api != nullptr ? api->metadata(handle, key) : aiml_str_dup("");
}

extern "C" int32_t aiml_zim_checksum_ok(void* handle) {
    const AimlZimApi* const api = module_api();
    return api != nullptr ? api->checksum_ok(handle) : 0;
}

extern "C" void aiml_zim_by_path(void* handle, const char* path, AimlZimEntry* out) {
    g_stub_code = AIML_ZIM_OK;
    const AimlZimApi* const api = module_api();
    if (api != nullptr) { api->by_path(handle, path, out); return; }
    // No module: report it rather than letting a caller read an uninitialised entry as "found".
    stub_fail(AIML_ZIM_E_OPEN, g_load_error);
    if (out != nullptr) { aiml::rt::mem_fill(out, 0, sizeof(*out)); }
    if (out != nullptr) { out->position = -1; }
}

extern "C" void aiml_zim_by_title(void* handle, const char* title, AimlZimEntry* out) {
    g_stub_code = AIML_ZIM_OK;
    const AimlZimApi* const api = module_api();
    if (api != nullptr) { api->by_title(handle, title, out); return; }
    stub_fail(AIML_ZIM_E_OPEN, g_load_error);
    if (out != nullptr) { aiml::rt::mem_fill(out, 0, sizeof(*out)); }
    if (out != nullptr) { out->position = -1; }
}

extern "C" int32_t aiml_zim_resolve(void* handle, const AimlZimEntry* in, AimlZimEntry* out) {
    const AimlZimApi* const api = api_or_fail(AIML_ZIM_E_OPEN);
    if (api == nullptr) {
        if (out != nullptr) { aiml::rt::mem_fill(out, 0, sizeof(*out)); out->position = -1; }
        return g_stub_code;
    }
    return api->resolve(handle, in, out);
}

extern "C" char* aiml_zim_str(void* handle, const AimlZimEntry* entry, int32_t which) {
    const AimlZimApi* const api = module_api();
    return api != nullptr ? api->str(handle, entry, which) : aiml_str_dup("");
}

extern "C" void* aiml_zim_content(void* handle, const AimlZimEntry* entry) {
    const AimlZimApi* const api = api_or_fail(AIML_ZIM_E_OPEN);
    return api != nullptr ? api->content(handle, entry) : nullptr;
}

extern "C" char* aiml_zim_content_str(void* handle, const AimlZimEntry* entry) {
    const AimlZimApi* const api = api_or_fail(AIML_ZIM_E_OPEN);
    return api != nullptr ? api->content_str(handle, entry) : nullptr;
}

extern "C" int32_t aiml_zim_scan(void* handle, int64_t from, int32_t count, void* list_ptr) {
    const AimlZimApi* const api = api_or_fail(AIML_ZIM_E_OPEN);
    return api != nullptr ? api->scan(handle, from, count, list_ptr) : 0;
}

extern "C" void aiml_zim_cache(int64_t clusters) {
    // Takes effect for archives opened later, so it is worth recording even before the module
    // is loaded: the module reads the same environment variable when it opens one.
    if (clusters < 1) { clusters = 1; }
    char buf[32]{};
    aiml::rt::text_write(buf, sizeof(buf), "%lld", static_cast<long long>(clusters));
#if !defined(__wasm__) && !defined(__EMSCRIPTEN__)
    static_cast<void>(setenv("ZIM_CLUSTERCACHE", buf, 1));   // a cache size hint only
#endif
    const AimlZimApi* const api = module_api();
    if (api != nullptr) { api->cache(clusters); }
}
