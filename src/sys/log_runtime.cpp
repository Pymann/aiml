/* ── log_runtime.cpp — Spec 46: leveled logging ──────────────────────────── */

#include <array>
#include "log_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <atomic>
#include <mutex>
#include <string>
#include <unistd.h>   /* isatty */

/* ── Internal state ──────────────────────────────────────────────────────── */

namespace {
enum LogLevel : int {
    LVL_VERBOSE = 0,
    LVL_DEBUG   = 1,
    LVL_INFO    = 2,
    LVL_WARN    = 3,
    LVL_ERROR   = 4,
    LVL_FATAL   = 5,
};

static std::atomic<int> g_threshold{LVL_INFO};
static FILE*            g_log_file   = nullptr;
static std::mutex       g_log_mutex;
static std::atomic<int> g_stderr_tty{-1};  /* -1 = uninitialized */

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static bool stderr_is_tty() {
    if (g_stderr_tty < 0) { g_stderr_tty = isatty(STDERR_FILENO) != 0 ? 1 : 0; }
    return g_stderr_tty == 1;
}

static const char* level_tag(int32_t lvl) {
    switch (lvl) {
        case LVL_VERBOSE: return "VERBOSE";
        case LVL_DEBUG:   return "DEBUG";
        case LVL_INFO:    return "INFO";
        case LVL_WARN:    return "WARN";
        case LVL_ERROR:   return "ERROR";
        case LVL_FATAL:   return "FATAL";
        case 100:         return "DEPRECATED";
        case 101:         return "SYSTEM";
        default:          return "???";
    }
}

/* ANSI color codes */
static const char* level_color(int32_t lvl) {
    switch (lvl) {
        case LVL_VERBOSE: return "\x1b" "[90m";        /* dark gray  */
        case LVL_DEBUG:   return "\x1b" "[36m";        /* cyan       */
        case LVL_INFO:    return "\x1b" "[32m";        /* green      */
        case LVL_WARN:    return "\x1b" "[33m";        /* yellow     */
        case LVL_ERROR:   return "\x1b" "[31m";        /* red        */
        case LVL_FATAL:   return "\x1b" "[1;31m";      /* red bold   */
        case 100:         return "\x1b" "[35m";        /* magenta    */
        case 101:         return "\x1b" "[34m";        /* blue       */
        default:          return "";
    }
}

static void emit(int32_t lvl, const char* msg, const char* loc) {
    /* Timestamp */
    const time_t now = time(nullptr);
    struct tm tm_buf{};
    std::array<char, 20> ts{};
    if (localtime_r(&now, &tm_buf) != nullptr) {
        static_cast<void>(strftime(ts.data(), sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf));
    }

    const char* const tag = level_tag(lvl);

    std::lock_guard<std::mutex> lock(g_log_mutex);

    /* stderr — with optional color */
    if (stderr_is_tty()) {
        const char* const c = level_color(lvl);
        aiml::rt::err_print("%s %s[%-10s]\x1b" "[0m %s  (%s)\n", ts.data(), c, tag, msg != nullptr ? msg : "", loc != nullptr ? loc : "?");
    } else {
        aiml::rt::err_print("%s [%-10s] %s  (%s)\n", ts.data(), tag, msg != nullptr ? msg : "", loc != nullptr ? loc : "?");
    }

    /* file mirror — never colored */
    if (g_log_file != nullptr) {
        static_cast<void>(aiml::rt::file_print(g_log_file, "%s [%-10s] %s  (%s)\n", ts.data(), tag, msg != nullptr ? msg : "", loc != nullptr ? loc : "?"));
        static_cast<void>(aiml::rt::file_flush(g_log_file));
    }
}

/* ── Filterable levels ───────────────────────────────────────────────────── */

static inline void log_filtered(int32_t lvl, const char* msg, const char* loc) {
    if (lvl >= g_threshold) { emit(lvl, msg, loc); }
}
}  // namespace

extern "C" void aiml_log_verbose(const char* msg, const char* loc)    { log_filtered(LVL_VERBOSE, msg, loc); }
extern "C" void aiml_log_debug(const char* msg, const char* loc)      { log_filtered(LVL_DEBUG,   msg, loc); }
extern "C" void aiml_log_info(const char* msg, const char* loc)       { log_filtered(LVL_INFO,    msg, loc); }
extern "C" void aiml_log_warn(const char* msg, const char* loc)       { log_filtered(LVL_WARN,    msg, loc); }
extern "C" void aiml_log_error(const char* msg, const char* loc)      { log_filtered(LVL_ERROR,   msg, loc); }

extern "C" void aiml_log_fatal(const char* msg, const char* loc) {
    emit(LVL_FATAL, msg, loc);
    exit(1);
}

/* ── Always-visible levels ───────────────────────────────────────────────── */

extern "C" void aiml_log_deprecated(const char* msg, const char* loc) { emit(100, msg, loc); }
extern "C" void aiml_log_system(const char* msg, const char* loc)     { emit(101, msg, loc); }

/* ── Configuration ───────────────────────────────────────────────────────── */

extern "C" void aiml_log_set_level(const char* level) {
    if (level == nullptr) { return; }
    if      (aiml::rt::str_compare(level, "verbose") == 0) { g_threshold = LVL_VERBOSE; }
    else if (aiml::rt::str_compare(level, "debug")   == 0) { g_threshold = LVL_DEBUG; }
    else if (aiml::rt::str_compare(level, "info")    == 0) { g_threshold = LVL_INFO; }
    else if (aiml::rt::str_compare(level, "warn")    == 0) { g_threshold = LVL_WARN; }
    else if (aiml::rt::str_compare(level, "error")   == 0) { g_threshold = LVL_ERROR; }
    else if (aiml::rt::str_compare(level, "fatal")   == 0) { g_threshold = LVL_FATAL; } else {
        // No other case.
    }
}

extern "C" void aiml_log_set_file(const char* path) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file != nullptr) { static_cast<void>(aiml::rt::file_close(g_log_file)); g_log_file = nullptr; }
    if (path != nullptr && path[0] != '\0') {
        g_log_file = aiml::rt::file_open(path, "ae");   // e: close-on-exec (spec/23 §5.1)
    }
}

/* ── Diagnostic trace ring (AIML_MODEL_TRACE) ─────────────────────────────── */

namespace {

struct TraceEvent {
    const void*   ptr;      /* subject object                                  */
    const char*   op;       /* static/literal op name                          */
    uintptr_t a;        /* op-specific (e.g. magic)                         */
    uintptr_t b;        /* op-specific (e.g. refcount)                      */
    uintptr_t seq;      /* monotonic order                                 */
    std::array<char, 24> note; /* short inline note (copied)                      */
};

constexpr int32_t TRACE_RING = 1024;

std::mutex               g_trace_mutex;
std::array<TraceEvent, TRACE_RING> g_trace_ring;
uintptr_t            g_trace_next = 0;     /* write cursor (mod TRACE_RING) */
std::atomic<unsigned long> g_trace_seq{0};

int32_t compute_trace_level() {
    const char* const v = getenv("AIML_MODEL_TRACE");
    int32_t ret_val = 0;
    if (v != nullptr && v[0] != 0) {
        const int32_t n = atoi(v);
        ret_val = n > 0 ? n : (aiml::rt::str_compare(v, "0") == 0 ? 0 : 1);
    }
    return ret_val;
}

} // namespace

extern "C" int32_t aiml_trace_level(void) {
    static int32_t cached = compute_trace_level();   /* thread-safe init (C++11)   */
    return cached;
}

extern "C" void aiml_trace_record(const char* op, const void* ptr,
                                  uintptr_t a, uintptr_t b, const char* note) {
    if (aiml_trace_level() == 0) { return; }
    std::lock_guard<std::mutex> lock(g_trace_mutex);
    TraceEvent& e = g_trace_ring[g_trace_next % TRACE_RING];
    e.ptr = ptr;
    e.op  = op != nullptr ? op : "?";
    e.a   = a;
    e.b   = b;
    e.seq = ++g_trace_seq;
    if (note != nullptr) { aiml::rt::str_copy_n(e.note.data(), note, sizeof(e.note) - 1); e.note[sizeof(e.note) - 1] = '\0'; }
    else      { e.note[0] = '\0'; }
    ++g_trace_next;
}

extern "C" void aiml_trace_dump(const void* ptr, const char* reason) {
    if (aiml_trace_level() == 0) { return; }
    std::lock_guard<std::mutex> lock(g_trace_mutex);
    aiml::rt::err_print("\n==== AIML_MODEL_TRACE dump: %s  (ptr=%p) ====\n",
            reason != nullptr ? reason : "?", ptr);
    if (g_log_file != nullptr) {
        static_cast<void>(aiml::rt::file_print(g_log_file, "\n==== AIML_MODEL_TRACE dump: %s  (ptr=%p) ====\n",
                reason != nullptr ? reason : "?", ptr));
    }
    const uintptr_t total = g_trace_next < static_cast<uintptr_t>(TRACE_RING) ? g_trace_next : static_cast<uintptr_t>(TRACE_RING);
    const uintptr_t start = g_trace_next >= static_cast<uintptr_t>(TRACE_RING) ? g_trace_next - TRACE_RING : 0;
    for (uintptr_t i = 0; i < total; ++i) {
        const TraceEvent& e = g_trace_ring[(start + i) % TRACE_RING];
        if (ptr != nullptr && e.ptr != ptr) { continue; }
        aiml::rt::err_print("  #%lu  %-14s ptr=%p a=0x%lx b=%lu %s\n",
                e.seq, e.op, e.ptr, e.a, e.b, e.note.data());
        if (g_log_file != nullptr) {
            static_cast<void>(aiml::rt::file_print(g_log_file, "  #%lu  %-14s ptr=%p a=0x%lx b=%lu %s\n",
                    e.seq, e.op, e.ptr, e.a, e.b, e.note.data()));
        }
    }
    aiml::rt::err_print("==== end dump ====\n\n");
    if (g_log_file != nullptr) { static_cast<void>(aiml::rt::file_print(g_log_file, "==== end dump ====\n\n")); static_cast<void>(aiml::rt::file_flush(g_log_file)); }
}

/* ── spec/22: Nachricht des letzten Wurfs ────────────────────────────────── */

namespace {
static thread_local std::string g_last_thrown_msg;
}  // namespace

extern "C" void aiml_note_thrown_message(const char* msg) {
    g_last_thrown_msg = msg != nullptr ? msg : "";
}

extern "C" const char* aiml_last_thrown_message(void) {
    return g_last_thrown_msg.empty() ? nullptr : g_last_thrown_msg.c_str();
}
