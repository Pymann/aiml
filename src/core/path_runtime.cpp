#include <vector>
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "path_runtime.h"
#include "../sys/string_runtime.h"
#include <filesystem>
#include <unordered_map>
#include <mutex>
#include <cstddef>
#include <cstdlib>
#include <climits>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

// ── Intern table ─────────────────────────────────────────────────────────────
// Maps normalized path strings → heap-allocated char* (stable, never freed).
// Pointers are used as path identity: p1 == p2  ↔  same address.

// runtime-owned intern table (spec/61 Class 2 path) — never destroyed, so interned strings stay reachable
namespace {
static std::unordered_map<std::string, const char*>& intern_table() {
    static auto& inst = *new std::unordered_map<std::string, const char*>();
    return inst;
}
static std::mutex g_mutex;

static const char* g_empty_path = "";  // sentinel for empty paths

static std::string normalize(const std::string& raw) {
    if (raw.empty()) { return ""; }
    try {
        // lexically_normal: resolves . and .., collapses //, no filesystem access
        return fs::path(raw).lexically_normal().string();
    } catch (...) {
        return raw;
    }
}

static const char* intern_str(const std::string& norm) {
    const char* ret_val{};
    if (norm.empty()) {
        ret_val = g_empty_path;
    } else {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = intern_table().find(norm);
        if (it != intern_table().end()) {
            ret_val = it->second;
        } else {
            char* const copy = new char[norm.size() + 1];
            aiml::rt::mem_copy(copy, norm.c_str(), norm.size() + 1);
            intern_table()[norm] = copy;
            ret_val = copy;
        }
    }
    return ret_val;
}
}  // namespace

extern "C" const char* aiml_path_intern(const char* raw) {
    if (raw == nullptr || raw[0] == '\0') { return g_empty_path; }
    return intern_str(normalize(raw));
}

// ── Composition ──────────────────────────────────────────────────────────────

extern "C" const char* aiml_path_join(const char* lhs, const char* rhs) {
    if (rhs == nullptr || rhs[0] == '\0') { return aiml_path_intern(lhs); }
    if (lhs == nullptr || lhs[0] == '\0') { return aiml_path_intern(rhs); }
    try {
        fs::path result = fs::path(lhs) / fs::path(rhs);
        return intern_str(result.lexically_normal().string());
    } catch (...) {
        return aiml_path_intern(lhs);
    }
}

// ── Decomposition ────────────────────────────────────────────────────────────

extern "C" const char* aiml_path_parent(const char* p) {
    if (p == nullptr || p[0] == '\0') { return g_empty_path; }
    try {
        std::string par = fs::path(p).parent_path().lexically_normal().string();
        return intern_str(par);
    } catch (...) { return g_empty_path; }
}

// spec/61 §7: string results are owned rc strings (header at ptr-8), never raw malloc.
namespace {
static char* dup_string(const std::string& s) {
    return aiml_str_ndup(s.c_str(), s.size());
}
}  // namespace

extern "C" const char* aiml_path_name(const char* p) {
    if (p == nullptr || p[0] == '\0') { return aiml_str_dup(""); }
    try { return dup_string(fs::path(p).filename().string()); } catch (...) { return aiml_str_dup(""); }
}

extern "C" const char* aiml_path_stem(const char* p) {
    if (p == nullptr || p[0] == '\0') { return aiml_str_dup(""); }
    try { return dup_string(fs::path(p).stem().string()); } catch (...) { return aiml_str_dup(""); }
}

extern "C" const char* aiml_path_extension(const char* p) {
    if (p == nullptr || p[0] == '\0') { return aiml_str_dup(""); }
    try { return dup_string(fs::path(p).extension().string()); } catch (...) { return aiml_str_dup(""); }
}

extern "C" const char* aiml_path_root(const char* p) {
    if (p == nullptr || p[0] == '\0') { return g_empty_path; }
    try { return intern_str(fs::path(p).root_path().string()); } catch (...) { return g_empty_path; }
}

// ── Properties ───────────────────────────────────────────────────────────────

extern "C" int32_t aiml_path_is_absolute(const char* p) {
    if (p == nullptr || p[0] == '\0') { return 0; }
    try { return fs::path(p).is_absolute() ? 1 : 0; } catch (...) { return 0; }
}

extern "C" int32_t aiml_path_is_relative(const char* p) {
    if (p == nullptr || p[0] == '\0') { return 1; }
    try { return fs::path(p).is_relative() ? 1 : 0; } catch (...) { return 1; }
}

extern "C" int32_t aiml_path_is_empty(const char* p) {
    return (p == nullptr || p[0] == '\0') ? 1 : 0;
}

extern "C" int32_t aiml_path_depth(const char* p) {
    if (p == nullptr || p[0] == '\0') { return 0; }
    try {
        int32_t n = 0;
        for (const auto& comp : fs::path(p)) {
            std::string s = comp.string();
            if (s != "/" && s != "\\" && !s.empty()) { ++n; }
        }
        return n;
    } catch (...) { return 0; }
}

// ── Relative path ─────────────────────────────────────────────────────────────

extern "C" const char* aiml_path_relative_to(const char* p, const char* base) {
    if (p == nullptr || base == nullptr) { return g_empty_path; }
    try {
        fs::path rel = fs::path(p).lexically_relative(fs::path(base));
        return intern_str(rel.string());
    } catch (...) { return g_empty_path; }
}

// ── Safe join ────────────────────────────────────────────────────────────────

extern "C" const char* aiml_path_safe_join(const char* base, const char* rhs) {
    if (base == nullptr || rhs == nullptr) { return nullptr; }
    try {
        fs::path result = (fs::path(base) / fs::path(rhs)).lexically_normal();
        // Check that result starts with base (after normalization)
        fs::path norm_base = fs::path(base).lexically_normal();
        std::string rb = result.string();
        std::string bb = norm_base.string();
        if (rb.size() < bb.size() || rb.substr(0, bb.size()) != bb) {
            // Traversal detected: result escapes base
            return nullptr;
        }
        return intern_str(result.string());
    } catch (...) { return nullptr; }
}

// ── Conversion ───────────────────────────────────────────────────────────────

extern "C" const char* aiml_path_to_string(const char* p) {
    return aiml_str_dup(p != nullptr ? p : g_empty_path);
}

// ── Platform directories ─────────────────────────────────────────────────────

extern "C" const char* aiml_path_home(void) {
    const char* const h = std::getenv("HOME");
    if (h != nullptr && h[0] != 0) { return intern_str(normalize(h)); }
    // Fallback: read from /etc/passwd
    return intern_str("/");
}

extern "C" const char* aiml_path_temp_dir(void) {
    try { return intern_str(fs::temp_directory_path().string()); }
    catch (...) { return intern_str("/tmp"); }
}

extern "C" const char* aiml_path_cwd(void) {
    try { return intern_str(fs::current_path().string()); }
    catch (...) {
        char buf[PATH_MAX]{};
        if (getcwd(buf, sizeof(buf)) != nullptr) { return intern_str(buf); }
        return g_empty_path;
    }
}

extern "C" const char* aiml_path_current_exe(void) {
    char buf[PATH_MAX]{};
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) { buf[n] = '\0'; return intern_str(buf); }
    return g_empty_path;
}

extern "C" const char* aiml_path_config_dir(const char* app_name) {
    std::string base;
    const char* const xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg != nullptr && xdg[0] != 0) {
        base = xdg;
    } else {
        const char* const h = std::getenv("HOME");
        base = h != nullptr ? std::string(h) + "/.config" : "/tmp";
    }
    if (app_name != nullptr && app_name[0] != 0) {
        base += std::string("/") + app_name;
    }
    return intern_str(normalize(base));
}

// ── Filesystem operations ─────────────────────────────────────────────────────

extern "C" int32_t aiml_io_exists(const char* p) {
    if (p == nullptr || p[0] == '\0') { return 0; }
    try { return fs::exists(p) ? 1 : 0; } catch (...) { return 0; }
}

extern "C" int32_t aiml_io_is_dir(const char* p) {
    if (p == nullptr || p[0] == '\0') { return 0; }
    try { return fs::is_directory(p) ? 1 : 0; } catch (...) { return 0; }
}

extern "C" int32_t aiml_io_is_file(const char* p) {
    if (p == nullptr || p[0] == '\0') { return 0; }
    try { return fs::is_regular_file(p) ? 1 : 0; } catch (...) { return 0; }
}

extern "C" long long aiml_io_file_size(const char* p) {
    if (p == nullptr || p[0] == '\0') { return -1; }
    try { return static_cast<long long>(fs::file_size(p)); }
    catch (...) { return -1; }
}

extern "C" int32_t aiml_io_mkdir(const char* p) {
    if (p == nullptr || p[0] == '\0') { return -1; }
    try { return fs::create_directory(p) ? 0 : -1; } catch (...) { return -1; }
}

extern "C" int32_t aiml_io_mkdir_all(const char* p) {
    if (p == nullptr || p[0] == '\0') { return -1; }
    try { fs::create_directories(p); return 0; } catch (...) { return -1; }
}

extern "C" int32_t aiml_io_remove(const char* p) {
    if (p == nullptr || p[0] == '\0') { return -1; }
    try { return fs::remove(p) ? 0 : -1; } catch (...) { return -1; }
}

extern "C" int32_t aiml_io_remove_all(const char* p) {
    if (p == nullptr || p[0] == '\0') { return -1; }
    try { fs::remove_all(p); return 0; } catch (...) { return -1; }
}

extern "C" int32_t aiml_io_rename(const char* src, const char* dst) {
    if (src == nullptr || dst == nullptr) { return -1; }
    try { fs::rename(src, dst); return 0; } catch (...) { return -1; }
}

// spec/42: set/remove the executable bit.  For content-addressed trees it is
// the ONLY mode bit that goes into the hash (doc/spec/92 §92.2): it changes the
// behaviour, while uid/gid/timestamps only make builds unreproducible.
extern "C" int32_t aiml_io_set_exec(const char* p, int32_t on) {
    if (p == nullptr || *p == 0) { return -1; }
    try {
        const fs::perms bits = fs::perms::owner_exec | fs::perms::group_exec
                             | fs::perms::others_exec;
        fs::permissions(p, bits,
                        on != 0 ? fs::perm_options::add : fs::perm_options::remove);
        return 0;
    } catch (...) { return -1; }
}

// spec/42: symbolic link.  `target` may be relative and need not exist (yet)
// — that is exactly what materialising a tree needs, whose
// link target only comes into being later.
extern "C" int32_t aiml_io_symlink(const char* target, const char* link_path) {
    if (target == nullptr || link_path == nullptr || *target == 0 || *link_path == 0) { return -1; }
    try { fs::create_symlink(target, link_path); return 0; } catch (...) { return -1; }
}

// spec/42: is the path ITSELF a symbolic link (without following it)?
extern "C" int32_t aiml_io_is_symlink(const char* p) {
    if (p == nullptr || *p == 0) { return 0; }
    try { return fs::is_symlink(fs::symlink_status(p)) ? 1 : 0; } catch (...) { return 0; }
}

// spec/42 + spec/61 §7: target of a symbolic link as an owned rc string;
// "" if the path is not one or cannot be read.
extern "C" char* aiml_io_read_link(const char* p) {
    if (p == nullptr || *p == 0) { return aiml_str_dup(""); }
    try {
        if (!fs::is_symlink(fs::symlink_status(p))) { return aiml_str_dup(""); }
        return aiml_str_dup(fs::read_symlink(p).string().c_str());
    } catch (...) { return aiml_str_dup(""); }
}

// spec/42: hard link — two names for the same content, without copying.
// The basis for content-addressed stores: taking a file into the store
// and materialising a tree from it this way costs no second data block.
// -1 also on a file system boundary (then the caller must copy) or if
// the target exists — the caller decides whether that is an error.
extern "C" int32_t aiml_io_link(const char* src, const char* dst) {
    if (src == nullptr || dst == nullptr || *src == 0 || *dst == 0) { return -1; }
    try { fs::create_hard_link(src, dst); return 0; } catch (...) { return -1; }
}

// spec/42 + spec/61 §7: owned rc string; "" when the file cannot be read.
// Virtual files (/proc, /sys) report SIZE 0 and still deliver content.  Whoever
// takes the size for sizing gets an empty string there — measured
// 2026-10-17 on `/proc/self/stat` (cosmos doc/spec/109 wanted to read its own CPU load
// and got 0).  Hence: the size as a HINT for the first allocation, reading goes on until
// EOF.  For ordinary files it stays at exactly one `fread`.
namespace {
static char* aiml_io_read_stream(FILE* f, size_t hint) {
    size_t cap = hint > 0 ? hint : 4096;
    size_t len = 0;
    char* buf = aiml_str_alloc(cap);
    if (buf == nullptr) { return nullptr; }
    for (;;) {
        size_t room = cap - len;
        if (room == 0) {
            const size_t ncap = cap * 2;
            char* const nbuf = aiml_str_alloc(ncap);
            if (nbuf == nullptr) { aiml_str_decref(buf); return nullptr; }
            aiml::rt::mem_copy(nbuf, buf, len);
            aiml_str_decref(buf);
            buf = nbuf;
            cap = ncap;
            room = cap - len;
        }
        const size_t rd = aiml::rt::file_read(&buf[len], 1, room, f);
        len += rd;
        if (rd < room) { break; }          // EOF or error
    }
    buf[len] = '\0';
    return buf;
}
}  // namespace

extern "C" char* aiml_io_read_file(const char* p) {
    if (p == nullptr || p[0] == '\0') { return aiml_str_dup(""); }
    FILE* const f = aiml::rt::file_open(p, "rb");
    if (f == nullptr) { return aiml_str_dup(""); }
    intptr_t sz = 0;
    if (aiml::rt::file_seek(f, 0, SEEK_END) == 0) {
        sz = aiml::rt::file_tell(f);
        aiml::rt::file_rewind(f);
    }
    if (sz < 0) { sz = 0; }
    char* const buf = aiml_io_read_stream(f, static_cast<size_t>(sz));
    static_cast<void>(aiml::rt::file_close(f));
    if (buf == nullptr) { return aiml_str_dup(""); }
    return buf;
}

extern "C" int32_t aiml_io_write_file(const char* p, const char* content) {
    if (p == nullptr || p[0] == '\0') { return -1; }
    FILE* const f = aiml::rt::file_open(p, "wb");
    if (f == nullptr) { return -1; }
    const size_t len = content != nullptr ? aiml::rt::str_length(content) : 0;
    if (len > 0) {
        const size_t written = aiml::rt::file_write(content, 1, len, f);
        // fclose flushes the buffer: a full disk shows up here, not in fwrite.
        const bool closed = aiml::rt::file_close(f) == 0;
        return (written == len && closed) ? 0 : -1;
    }
    return aiml::rt::file_close(f) == 0 ? 0 : -1;
}

// Binary-safe variant used when io.write_file receives a buffer<u8>:
// writes exactly `len` bytes (embedded NULs included).
extern "C" int32_t aiml_io_write_file_buf(const char* p, const void* data, int32_t len) {
    if (p == nullptr || p[0] == '\0' || len < 0) { return -1; }
    FILE* const f = aiml::rt::file_open(p, "wb");
    if (f == nullptr) { return -1; }
    const size_t n = static_cast<size_t>(len);
    const size_t written = (n > 0 && data != nullptr) ? aiml::rt::file_write(data, 1, n, f) : 0;
    const int32_t rc = aiml::rt::file_close(f);
    if (n > 0 && data == nullptr) { return -1; }
    return (written == n && rc == 0) ? 0 : -1;
}

// io.append_from(dst, src): appends the bytes of file `src` to file `dst`
// (created if missing), streaming in 1 MiB blocks — binary-safe and
// independent of the file size.  Returns the number of bytes appended, or -1.
extern "C" int64_t aiml_io_append_from(const char* dst, const char* src) {
    if (dst == nullptr || src == nullptr || dst[0] == '\0' || src[0] == '\0') { return -1; }
    if (aiml::rt::str_compare(dst, src) == 0) { return -1; }      // would read what it writes
    FILE* const in = aiml::rt::file_open(src, "rb");
    if (in == nullptr) { return -1; }
    FILE* const out = aiml::rt::file_open(dst, "ab");
    if (out == nullptr) { static_cast<void>(aiml::rt::file_close(in)); return -1; }
    struct stat in_st {};
    struct stat out_st {};
    bool same_file = ::fstat(::fileno(in), &in_st) == 0;
    if (same_file) { same_file = ::fstat(::fileno(out), &out_st) == 0; }
    if (same_file) { same_file = in_st.st_dev == out_st.st_dev && in_st.st_ino == out_st.st_ino; }
    if (same_file) {
        static_cast<void>(aiml::rt::file_close(in)); static_cast<void>(aiml::rt::file_close(out)); return -1;  // same file via another path
    }
    std::vector<char> buf(1U << 20);
    int64_t total = 0;
    bool ok = true;
    while (true) {
        const size_t got = aiml::rt::file_read(buf.data(), 1, buf.size(), in);
        if (got > 0) {
            if (aiml::rt::file_write(buf.data(), 1, got, out) != got) { ok = false; break; }
        }
        total += static_cast<int64_t>(got);
        if (got < buf.size()) { if (aiml::rt::file_error(in) != 0) { ok = false; } break; }
    }
    static_cast<void>(aiml::rt::file_close(in));
    if (aiml::rt::file_close(out) != 0) { ok = false; }
    return ok ? total : -1;
}

// ── AimlList layout (must match GenericList in list_impl.cpp) ────────────────
namespace {
struct AimlListRaw {
    int32_t size;
    int32_t capacity;
    void**  data;
};
}  // namespace

extern "C" int32_t aiml_io_list_dir_fill(const char* p, void* list_ptr) {
    if (p == nullptr || p[0] == '\0' || list_ptr == nullptr) { return -1; }
    AimlListRaw* const list = static_cast<AimlListRaw*>(list_ptr);
    int32_t count = 0;
    try {
        for (auto& entry : fs::directory_iterator(p)) {
            const char* const interned = intern_str(entry.path().lexically_normal().string());
            // Grow data array if needed
            if (list->size >= list->capacity) {
                const int32_t newCap = list->capacity > 0 ? list->capacity * 2 : 8;
                void** const newData = static_cast<void**>(aiml::rt::mem_resize(list->data, static_cast<size_t>(newCap) * sizeof(void*)));
                if (newData == nullptr) { return count; }
                list->data = newData;
                list->capacity = newCap;
            }
            list->data[list->size] = const_cast<char*>(interned); ++list->size;
            ++count;
        }
    } catch (...) { return count; }
    return count;
}

extern "C" int32_t aiml_io_can_read(const char* p) {
    return (p != nullptr && access(p, R_OK) == 0) ? 1 : 0;
}

extern "C" int32_t aiml_io_can_write(const char* p) {
    return (p != nullptr && access(p, W_OK) == 0) ? 1 : 0;
}

extern "C" int32_t aiml_io_can_exec(const char* p) {
    return (p != nullptr && access(p, X_OK) == 0) ? 1 : 0;
}
