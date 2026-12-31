// venv_lock.cpp — see venv_lock.h (spec/68 §17).
#include "venv_lock.h"

#include "../sys/rt_libc.h"  // C library access goes through aiml::rt

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace aiml {
namespace venv {
namespace {

constexpr int64_t kWaitSeconds = 900;      // F68-203
constexpr useconds_t kPollMicros = 200000;

// The shared lock of this process, and the venv it is for.
int gUseFd = -1;
fs::path gUseRoot;
bool gChanging = false;
int gChangeFd = -1;
int gAloneFd = -1;

fs::path lockFile(const fs::path& root, const char* name) { return root / ".lock" / name; }

// -1 when the file can be neither opened nor made (a venv of somebody else, a read-only layer).
int openLock(const fs::path& file) {
    int fd = open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        static_cast<void>(mkdir(file.parent_path().c_str(), 0755));
        fd = open(file.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
    }
    return fd;
}

int lockRetry(int fd, int how) {
    int rc = -1;
    do { rc = flock(fd, how); } while (rc != 0 && errno == EINTR);
    return rc;
}

void drop(int& fd) {
    if (fd >= 0) { static_cast<void>(close(fd)); }
    fd = -1;
}

std::string slurp(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<pid_t> ancestors() {
    std::vector<pid_t> out;
    pid_t pid = getppid();
    while (pid > 1 && std::find(out.begin(), out.end(), pid) == out.end()) {
        out.push_back(pid);
        // "<pid> (<name, may hold anything>) <state> <ppid> …"
        const std::string stat = slurp("/proc/" + std::to_string(pid) + "/stat");
        const size_t close = stat.rfind(')');
        pid_t up = 0;
        if (close != std::string::npos) {
            std::istringstream rest(stat.substr(close + 1));
            std::string state;
            rest >> state >> up;
        }
        pid = up;
    }
    return out;
}

// Who holds the lock on the open file `fd` (/proc/locks: `1: FLOCK ADVISORY READ 4711 08:02:99 0 EOF`;
// a line with `->` is one who waits).  Compared by inode: some file systems report another device
// there than stat does.
std::vector<pid_t> holders(int fd) {
    std::vector<pid_t> out;
    struct stat st{};
    if (fstat(fd, &st) != 0) { return out; }
    std::istringstream lines(slurp("/proc/locks"));
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream in(line);
        std::string nr;
        std::string type;
        std::string advisory;
        std::string mode;
        std::string where;
        pid_t pid = 0;
        in >> nr >> type >> advisory >> mode >> pid >> where;
        const size_t colon = where.rfind(':');
        if (type != "FLOCK" || colon == std::string::npos) { continue; }
        if (where.substr(colon + 1) == std::to_string(st.st_ino)) { out.push_back(pid); }
    }
    return out;
}

bool heldByAncestor(int fd) {
    const std::vector<pid_t> up = ancestors();
    const std::vector<pid_t> have = holders(fd);
    return std::any_of(have.begin(), have.end(),
                       [&](pid_t p) { return std::find(up.begin(), up.end(), p) != up.end(); });
}

std::string commandLine(pid_t pid) {
    std::string cmd = slurp("/proc/" + std::to_string(pid) + "/cmdline");
    std::replace(cmd.begin(), cmd.end(), '\0', ' ');
    constexpr size_t kMax = 240;
    if (cmd.size() > kMax) { cmd = cmd.substr(0, kMax) + "…"; }
    return cmd;
}

std::string named(const std::vector<pid_t>& pids) {
    std::string out;
    for (const pid_t p : pids) { out += "\n  " + std::to_string(p) + "  " + commandLine(p); }
    return out;
}

int64_t waitSeconds() {
    const char* const raw = std::getenv("AIML_VENV_WAIT");
    int64_t ret_val = kWaitSeconds;
    if (raw != nullptr && *raw != 0) {
        char* end = nullptr;
        const int64_t v = aiml::rt::text_to_long_long(raw, &end, 10);
        if (end != nullptr && *end == '\0' && v >= 0) { ret_val = v; }
    }
    return ret_val;
}

int64_t now() {
    struct timespec ts{};
    static_cast<void>(clock_gettime(CLOCK_MONOTONIC, &ts));
    return static_cast<int64_t>(ts.tv_sec);
}

}  // namespace

bool useVenv(const fs::path& root) {
    if (gUseFd >= 0 || root.empty()) { return false; }
    int gate = openLock(lockFile(root, "change"));
    int use = openLock(lockFile(root, "use"));
    bool waited = false;
    bool have = false;
    if (gate >= 0 && use >= 0) {
        if (lockRetry(gate, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
            // F68-202: what the change itself starts passes, and so does what an aiml that is
            // still running starts — the change waits for that one, so it must be able to end.
            if (heldByAncestor(gate)) {
                drop(gate);
                drop(use);
                return false;
            }
            have = heldByAncestor(use) && lockRetry(use, LOCK_SH | LOCK_NB) == 0;
            if (!have) {
                std::string who = slurp(lockFile(root, "change"));
                std::cerr << "aiml: the venv " << root.string() << " is being changed"
                          << (who.empty() ? std::string() : " by " + who)
                          << " — it cannot be used until that is done; waiting (spec/68 F68-200)" << std::endl;
                waited = lockRetry(gate, LOCK_SH) == 0;
                if (waited) { std::cerr << "aiml: the venv is ready again, going on" << std::endl; }
            }
        }
        if (!have) { have = lockRetry(use, LOCK_SH) == 0; }
    }
    drop(gate);
    if (have) {
        gUseFd = use;
        gUseRoot = root;
    } else {
        drop(use);
    }
    return waited;
}

VenvChange::VenvChange(const fs::path& root, const std::string& what) : m_root(root) {
    if (gChanging) { return; }
    int gate = openLock(lockFile(root, "change"));
    int use = openLock(lockFile(root, "use"));
    if (gate < 0 || use < 0) {
        m_why = "cannot open the lock " + lockFile(root, "change").string() + ": " + std::strerror(errno);
        drop(gate);
        drop(use);
        return;
    }
    if (heldByAncestor(gate) && lockRetry(gate, LOCK_SH | LOCK_NB) != 0) {   // part of a change already
        drop(gate);
        drop(use);
        return;
    }
    std::error_code ec;
    // Its own use would be in its way.
    if (gUseFd >= 0 && fs::equivalent(gUseRoot, root, ec)) { drop(gUseFd); }

    const int64_t limit = waitSeconds();
    const int64_t until = now() + limit;
    bool told = false;
    bool gateMine = false;
    bool done = false;
    while (!done) {
        const int fd = gateMine ? use : gate;
        const bool got = lockRetry(fd, LOCK_EX | LOCK_NB) == 0;
        if (!got && errno != EWOULDBLOCK) {
            m_why = std::string("cannot lock the venv: ") + std::strerror(errno);
            done = true;
        } else if (got && !gateMine) {
            gateMine = true;
            told = false;
            std::ofstream(lockFile(root, "change"), std::ios::trunc)
                << "`" << what << "` (process " << getpid() << ")";
        } else if (got) {
            done = true;
        } else {
            const std::vector<pid_t> who = holders(fd);
            const std::vector<pid_t> up = ancestors();
            // F68-202: an aiml that runs this command cannot end before it.
            const bool onlyMine = gateMine && !who.empty() && std::all_of(who.begin(), who.end(), [&](pid_t p) {
                return std::find(up.begin(), up.end(), p) != up.end();
            });
            if (onlyMine) {
                done = true;
            } else if (now() >= until) {
                m_why = "the venv " + root.string() + (gateMine ? " is in use" : " is being changed by somebody else") +
                        " — nothing changed (waited " + std::to_string(limit) + " s, $AIML_VENV_WAIT; F68-203):" +
                        named(who);
                done = true;
            } else {
                if (!told) {
                    std::cerr << "aiml venv: waiting for those who " << (gateMine ? "use" : "change") << " "
                              << root.string() << ":" << named(who) << std::endl;
                    told = true;
                }
                static_cast<void>(usleep(kPollMicros));
            }
        }
    }
    if (!m_why.empty()) {
        if (gateMine) { std::ofstream(lockFile(root, "change"), std::ios::trunc).flush(); }
        drop(use);
        drop(gate);
        static_cast<void>(useVenv(root));
        return;
    }
    gChangeFd = gate;
    gAloneFd = use;
    gChanging = true;
    m_outer = true;
}

VenvChange::~VenvChange() {
    if (!m_outer) { return; }
    std::ofstream(lockFile(m_root, "change"), std::ios::trunc).flush();
    drop(gAloneFd);
    drop(gChangeFd);
    gChanging = false;
}

}  // namespace venv
}  // namespace aiml
