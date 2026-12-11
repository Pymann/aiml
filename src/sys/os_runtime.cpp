// Working directory, environment and file helpers (spec/23 §5.8).

#include "os_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mutex>
#include <set>
#include <string>
#include <vector>

extern "C" int32_t aiml_sys_chdir(const char* dir) {
    int32_t rc = -1;
    if (dir != nullptr && *dir != 0) {
        if (chdir(dir) == 0) { rc = 0; }
    }
    return rc;
}

extern "C" int32_t aiml_sys_setenv(const char* name, const char* value) {
    if (name == nullptr || *name == 0 || aiml::rt::str_find_char(name, '=') != nullptr) { return -1; }
    return setenv(name, value != nullptr ? value : "", 1) == 0 ? 0 : -1;
}

extern "C" int32_t aiml_sys_unsetenv(const char* name) {
    if (name == nullptr || *name == 0 || aiml::rt::str_find_char(name, '=') != nullptr) { return -1; }
    return unsetenv(name) == 0 ? 0 : -1;
}

extern "C" int32_t aiml_sys_isatty(int32_t fd) {
    return fd >= 0 && isatty(fd) != 0 ? 1 : 0;
}

extern "C" char* aiml_io_realpath(const char* p) {
    char buf[PATH_MAX]{};
    bool resolved = false;
    if (p != nullptr && *p != 0) { resolved = realpath(p, buf) != nullptr; }
    return aiml_str_dup(resolved ? buf : "");
}

extern "C" char* aiml_io_mkdtemp(const char* prefix) {
    std::string tmpl = std::string(prefix != nullptr && *prefix != 0 ? prefix : "/tmp/aiml-") + "XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (mkdtemp(buf.data()) == nullptr) { return aiml_str_dup(""); }
    return aiml_str_dup(buf.data());
}

extern "C" int32_t aiml_io_copy(const char* src, const char* dst) {
    if (src == nullptr || dst == nullptr || *src == 0 || *dst == 0) { return -1; }
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISREG(st.st_mode)) { return -1; }
    const int32_t in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) { return -1; }
    std::string part = std::string(dst) + ".part";
    const int32_t out = open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, st.st_mode & 0xFFF);
    if (out < 0) { static_cast<void>(close(in)); return -1; }
    std::vector<char> buf(1U << 20);
    bool ok = true;
    for (;;) {
        const ssize_t got = read(in, buf.data(), buf.size());
        if (got == 0) { break; }
        if (got < 0) { ok = false; break; }
        for (ssize_t off = 0; off < got;) {
            const ssize_t put = write(out, &buf.data()[off], static_cast<size_t>((got - off)));
            if (put <= 0) { ok = false; break; }
            off += put;
        }
        if (!ok) { break; }
    }
    static_cast<void>(close(in));
    if (fchmod(out, st.st_mode & 0xFFF) != 0) { ok = false; }   // the umask must not narrow it
    if (close(out) != 0) { ok = false; }
    if (ok) {
        if (aiml::rt::file_rename(part.c_str(), dst) == 0) { return 0; }
    }
    static_cast<void>(unlink(part.c_str()));
    return -1;
}

// A lock id is the descriptor holding the flock; only ids handed out here can be unlocked
// (an arbitrary number must not close somebody else's descriptor).
namespace {
static std::mutex g_lock_mtx;
static std::set<int> g_locks;
}  // namespace

extern "C" int32_t aiml_io_lock(const char* p) {
    if (p == nullptr || *p == 0) { return -1; }
    const int32_t fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (fd < 0) { return -1; }
    int32_t rc{};
    do { rc = flock(fd, LOCK_EX); } while (rc != 0 && aiml::rt::last_error() == EINTR);
    if (rc != 0) { static_cast<void>(close(fd)); return -1; }
    std::lock_guard<std::mutex> guard(g_lock_mtx);
    g_locks.insert(fd);
    return fd;
}

extern "C" int32_t aiml_io_unlock(int32_t id) {
    {
        std::lock_guard<std::mutex> guard(g_lock_mtx);
        if (g_locks.erase(id) == 0) { return -1; }
    }
    static_cast<void>(flock(id, LOCK_UN));   // close() below releases the lock as well
    return close(id) == 0 ? 0 : -1;
}
