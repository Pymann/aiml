#include "trace_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include <cstdlib>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <string>
#include <unordered_set>

// ── TraceRuntime ──────────────────────────────────────────────────────────────
// Internal C++ class — one singleton, owns the active-function set.

namespace {
class TraceRuntime {
    bool initialized_ = false;
    bool trace_all_   = false;
    std::unordered_set<std::string> active_;

public:
    void initFromString(const std::string& val) {
        if (val == "*" || val == "all") {
            trace_all_ = true;
            return;
        }
        // comma-separated list of function names (spaces stripped)
        size_t pos = 0;
        while (pos <= val.size()) {
            size_t comma = val.find(',', pos);
            if (comma == std::string::npos) { comma = val.size(); }
            std::string tok = val.substr(pos, comma - pos);
            // strip leading/trailing spaces
            const size_t s = tok.find_first_not_of(" \t");
            const size_t e = tok.find_last_not_of(" \t");
            if (s != std::string::npos) {
                active_.insert(tok.substr(s, e - s + 1));
            }
            pos = comma + 1;
        }
    }

    void init() {
        if (initialized_) { return; }
        initialized_ = true;
        const char* const env = getenv("AIML_TRACE");
        if (env == nullptr || *env == 0) { return; }
        initFromString(std::string(env));
    }

    void initBaked(const char* val) {
        if (initialized_) { return; }
        initialized_ = true;
        if (val == nullptr || *val == 0) { return; }
        initFromString(std::string(val));
    }

    bool is_active(const char* fname) const {
        if (!initialized_ || (!trace_all_ && active_.empty())) { return false; }
        if (trace_all_) { return true; }
        return active_.count(std::string(fname)) > 0;
    }

    void log(const char* fname, const char* dir, const char* args) const {
        aiml::rt::file_print(stderr, "[TRACE] %s %s(%s)\n", dir, fname, args != nullptr ? args : "");
    }
};

static TraceRuntime g_trace;
}  // namespace

extern "C" {

void aiml_trace_init() {
    g_trace.init();
}

void aiml_trace_init_baked(const char* val) {
    g_trace.initBaked(val);
}

int32_t aiml_trace_active(const char* fname) {
    return g_trace.is_active(fname) ? 1 : 0;
}

void aiml_trace(const char* fname, const char* dir, const char* args) {
    g_trace.log(fname, dir, args);
}

void aiml_trace_format(const char* fname, const char* format, ...) {
    aiml::rt::file_print(stderr, "[TRACE] => %s(", fname != nullptr ? fname : "?");
    va_list args;
    va_start(args, format);
    aiml::rt::file_vprint(stderr, format != nullptr ? format : "", args);
    va_end(args);
    static_cast<void>(aiml::rt::file_put_text(")\n", stderr));
}

// ── AIML_SIZETRACE emit ───────────────────────────────────────────────────────
// Compile-time gated: the compiler only emits calls to this for instrumented
// functions, so this just formats one line.
void aiml_sizetrace(const char* fname, const char* sym, const char* type,
                    long long size, const void* addr) {
    aiml::rt::file_print(stderr, "[SIZETRACE] %s | %-18s : %-22s size=%-6lld addr=%p\n",
            fname != nullptr ? fname : "?", sym != nullptr ? sym : "?", type != nullptr ? type : "?", size, addr);
}

} // extern "C"
