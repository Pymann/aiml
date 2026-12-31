#pragma once
#include <stdint.h>
#include "src/sys/rt_libc.h"  // C library access goes through aiml::rt
#include <iostream>
#include <string>
#include <atomic>
#include <mutex>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <vector>
#include <cstring>
#include <cstdlib>

enum class LogLevel : int32_t {
    VERBOSE,
    DEBUG,
    INFO,
    WARNING,
    ERROR
};

class Logger {
public:
    static Logger& instance() {
        static Logger instance;
        return instance;
    }

    void setLevel(LogLevel level) {
        level_ = level;
    }

    bool hasErrors() const {
        return errorCount_ > 0;
    }
    
    void clearErrors() {
        std::lock_guard<std::mutex> lock(mutex_);
        errorCount_ = 0;
    }

    int32_t errorCount() const { return errorCount_; }
    void setErrorCount(int32_t n) { errorCount_ = n; }

    // The errors this THREAD has logged.  "Did this compilation fail?" compares it before
    // and after: a compilation stays on one thread, and what other threads of the program
    // report meanwhile is not its error (spec/62 F62-99).
    int32_t threadErrorCount() const { return threadState().errors; }
    // Errors another process has already printed for this thread (spec/68 F68-196).
    void addErrors(int32_t n) { errorCount_ += n; threadState().errors += n; }

    // Suppress all output (errors still counted but not printed)
    void setSuppressed(bool s) { suppressed_ = s; }
    bool isSuppressed() const { return suppressed_; }

    // --check (spec/49): record findings in structured form instead of only printing them.
    // What is collected is the finished message text including the "file:line:col: " prefix plus
    // the place in the compiler that triggered it — the latter is today the
    // only stable identifier of a check (see spec/49, open point "codes").
    struct Diag { const char* sev; std::string text; std::string origin; };
    // Per thread, for the same reason as threadErrorCount.
    void setCollect(bool c) { threadState().collect = c; }
    bool isCollecting() const { return threadState().collect; }
    const std::vector<Diag>& diags() const & { return threadState().diags; }

    template<typename T>
    void log(LogLevel level, const T& msg, const char* file = nullptr, int32_t line = 0) {
        ThreadState& mine = threadState();
        if (level == LogLevel::ERROR) { mine.errors++; }
        if (mine.collect && (level == LogLevel::ERROR || level == LogLevel::WARNING)) {
            std::ostringstream os; os << msg;
            std::string org;
            if (file != nullptr) {
                const char* base = aiml::rt::str_find_last_char(file, '/');
                org = (base != nullptr ? &base[1] : file);
                org += ":" + std::to_string(line);
            }
            mine.diags.push_back({level == LogLevel::ERROR ? "error" : "warning", os.str(), org});
        }
        if (level < level_) { return; }
        if (suppressed_) {
            if (level == LogLevel::ERROR) { errorCount_++; }
            return;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        
        switch (level) {
            case LogLevel::VERBOSE:
                std::cout << "[VERBOSE] ";
                break;
            case LogLevel::DEBUG:
                std::cout << "[DEBUG] ";
                break;
            case LogLevel::INFO:
                std::cout << "[INFO]  ";
                break;
            case LogLevel::WARNING:
                std::cout << "[WARNING]  ";
                break;
            case LogLevel::ERROR:
                std::cerr << "[ERROR] ";
                break;
        }
        
        // The C++ __FILE__:__LINE__ is where the compiler RAISED the message, not a
        // location in the user's .aiml source. A compile error is an aiml-code issue,
        // so by default the human output names only the aiml location (the message text
        // already carries the "file.aiml:line:col: " prefix from Context::fmtLoc).
        // Compiler developers can bring the C++ origin back with AIML_DIAG_CPP=1; it is
        // also kept for the dev-only VERBOSE/DEBUG levels. Under --check the origin stays
        // in its own structured field (see Diag::origin) — there it is a machine-readable
        // check identifier, not presented as the source location.
        if (file != nullptr) {
            static const bool showCppOrigin = (std::getenv("AIML_DIAG_CPP") != nullptr);
            const bool devLevel = (level == LogLevel::VERBOSE || level == LogLevel::DEBUG);
            if (showCppOrigin || devLevel) {
                if (level == LogLevel::ERROR) {
                    std::cerr << "[" << file << ":" << line << "] ";
                } else {
                    std::cout << "[" << file << ":" << line << "] ";
                }
            }
        }
        
        if (level == LogLevel::ERROR) {
            errorCount_++;
            std::cerr << msg << std::endl;
        } else {
            std::cout << msg << std::endl;
        }
    }

private:
    Logger() : level_(LogLevel::INFO), errorCount_(0), suppressed_(false) {}
    struct ThreadState { int32_t errors = 0; bool collect = false; std::vector<Diag> diags; };
    static ThreadState& threadState() {
        static thread_local ThreadState state;
        return state;
    }
    LogLevel level_;
    std::atomic<int32_t> errorCount_;
    bool suppressed_;
    std::mutex mutex_;
};

// Macros for cleaner usage
#define LOG_VERBOSE(msg) Logger::instance().log(LogLevel::VERBOSE, msg, __FILE__, __LINE__)
#define LOG_DEBUG(msg) Logger::instance().log(LogLevel::DEBUG, msg, __FILE__, __LINE__)
#define LOG_INFO(msg) Logger::instance().log(LogLevel::INFO, msg, __FILE__, __LINE__)
#define LOG_WARNING(msg) Logger::instance().log(LogLevel::WARNING, msg, __FILE__, __LINE__)
#define LOG_ERROR(msg) Logger::instance().log(LogLevel::ERROR, msg, __FILE__, __LINE__)
