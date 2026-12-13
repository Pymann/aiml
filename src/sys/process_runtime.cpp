// spec/23 §5: sys.exe / process — spawn options, capture, timeout, detach (durable monitor),
// sys.process_attach. process is a Class-4 resource (spec/61): aiml_process_release at drop.
#include <array>
#include "string_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "process_runtime.h"
#include "pipeline_runtime.h"
#include "../../logger.h"
#include <spawn.h>
#include <unistd.h>
#include <linux/close_range.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <atomic>
#include <algorithm>
#include <cstdlib>
#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

extern char** environ;

namespace {
struct AimlList { int32_t size; int32_t capacity; void* data; };
struct AimlMapRaw { int32_t size; int32_t capacity; uint8_t* occ; void* keys; void* vals; };
}  // namespace

namespace {

constexpr int64_t kTermGraceMs = 2000;

struct ProcessHandle {
    pid_t pid = -1;          // job pid (detach: the job, not the monitor)
    pid_t child = -1;        // our direct child to reap (job, or the monitor); -1 when attached
    bool detached = false;
    bool attached = false;
    bool finished = false;
    int32_t returncode = -1;
    std::array<int32_t, 2> fds = {-1, -1};   // capture pipes (stdout, stderr), read ends
    std::array<std::string, 2> bufs;     // captured, not yet consumed
    std::array<char*, 2> cached = {nullptr, nullptr};   // rc strings handed out by stdout_buffer/stderr_buffer
    int32_t pidfd = -1;          // readable once `child` ends (sys.wait_any); -1 = not opened / unsupported
    int64_t deadline = -1;   // monotonic ms, parent-enforced timeout (non-detached)
    int64_t term_sent = -1;
    bool timed_out = false;
    std::string status_file; // detach/attach
};

std::mutex g_orphan_mtx;
std::vector<pid_t> g_orphans;   // released handles whose child was not reaped yet

int64_t mono_ms() {
    struct timespec ts;
    static_cast<void>(clock_gettime(CLOCK_MONOTONIC, &ts));
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void reap_orphans() {
    std::lock_guard<std::mutex> lock(g_orphan_mtx);
    for (size_t i = 0; i < g_orphans.size();) {
        int32_t st{};
        const pid_t r = waitpid(g_orphans[i], &st, WNOHANG);
        if (r == g_orphans[i] || (r < 0 && aiml::rt::last_error() == ECHILD)) { g_orphans.erase(g_orphans.begin() + i); }
        else { ++i; }
    }
}

int32_t decode_status(int32_t st) {
    int32_t ret_val{};
    if (WIFEXITED(st)) {
        ret_val = WEXITSTATUS(st);
    } else {
        if (WIFSIGNALED(st)) {
            ret_val = 128 + WTERMSIG(st);
        } else {
            ret_val = -1;
        }
    }
    return ret_val;
}

std::vector<std::string> list_strings(void* listPtr) {
    std::vector<std::string> out;
    std::vector<std::string> ret_val{};
    if (listPtr == nullptr) {
        ret_val = std::move(out);
    } else {
        auto* const l = static_cast<AimlList*>(listPtr);
        char** const data = static_cast<char**>(l->data);
        for (int32_t i = 0; i < l->size; ++i) { out.emplace_back(data != nullptr && data[i] != nullptr ? data[i] : ""); }
        ret_val = std::move(out);
    }
    return ret_val;
}

std::vector<std::string> env_strings(void* mapPtr, bool& has_env) {
    std::vector<std::string> out;
    has_env = mapPtr != nullptr;
    std::vector<std::string> ret_val{};
    if (mapPtr == nullptr) {
        ret_val = std::move(out);
    } else {
        auto* const m = static_cast<AimlMapRaw*>(mapPtr);
        char** const keys = static_cast<char**>(m->keys);
        char** const vals = static_cast<char**>(m->vals);
        for (int32_t i = 0; i < m->size; ++i) {
            if (keys != nullptr && keys[i] != nullptr) { out.push_back(std::string(keys[i]) + "=" + (vals != nullptr && vals[i] != nullptr ? vals[i] : "")); }
        }
        ret_val = std::move(out);
    }
    return ret_val;
}

std::string absolute(const std::string& p) {
    std::string ret_val{};
    if (p.empty() || p[0] == '/') {
        ret_val = p;
    } else {
        std::array<char, 4096> cwd{};
        if (getcwd(cwd.data(), sizeof(cwd)) == nullptr) {
            ret_val = p;
        } else {
            ret_val = std::string(cwd.data()) + "/" + p;
        }
    }
    return ret_val;
}

// PATH lookup done before fork (execv in the monitor's child stays async-signal-safe).
std::string resolve_program(const std::string& prog, const std::vector<std::string>& envv, bool has_env) {
    if (prog.find('/') != std::string::npos) { return prog; }
    std::string path;
    if (has_env) {
        for (auto& e : envv) { if (e.rfind("PATH=", 0) == 0) { path = e.substr(5); } }
    }
    if (path.empty()) { const char* const p = getenv("PATH"); path = p != nullptr ? p : "/usr/bin:/bin"; }
    size_t start = 0;
    while (start <= path.size()) {
        const size_t end = path.find(':', start);
        std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        std::string cand = (dir.empty() ? "." : dir) + "/" + prog;
        if (access(cand.c_str(), X_OK) == 0) { return cand; }
        if (end == std::string::npos) { break; }
        start = end + 1;
    }
    return "";
}

std::vector<char*> cvec(std::vector<std::string>& v) {
    std::vector<char*> out;
    for (auto& s : v) { out.push_back(const_cast<char*>(s.c_str())); }
    out.push_back(nullptr);
    return out;
}

void default_signals_in_child() {   // async-signal-safe
    struct sigaction sa;
    aiml::rt::mem_fill(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    for (int32_t s = 1; s < NSIG; ++s) { if (s != SIGKILL && s != SIGSTOP) { static_cast<void>(sigaction(s, &sa, nullptr)); } }
    sigset_t none;
    static_cast<void>(sigemptyset(&none));
    static_cast<void>(sigprocmask(SIG_SETMASK, &none, nullptr));
}

void write_int(int32_t fd, intptr_t v) {   // async-signal-safe decimal + "\n"
    std::array<char, 24> buf{}; int32_t n = 0; const bool neg = v < 0; uintptr_t u = neg ? -v : v;
    std::array<char, 24> tmp{}; int32_t t = 0;
    do { tmp[t] = static_cast<char>(('0' + u % 10)); ++t; u /= 10; } while (u != 0);
    if (neg) { buf[n] = '-'; ++n; }
    while (t != 0) { --t; buf[n] = tmp[t]; ++n; }
    buf[n] = '\n'; ++n;
    const ssize_t w = write(fd, buf.data(), n); (void)w;
}

// Read whatever is available on the open capture pipes (block up to wait_ms on the first poll).
void drain(ProcessHandle* h, int32_t wait_ms) {
    for (;;) {
        std::array<struct pollfd, 2> pf; int32_t idx[2]{}; int32_t n = 0;
        for (int32_t i = 0; i < 2; ++i) { if (h->fds[i] >= 0) { pf[n].fd = h->fds[i]; pf[n].events = POLLIN; pf[n].revents = 0; idx[n] = i; ++n; } }
        if (n == 0) { return; }
        const int32_t r = poll(pf.data(), n, wait_ms);
        if (r <= 0) { return; }
        wait_ms = 0;
        for (int32_t k = 0; k < n; ++k) {
            if (!((pf[k].revents & (POLLIN | POLLHUP | POLLERR)) != 0)) { continue; }
            std::array<char, 8192> buf{};
            const ssize_t got = read(pf[k].fd, buf.data(), sizeof(buf));
            if (got > 0) { h->bufs[idx[k]].append(buf.data(), static_cast<size_t>(got)); }
            else if (got == 0 || aiml::rt::last_error() != EINTR) { static_cast<void>(close(h->fds[idx[k]])); h->fds[idx[k]] = -1; } else {
                // No other case.
            }
        }
    }
}

bool attached_status(ProcessHandle* h) {   // status file present → finished
    bool ret_val = false;
    if (!h->status_file.empty()) {
        FILE* const f = aiml::rt::file_open(h->status_file.c_str(), "re");
        if (f != nullptr) {
            int32_t code = -1;
            if (aiml::rt::file_scan(f, "%d", &code) != 1) { code = -1; }
            static_cast<void>(aiml::rt::file_close(f));
            h->returncode = code;
            h->finished = true;
            ret_val = true;
        }
    }
    return ret_val;
}

bool pid_alive(pid_t pid) {
    bool alive = false;
    if (pid > 0) { alive = kill(pid, 0) == 0 || aiml::rt::last_error() == EPERM; }
    return alive;
}

void enforce_timeout(ProcessHandle* h) {
    if (!(h->deadline < 0) && !h->finished) {
        const int64_t now = mono_ms();
        if (!(now < h->deadline)) {
            if (h->term_sent < 0) { static_cast<void>(kill(h->pid, SIGTERM)); h->term_sent = now; h->timed_out = true; }
            else if (now - h->term_sent >= kTermGraceMs) { static_cast<void>(kill(h->pid, SIGKILL)); } else {
                // No other case.
            }
        }
    }
}

// One non-blocking status step; true while running.
bool step(ProcessHandle* h) {
    if (h->finished) { return false; }
    if (h->attached) {
        if (attached_status(h)) { return false; }
        if (pid_alive(h->pid)) { return true; }
        // the monitor writes the status right after the job ends — give it a moment
        for (int32_t i = 0; i < 50; ++i) {
            if (attached_status(h)) { return false; }
            static_cast<void>(usleep(10000));
        }
        h->finished = true; h->returncode = -1;
        return false;
    }
    enforce_timeout(h);
    int32_t st{};
    const pid_t r = waitpid(h->child, &st, WNOHANG);
    if (r == h->child) {
        h->finished = true;
        h->returncode = h->timed_out ? 124 : decode_status(st);
        aiml_step_forget_child(static_cast<int64_t>(h->child));   // F62-40: its pid may be reused now
        h->child = -1;
        return false;
    }
    if (r < 0 && aiml::rt::last_error() == ECHILD) { h->finished = true; h->child = -1; return false; }
    return true;
}

ProcessHandle* spawn_detached(std::vector<std::string>& argv, const std::string& cwd,
                              std::vector<std::string>& envv, bool has_env, int32_t timeout,
                              const std::string& out_path, const std::string& err_path,
                              const std::string& status_file) {
    std::string prog = resolve_program(argv[0], envv, has_env);
    if (prog.empty()) { return nullptr; }
    std::vector<char*> cargv = cvec(argv);
    std::vector<char*> cenv = has_env ? cvec(envv) : std::vector<char*>();
    char* const* const envp = has_env ? cenv.data() : environ;
    std::string out_abs = absolute(out_path);
    std::string err_abs = absolute(err_path);
    std::string st_abs = absolute(status_file);
    std::string st_tmp = st_abs.empty() ? "" : st_abs + ".tmp";
    std::array<int32_t, 2> report{};
    if (pipe2(report.data(), O_CLOEXEC) != 0) { return nullptr; }

    const pid_t monitor = fork();
    if (monitor < 0) { static_cast<void>(close(report[0])); static_cast<void>(close(report[1])); return nullptr; }
    if (monitor == 0) {
        // ── monitor: own session, keeps none of the parent's descriptors ──
        static_cast<void>(setsid());
        const int32_t keep = report[1];
        if (keep > 3) { static_cast<void>(close_range(3, keep - 1, 0)); }
        static_cast<void>(close_range(keep + 1, ~0U, 0));
        const int32_t devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { static_cast<void>(dup2(devnull, 0)); static_cast<void>(dup2(devnull, 1)); static_cast<void>(dup2(devnull, 2)); if (devnull > 2) { static_cast<void>(close(devnull)); } }
        const pid_t job = fork();
        if (job == 0) {
            static_cast<void>(setpgid(0, 0));
            default_signals_in_child();
            static_cast<void>(close(keep));
            const int32_t ofd = out_abs.empty() ? -1 : open(out_abs.c_str(), O_WRONLY | O_CREAT | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
            if (ofd >= 0) { if (dup2(ofd, 1) < 0) { _exit(127); } if (ofd > 2) { static_cast<void>(close(ofd)); } }
            if (!err_abs.empty()) {
                if (err_abs == out_abs) { if (dup2(1, 2) < 0) { _exit(127); } }
                else { const int32_t efd = open(err_abs.c_str(), O_WRONLY | O_CREAT | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)); if (efd >= 0) { if (dup2(efd, 2) < 0) { _exit(127); } if (efd > 2) { static_cast<void>(close(efd)); } } }
            }
            if (!cwd.empty()) {
                if (chdir(cwd.c_str()) != 0) { _exit(127); }
            }
            static_cast<void>(execve(prog.c_str(), cargv.data(), envp));
            _exit(127);
        }
        intptr_t reported = job > 0 ? static_cast<intptr_t>(job) : -1L;
        const ssize_t w = write(keep, &reported, sizeof(reported)); (void)w;
        static_cast<void>(close(keep));
        if (job < 0) { _exit(127); }
        static_cast<void>(setpgid(job, job));
        int32_t st = 0; bool timed_out = false;
        struct timespec start; static_cast<void>(clock_gettime(CLOCK_MONOTONIC, &start));
        const intptr_t t0 = start.tv_sec * 1000 + start.tv_nsec / 1000000;
        intptr_t term_at = -1;
        for (;;) {
            const pid_t r = waitpid(job, &st, timeout >= 0 ? WNOHANG : 0);
            if (r == job) { break; }
            if (r < 0 && aiml::rt::last_error() != EINTR) { st = 0; break; }
            if (timeout >= 0) {
                struct timespec now; static_cast<void>(clock_gettime(CLOCK_MONOTONIC, &now));
                const intptr_t ms = now.tv_sec * 1000 + now.tv_nsec / 1000000;
                if (term_at < 0 && ms - t0 >= timeout) { static_cast<void>(kill(-job, SIGTERM)); term_at = ms; timed_out = true; }
                else if (term_at >= 0 && ms - term_at >= kTermGraceMs) { static_cast<void>(kill(-job, SIGKILL)); } else {
                    // No other case.
                }
                struct timespec nap = {0, 10 * 1000 * 1000};
                static_cast<void>(nanosleep(&nap, nullptr));
            }
        }
        const int32_t code = timed_out ? 124 : (WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 255);
        if (!st_tmp.empty()) {
            const int32_t sfd = open(st_tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
            if (sfd >= 0) { write_int(sfd, code); static_cast<void>(fsync(sfd)); static_cast<void>(close(sfd)); static_cast<void>(aiml::rt::file_rename(st_tmp.c_str(), st_abs.c_str())); }
        }
        _exit(code & 0xff);
    }
    static_cast<void>(close(report[1]));
    intptr_t job_pid = -1;
    ssize_t got{};
    do { got = read(report[0], &job_pid, sizeof(job_pid)); } while (got < 0 && aiml::rt::last_error() == EINTR);
    static_cast<void>(close(report[0]));
    if (got != static_cast<ssize_t>(sizeof(job_pid)) || job_pid <= 0) {
        int32_t st{}; static_cast<void>(waitpid(monitor, &st, 0));   // reap the monitor; the spawn failed anyway
        return nullptr;
    }
    auto* const h = new ProcessHandle();
    h->pid = static_cast<pid_t>(job_pid);
    h->child = monitor;
    h->detached = true;
    h->status_file = st_abs;
    return h;
}

ProcessHandle* spawn_attached(std::vector<std::string>& argv, const std::string& cwd,
                              std::vector<std::string>& envv, bool has_env, int32_t timeout, bool capture,
                              const std::string& in_path, const std::string& out_path, const std::string& err_path) {
    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) { return nullptr; }
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) { static_cast<void>(posix_spawn_file_actions_destroy(&fa)); return nullptr; }
    int32_t setup = 0;   // the first failed file action or attribute; posix_spawnp then is not called
    sigset_t defaults; static_cast<void>(sigemptyset(&defaults));
    for (int32_t s = 1; s < NSIG; ++s) { if (s != SIGKILL && s != SIGSTOP) { static_cast<void>(sigaddset(&defaults, s)); } }
    sigset_t none; static_cast<void>(sigemptyset(&none));
    setup |= posix_spawnattr_setsigdefault(&attr, &defaults);
    setup |= posix_spawnattr_setsigmask(&attr, &none);
    setup |= posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);

    int32_t pipes[2][2] = {{-1, -1}, {-1, -1}};
    std::array<bool, 2> redirect = {!out_path.empty(), !err_path.empty()};
    for (int32_t i = 0; i < 2; ++i) {
        if (redirect[i] || !capture) { continue; }
        if (pipe2(pipes[i], O_CLOEXEC) != 0) { pipes[i][0] = -1; pipes[i][1] = -1; continue; }
        setup |= posix_spawn_file_actions_adddup2(&fa, pipes[i][1], i + 1);
    }
    // redirect paths are relative to the parent's cwd: open before the chdir
    // stdin: checked here, not only in the child — a posix_spawn that falls back to
    // fork+exec (e.g. under valgrind) cannot report a failed file action
    if (!in_path.empty()) {
        if (access(in_path.c_str(), R_OK) != 0) {
            static_cast<void>(posix_spawn_file_actions_destroy(&fa));
            static_cast<void>(posix_spawnattr_destroy(&attr));
            return nullptr;
        }
        setup |= posix_spawn_file_actions_addopen(&fa, 0, in_path.c_str(), O_RDONLY, 0);
    }
    if (redirect[0]) { setup |= posix_spawn_file_actions_addopen(&fa, 1, out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)); }
    if (redirect[1]) {
        if (redirect[0] && err_path == out_path) { setup |= posix_spawn_file_actions_adddup2(&fa, 1, 2); }
        else { setup |= posix_spawn_file_actions_addopen(&fa, 2, err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)); }
    }
    if (!cwd.empty()) { setup |= posix_spawn_file_actions_addchdir_np(&fa, cwd.c_str()); }
    setup |= posix_spawn_file_actions_addclosefrom_np(&fa, 3);

    std::vector<char*> cargv = cvec(argv);
    std::vector<char*> cenv = has_env ? cvec(envv) : std::vector<char*>();
    pid_t pid = -1;
    const int32_t rc = setup != 0 ? setup : posix_spawnp(&pid, cargv[0], &fa, &attr, cargv.data(), has_env ? cenv.data() : environ);
    static_cast<void>(posix_spawn_file_actions_destroy(&fa));
    static_cast<void>(posix_spawnattr_destroy(&attr));
    for (int32_t i = 0; i < 2; ++i) { if (pipes[i][1] >= 0) { static_cast<void>(close(pipes[i][1])); } }
    if (rc != 0) {
        for (int32_t i = 0; i < 2; ++i) { if (pipes[i][0] >= 0) { static_cast<void>(close(pipes[i][0])); } }
        return nullptr;
    }
    auto* const h = new ProcessHandle();
    h->pid = pid;
    h->child = pid;
    h->fds[0] = pipes[0][0];
    h->fds[1] = pipes[1][0];
    if (timeout >= 0) { h->deadline = mono_ms() + timeout; }
    return h;
}

}  // namespace


// spec/62 F62-27: sys.exe with an ExeOptions value.  The one difference to the option
// bag: a model has no "unset", so an empty `env` from it means inherit (spec/23's default).
extern "C" void* aiml_process_spawn_opts(void* argvList, const char* cwd, void* env, int32_t shell,
                                         int32_t timeout, int32_t capture, const char* stdin_path,
                                         const char* stdout_path, const char* stderr_path,
                                         int32_t detach, const char* status_file,
                                         int32_t env_empty_inherits) {
    if (env != nullptr && env_empty_inherits != 0 && static_cast<AimlMapRaw*>(env)->size == 0) { env = nullptr; }
    return aiml_process_spawn(argvList, cwd, env, shell, timeout, capture, stdin_path, stdout_path,
                              stderr_path, detach, status_file);
}

extern "C" void* aiml_process_spawn(void* argvList, const char* cwd, void* env, int32_t shell,
                                    int32_t timeout, int32_t capture, const char* stdin_path,
                                    const char* stdout_path, const char* stderr_path, int32_t detach,
                                    const char* status_file) {
    reap_orphans();
    std::vector<std::string> argv = list_strings(argvList);
    if (argv.empty()) { return nullptr; }
    if (shell != 0) {
        std::vector<std::string> sh = {"/bin/sh", "-c", argv[0]};
        sh.insert(sh.end(), argv.begin() + 1, argv.end());
        argv.swap(sh);
    }
    // spec/62 F62-29: with ExeOptions as a value these are runtime values, so what
    // spec/23 §5.4 rejects at compile time for literals is rejected here.
    if (capture != 0 && detach != 0) {
        LOG_ERROR("sys.exe: capture: true cannot be combined with detach: true (a detached process "
                  "outlives its pipes — redirect with stdout/stderr, spec/23 §5.4, spec/62 F62-29)");
        return nullptr;
    }
    if (status_file != nullptr && *status_file != 0 && detach == 0) {
        LOG_ERROR("sys.exe: status_file requires detach: true (spec/23 §5.4, spec/62 F62-29)");
        return nullptr;
    }
    bool has_env = false;
    std::vector<std::string> envv = env_strings(env, has_env);
    std::string cwd_s = cwd != nullptr ? cwd : "";
    std::string in_s = stdin_path != nullptr ? stdin_path : "";
    std::string out_s = stdout_path != nullptr ? stdout_path : "";
    std::string err_s = stderr_path != nullptr ? stderr_path : "";
    std::string st_s = status_file != nullptr ? status_file : "";
    ProcessHandle* const h = (detach != 0)
        ? spawn_detached(argv, cwd_s, envv, has_env, timeout, out_s, err_s, st_s)
        : spawn_attached(argv, cwd_s, envv, has_env, timeout, capture != 0, in_s, out_s, err_s);
    if (h == nullptr) LOG_DEBUG("[Runtime] sys.exe: spawn failed for " + argv[0]);
    // spec/62 F62-40: a pipeline step with a time limit kills what it started.
    else { aiml_step_note_child(static_cast<int64_t>(h->pid), h->child != h->pid ? static_cast<int64_t>(h->child) : 0); }
    return h;
}

// Legacy entry (pre spec/23 §5 option bag).
extern "C" void* sys_exe_runtime(void* argvList, const char* cwd, void*, bool, int32_t, bool) {
    return aiml_process_spawn(argvList, cwd, nullptr, 0, -1, 0, nullptr, nullptr, nullptr, 0, nullptr);
}

extern "C" void* aiml_process_attach(int64_t pid, const char* status_file) {
    auto* const h = new ProcessHandle();
    h->pid = static_cast<pid_t>(pid);
    h->attached = true;
    h->status_file = absolute(status_file != nullptr ? status_file : "");
    return h;
}

extern "C" bool aiml_process_running(void* handle) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    if (h == nullptr) { return false; }
    drain(h, 0);
    return step(h);
}

extern "C" int32_t process_wait(void* handle) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    if (h == nullptr) { return -1; }
    while (step(h)) {
        if (!h->attached && h->deadline < 0 && h->fds[0] < 0 && h->fds[1] < 0) {
            int32_t st{};   // nothing to drain or enforce: block in waitpid
            pid_t r{};
            do { r = waitpid(h->child, &st, 0); } while (r < 0 && aiml::rt::last_error() == EINTR);
            h->finished = true;
            h->returncode = r == h->child ? decode_status(st) : -1;
            aiml_step_forget_child(static_cast<int64_t>(h->child));   // F62-40
            h->child = -1;
            break;
        }
        if (h->fds[0] >= 0 || h->fds[1] >= 0) { drain(h, 20); }
        else { static_cast<void>(usleep(20000)); }
    }
    drain(h, 0);
    reap_orphans();
    return h->returncode;
}

extern "C" void process_kill(void* handle) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    if (h == nullptr || h->finished || h->pid <= 0) { return; }
    static_cast<void>(kill(h->detached || h->attached ? -h->pid : h->pid, SIGKILL));
}

// process.signal(sig): 0 sent, -1 not (finished, unknown process or signal).
extern "C" int32_t aiml_process_signal(void* handle, int32_t sig) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    if (h == nullptr || h->finished || h->pid <= 0 || sig <= 0 || sig >= NSIG) { return -1; }
    return kill(h->detached || h->attached ? -h->pid : h->pid, sig) == 0 ? 0 : -1;
}

extern "C" int64_t aiml_process_pid(void* handle) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    return h != nullptr ? static_cast<int64_t>(h->pid) : -1;
}

extern "C" int32_t aiml_process_returncode(void* handle) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    return h != nullptr && h->finished ? h->returncode : -1;
}

// Property read: an rc string owned by the handle (like a string field) — readers that keep
// it incref; the handle drops its reference on refresh and at release.
extern "C" char* aiml_process_buffer(void* handle, int32_t which) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    if (h == nullptr || which < 0 || which > 1) { return aiml_str_dup(""); }
    drain(h, 0);
    if (h->cached[which] != nullptr && h->bufs[which] == h->cached[which]) { return h->cached[which]; }
    if (h->cached[which] != nullptr) { aiml_str_decref(h->cached[which]); }
    h->cached[which] = aiml_str_dup(h->bufs[which].c_str());
    return h->cached[which];
}

extern "C" char* aiml_process_read_line(void* handle, int32_t which) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    if (h == nullptr || which < 0 || which > 1) { return aiml_str_dup(""); }
    for (;;) {
        std::string& b = h->bufs[which];
        const size_t nl = b.find('\n');
        if (nl != std::string::npos) {
            char* const line = aiml_str_dup(b.substr(0, nl).c_str());
            b.erase(0, nl + 1);
            return line;
        }
        if (h->fds[which] < 0) {
            char* const rest = aiml_str_dup(b.c_str());
            b.clear();
            return rest;
        }
        enforce_timeout(h);
        drain(h, 50);
    }
}

extern "C" bool aiml_process_eof(void* handle) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    if (h == nullptr) { return true; }
    drain(h, 0);
    if (step(h)) { return false; }
    drain(h, 0);
    return h->bufs[0].empty() && h->bufs[1].empty();
}

extern "C" void aiml_process_release(void* handle) {
    auto* const h = static_cast<ProcessHandle*>(handle);
    if (h == nullptr) { return; }
    for (int32_t i = 0; i < 2; ++i) {
        if (h->fds[i] >= 0) { static_cast<void>(close(h->fds[i])); }
        if (h->cached[i] != nullptr) { aiml_str_decref(h->cached[i]); }
    }
    if (h->pidfd >= 0) { static_cast<void>(close(h->pidfd)); }
    if (!h->finished && h->child > 0) {
        int32_t st{};
        if (waitpid(h->child, &st, WNOHANG) != h->child) {
            std::lock_guard<std::mutex> lock(g_orphan_mtx);
            g_orphans.push_back(h->child);
        }
    }
    delete h;
}

/* ── spec/23 §5.7: caught signals ──────────────────────────────────────────── */

namespace {

std::atomic<int> g_caught_signal{0};     // last caught, cleared by sys.caught_signal
std::atomic<unsigned> g_signal_count{0}; // every caught signal, for sys.wait_any

void record_signal(int sig) {            // async-signal-safe: two lock-free stores
    g_caught_signal.store(sig);
    g_signal_count.fetch_add(1);
}

int32_t signal_number(const std::string& name) {
    static const struct { const char* name; int32_t sig; } kKnown[] = {
        {"INT", SIGINT}, {"TERM", SIGTERM}, {"HUP", SIGHUP}, {"QUIT", SIGQUIT},
        {"USR1", SIGUSR1}, {"USR2", SIGUSR2}, {"PIPE", SIGPIPE}};
    for (const auto& k : kKnown) { if (name == k.name) { return k.sig; } }
    return 0;
}

}  // namespace

extern "C" int32_t aiml_sys_catch_signals(const char* names) {
    std::vector<int> sigs;
    std::string list = names != nullptr ? names : "";
    size_t start = 0;
    while (start <= list.size()) {
        const size_t comma = list.find(',', start);
        std::string one = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const size_t a = one.find_first_not_of(" \t");
        const size_t b = one.find_last_not_of(" \t");
        one = a == std::string::npos ? "" : one.substr(a, b - a + 1);
        if (one.rfind("SIG", 0) == 0) { one = one.substr(3); }
        if (!one.empty()) {
            const int32_t sig = signal_number(one);
            if (sig == 0) { return -1; }
            sigs.push_back(sig);
        }
        if (comma == std::string::npos) { break; }
        start = comma + 1;
    }
    struct sigaction sa;
    aiml::rt::mem_fill(&sa, 0, sizeof(sa));
    sa.sa_handler = &record_signal;
    sa.sa_flags = SA_RESTART;          // blocking reads go on; poll(2) still returns EINTR
    static_cast<void>(sigemptyset(&sa.sa_mask));
    for (int32_t sig : sigs) { static_cast<void>(sigaction(sig, &sa, nullptr)); }
    return 0;
}

extern "C" int32_t aiml_sys_caught_signal(void) {
    return g_caught_signal.exchange(0);
}

/* ── spec/23 §5.5: sys.wait_any ────────────────────────────────────────────── */

// The index of an ended process in a list<process> (lowest index), -1 on
// timeout, an empty list or a caught signal.  Capture pipes are drained and
// timeouts enforced while waiting; the wait itself is poll(2) on pidfds.
extern "C" int32_t aiml_sys_wait_any(void* listPtr, int32_t timeout_ms) {
    auto* const list = static_cast<AimlList*>(listPtr);
    if (list == nullptr || list->size <= 0) { return -1; }
    auto** const procs = static_cast<ProcessHandle**>(list->data);
    const uint32_t signals_before = g_signal_count.load();
    const int64_t deadline = timeout_ms < 0 ? -1 : mono_ms() + timeout_ms;
    std::vector<struct pollfd> fds;
    for (;;) {
        bool need_ticks = false;          // something no descriptor reports (timeouts, attached jobs)
        fds.clear();
        for (int32_t i = 0; i < list->size; ++i) {
            ProcessHandle* const h = procs[i];
            if (h == nullptr) { continue; }
            drain(h, 0);
            if (!step(h)) { reap_orphans(); return i; }
            if (h->attached || h->deadline >= 0) { need_ticks = true; }
            if (h->child > 0 && h->pidfd < 0) { h->pidfd = static_cast<int>(syscall(SYS_pidfd_open, h->child, 0)); }
            if (h->pidfd >= 0) { fds.push_back({h->pidfd, POLLIN, 0}); }
            else { need_ticks = true; }
            for (int32_t k = 0; k < 2; ++k) { if (h->fds[k] >= 0) { fds.push_back({h->fds[k], POLLIN, 0}); } }
        }
        if (g_signal_count.load() != signals_before) { return -1; }
        int32_t wait = -1;
        if (deadline >= 0) {
            const int64_t left = deadline - mono_ms();
            if (left <= 0) { return -1; }
            wait = static_cast<int>(std::min<int64_t>(left, 1U << 30));
        }
        if (need_ticks && (wait < 0 || wait > 20)) { wait = 20; }
        if (poll(fds.data(), static_cast<nfds_t>(fds.size()), wait) < 0 && aiml::rt::last_error() == EINTR
            && g_signal_count.load() != signals_before) { return -1; }
    }
}

// spec/23: absolute path of the running executable, "" when unknown; runtime-owned.
/* ── spec/23 §5.6: sys.require_tools ──────────────────────────────────────────
 * What the environment must bring along, in ONE answer.  Three forms:
 *   "git"            a program in PATH
 *   "gcc>=13"        a program with a minimum version (first number of the first line)
 *   "lib:yaml-cpp"   a library via pkg-config
 *
 * EVERYTHING missing is named (F23-40) — a check that stops at the first error
 * produces three runs instead of one.  ONE place for this question (F23-43):
 * `requires:` in aiml spec/62 and the cosmos agent call the same code.
 */
namespace {
static bool rt_tool_in_path(const std::string& name) {
    if (name.find('/') != std::string::npos) {
        return access(name.c_str(), X_OK) == 0;
    }
    const char* const pathEnv = getenv("PATH");
    if (pathEnv == nullptr) { return false; }
    std::string paths(pathEnv);
    size_t from = 0;
    while (from <= paths.size()) {
        const size_t cut = paths.find(':', from);
        std::string dir = paths.substr(from, cut == std::string::npos ? std::string::npos : cut - from);
        if (!dir.empty()) {
            std::string full = dir + "/" + name;
            if (access(full.c_str(), X_OK) == 0) { return true; }
        }
        if (cut == std::string::npos) { break; }
        from = cut + 1;
    }
    return false;
}

/* First number of the first output line of `<tool> --version`; -1 = none. */
static intptr_t rt_tool_version(const std::string& tool) {
    std::string cmd = tool + " --version 2>/dev/null";
    FILE* const pipe = popen(cmd.c_str(), "r");
    intptr_t ret_val{};
    bool ret_found = false;
    if (pipe == nullptr) {
        ret_val = -1;
    } else {
        std::array<char, 512> line = {0};
        char* const got = aiml::rt::file_get_text(line.data(), sizeof(line), pipe);
        static_cast<void>(pclose(pipe));
        if (got == nullptr) {
            ret_val = -1;
        } else {
            for (const char* p = line.data(); *p != 0; ++p) {
                if (*p >= '0' && *p <= '9') { ret_val = aiml::rt::text_to_long(p, nullptr, 10); ret_found = true; break; }
            }
            if (!ret_found) {
                ret_val = -1;
            }
        }
    }
    return ret_val;
}

/* One "tool>=N" entry (ge = position of ">="): a missing tool or a too old one is
   appended to missing. */
void rt_require_tool_version(const std::string& one, size_t ge, std::string& missing) {
    const std::string tool = one.substr(0, ge);
    const std::string want = one.substr(ge + 2);
    if (!rt_tool_in_path(tool)) {
        missing += " " + one;
    } else {
        const intptr_t have = rt_tool_version(tool);
        const intptr_t need = aiml::rt::text_to_long(want.c_str(), nullptr, 10);
        if (have < 0) {
            missing += " " + one + "(hat ?)";                  /* F23-42 */
        } else if (have < need) {
            missing += " " + one + "(hat " + std::to_string(have) + ")";
        } else {
            // No other case.
        }
    }
}
}  // namespace

extern "C" char* aiml_sys_require_tools(const char* spec) {
    std::string missing;
    if (spec == nullptr || *spec == 0) { return aiml_str_dup(""); }
    std::string all(spec);
    const bool havePkgConfig = rt_tool_in_path("pkg-config");
    size_t from = 0;
    while (from <= all.size()) {
        const size_t cut = all.find(',', from);
        std::string one = all.substr(from, cut == std::string::npos ? std::string::npos : cut - from);
        if (cut == std::string::npos) { from = all.size() + 1; } else { from = cut + 1; }
        /* trimmen */
        while (!one.empty() && (one.front() == ' ' || one.front() == '\t')) { one.erase(one.begin()); }
        while (!one.empty() && (one.back() == ' ' || one.back() == '\t' || one.back() == '\n')) { one.pop_back(); }
        const bool is_lib = one.rfind("lib:", 0) == 0;
        const size_t ge = is_lib ? std::string::npos : one.find(">=");
        if (one.empty()) {
            // An empty entry asks for nothing.
        } else if (is_lib && !havePkgConfig) {
            missing += " " + one + "(pkg-config missing)";   /* F23-41 */
        } else if (is_lib) {
            const std::string cmd = "pkg-config --exists " + one.substr(4) + " 2>/dev/null";
            if (system(cmd.c_str()) != 0) { missing += " " + one; }
        } else if (ge == std::string::npos) {
            if (!rt_tool_in_path(one)) { missing += " " + one; }
        } else {
            rt_require_tool_version(one, ge, missing);
        }
    }
    return aiml_str_dup(missing.c_str());
}

extern "C" const char* aiml_sys_exe_path(void) {
    static char path[4096] = {0};
    static bool done = false;
    if (!done) {
        done = true;
#if defined(__linux__)
        const ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
        path[n > 0 ? n : 0] = '\0';
#endif
    }
    return path;
}
