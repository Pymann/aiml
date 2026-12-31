// import_jobs.cpp — see import_jobs.h (spec/68 F68-196).
#include "import_jobs.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <exception>
#include <iostream>
#include <map>
#include <memory>

#include "../sys/rt_libc.h"  // C library access goes through aiml::rt

namespace aiml {
namespace {

struct FileCloser {
    void operator()(FILE* f) const { static_cast<void>(std::fclose(f)); }
};
// An unnamed file: gone with its last descriptor, whatever happens to the processes.
using TempFile = std::unique_ptr<FILE, FileCloser>;

struct Child {
    size_t index = 0;
    TempFile out;
    TempFile err;
    TempFile data;
};

std::string contents(FILE* f) {
    std::string text;
    char buf[65536];
    std::rewind(f);
    for (size_t n = std::fread(buf, 1, sizeof buf, f); n > 0; n = std::fread(buf, 1, sizeof buf, f)) {
        text.append(buf, n);
    }
    return text;
}

constexpr int32_t kThrew = 3;
constexpr int32_t kNoOutput = 4;

[[noreturn]] void runChild(const Child& c, const std::function<std::string(size_t)>& work) {
    int32_t rc = 0;
    if (dup2(fileno(c.out.get()), 1) < 0 || dup2(fileno(c.err.get()), 2) < 0) { _exit(kNoOutput); }
    try {
        const std::string data = work(c.index);
        if (std::fwrite(data.data(), 1, data.size(), c.data.get()) != data.size() ||
            std::fflush(c.data.get()) != 0) { rc = kNoOutput; }
    } catch (const std::exception& e) {
        std::cerr << e.what() << std::endl;
        rc = kThrew;
    }
    std::cout.flush();
    std::cerr.flush();
    static_cast<void>(std::fflush(nullptr));
    // No destructors and no atexit handlers: they belong to the parent.
    _exit(rc);
}

std::string howItEnded(int32_t status) {
    std::string ret_val;
    if (WIFSIGNALED(status)) {
        ret_val = "its process was ended by signal " + std::to_string(WTERMSIG(status));
    } else if (WEXITSTATUS(status) == kThrew) {
        ret_val = "its process stopped with the exception above";
    } else if (WEXITSTATUS(status) != 0) {
        ret_val = "its process could not write its result (exit " + std::to_string(WEXITSTATUS(status)) + ")";
    } else {
        // Ended properly.
    }
    return ret_val;
}

}  // namespace

int32_t jobsFromText(const std::string& text) {
    const bool number = !text.empty() && text.size() <= 5 &&
                        text.find_first_not_of("0123456789") == std::string::npos;
    const int32_t n = number ? std::stoi(text) : 0;
    return n > 0 ? n : -1;
}

std::vector<ForkResult> forkEach(const std::vector<size_t>& order, int32_t jobs,
                                 const std::function<std::string(size_t)>& work) {
    std::vector<ForkResult> results(order.size());
    std::map<pid_t, Child> running;
    // Waits for one of OUR children (there are no others in the compiler).
    auto reap = [&]() {
        int32_t status = 0;
        const pid_t pid = waitpid(-1, &status, 0);
        if (pid < 0) {
            if (aiml::rt::last_error() == EINTR) { return; }
            for (const auto& kv : running) { results[kv.second.index].failure = "its process was lost"; }
            running.clear();
            return;
        }
        const auto it = running.find(pid);
        if (it == running.end()) { return; }
        ForkResult& r = results[it->second.index];
        r.out = contents(it->second.out.get());
        r.err = contents(it->second.err.get());
        r.data = contents(it->second.data.get());
        r.failure = howItEnded(status);
        running.erase(it);
    };
    for (const size_t index : order) {
        while (!running.empty() && running.size() >= static_cast<size_t>(jobs)) { reap(); }
        Child c;
        c.index = index;
        c.out.reset(std::tmpfile());
        c.err.reset(std::tmpfile());
        c.data.reset(std::tmpfile());
        if (!c.out || !c.err || !c.data) {
            results[index].failure = "no temporary file for its output";
            continue;
        }
        // What is buffered now would otherwise be written by both processes.
        std::cout.flush();
        std::cerr.flush();
        static_cast<void>(std::fflush(nullptr));
        const pid_t pid = fork();
        if (pid == 0) { runChild(c, work); }
        if (pid < 0) {
            results[index].failure = "no process could be started for it";
            continue;
        }
        running.emplace(pid, std::move(c));
    }
    while (!running.empty()) { reap(); }
    return results;
}

}  // namespace aiml
