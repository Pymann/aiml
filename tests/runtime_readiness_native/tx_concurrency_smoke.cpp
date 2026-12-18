// Concurrency gate for the AIML transaction gateway (spec/31 §5.1.3).
//
// A commit blocked in fsync on one domain must NOT block an operation on a
// different domain. fsync is wrapped: thread A's commit stalls inside fsync
// until thread B has completed a read on a second domain. While the registry
// mutex is held across the fsync-blocking commit (the old single-mutex
// design), thread B is stuck on that mutex, never signals, and thread A's
// fsync times out — the test reports failure. With per-domain locking the
// registry mutex is released before the commit, thread B runs immediately,
// and thread A proceeds without timing out.
#include "src/sys/db_tx_runtime.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>

extern "C" char* aiml_str_dup(const char* value) { return ::strdup(value); }

namespace {
std::mutex gate_mutex;
std::condition_variable gate_cv;
std::atomic<bool> arm_fsync{false};   // block only the next fsync, once armed
std::atomic<bool> in_fsync{false};    // thread A has entered the stalled fsync
bool reader_done = false;             // thread B finished its cross-domain read
bool fsync_timed_out = false;         // thread A gave up waiting -> would be a deadlock
}  // namespace

extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fsync(int fd) {
    bool expected = true;
    if (arm_fsync.compare_exchange_strong(expected, false)) {
        in_fsync.store(true);
        std::unique_lock<std::mutex> lock(gate_mutex);
        // A correct (per-domain-locked) runtime lets the reader finish well
        // within this window; only a global-lock deadlock reaches the deadline.
        if (!gate_cv.wait_for(lock, std::chrono::seconds(3), [] { return reader_done; })) {
            fsync_timed_out = true;
        }
    }
    return __real_fsync(fd);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::filesystem::path base = argv[1];
    const auto dir_a = base / "domain_a";
    const auto dir_b = base / "domain_b";
    std::filesystem::create_directories(dir_a);
    std::filesystem::create_directories(dir_b);

    const int64_t domain_a = aiml_db_tx_open(dir_a.string().c_str());
    const int64_t domain_b = aiml_db_tx_open(dir_b.string().c_str());
    assert(domain_a > 0 && domain_b > 0);

    // Seed domain B so the reader has something committed to find.
    const int64_t seed = aiml_db_tx_begin(domain_b);
    assert(aiml_db_tx_set(seed, "world", "tick", "7") == 0);
    assert(aiml_db_tx_commit(seed) == 0);

    const int64_t writer = aiml_db_tx_begin(domain_a);
    assert(aiml_db_tx_set(writer, "world", "tick", "8") == 0);

    std::thread reader([&] {
        // Wait until the writer is parked inside its commit fsync, then read B.
        while (!in_fsync.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        char* const value = aiml_db_tx_get(seed > 0 ? aiml_db_tx_begin(domain_b) : 0, "world", "tick");
        const bool ok = value != nullptr && std::strcmp(value, "7") == 0;
        std::free(value);
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            reader_done = ok;
        }
        gate_cv.notify_all();
    });

    arm_fsync.store(true);
    const int32_t committed = aiml_db_tx_commit(writer);
    reader.join();

    assert(committed == 0);
    assert(!fsync_timed_out
           && "commit on one domain blocked a read on another — registry mutex held across fsync");
    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        assert(reader_done && "cross-domain read did not complete");
    }

    // Safety: closing a domain concurrently with in-flight begins must not crash
    // or double-free (ASan/UBSan). Tokens of a closed domain become invalid.
    for (int i = 0; i < 200; i++) {
        const int64_t s = aiml_db_tx_begin(domain_a);
        if (s > 0) { aiml_db_tx_set(s, "world", "n", "1"); }
    }
    std::thread closer([&] { aiml_db_tx_close(domain_a); });
    std::thread user([&] {
        for (int i = 0; i < 200; i++) {
            const int64_t s = aiml_db_tx_begin(domain_a);
            if (s > 0) { aiml_db_tx_commit(s); }
        }
    });
    closer.join();
    user.join();

    assert(aiml_db_tx_close(domain_b) == 0);
    std::cout << "PASS tx concurrency: cross-domain commit/read, safe concurrent close\n";
}
