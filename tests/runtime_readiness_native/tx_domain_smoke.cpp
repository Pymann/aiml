#include "src/sys/db_tx_domain.h"

#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <filesystem>
#include <iostream>
#include <new>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace aiml::db_tx;

static int write_fault = 0;
static bool sync_fault = false;
static int fail_sync_call = 0;
static thread_local int allocation_budget = -1;
static bool forbid_alloc_after_sync = false;
extern "C" void* __real__Znwm(size_t);
extern "C" void* __wrap__Znwm(size_t bytes) {
    if (allocation_budget == 0) { throw std::bad_alloc(); }
    if (allocation_budget > 0) { --allocation_budget; }
    return __real__Znwm(bytes);
}
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" int __real_fsync(int);
extern "C" ssize_t __wrap_write(int fd, const void* src, size_t count) {
    if (write_fault == 1) {
        write_fault = 2;
        return __real_write(fd, src, count > 7 ? 7 : count);
    }
    if (write_fault == 2) { errno = EIO; return -1; }
    return __real_write(fd, src, count);
}
extern "C" int __wrap_fsync(int fd) {
    if (sync_fault || (fail_sync_call > 0 && --fail_sync_call == 0)) { errno = EIO; return -1; }
    const int result = __real_fsync(fd);
    if (result == 0 && forbid_alloc_after_sync) { allocation_budget = 0; }
    return result;
}

static const std::vector<uint8_t> ore{3, 0, 0, 0};
static const std::vector<uint8_t> sword{1, 0, 0, 0};
static constexpr const char* wal = ".aiondb_transactions.wal";

static void stage_reward(Session& session) {
    assert(session.set("inventory", "ore", ore) == Status::ok);
    assert(session.set("rewards", "sword", sword) == Status::ok);
}

static void check_reward(Domain& domain, bool committed) {
    std::vector<uint8_t> bytes{99};
    const auto expected = committed ? Status::ok : Status::missing;
    assert(domain.get("inventory", "ore", bytes) == expected);
    assert(bytes == (committed ? ore : std::vector<uint8_t>{}));
    assert(domain.get("rewards", "sword", bytes) == expected);
    assert(bytes == (committed ? sword : std::vector<uint8_t>{}));
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const fs::path base(argv[1]);
    const auto main_dir = base / "domain";
    fs::create_directories(main_dir);
    {
        auto domain = Domain::open(main_dir.string());
        assert(domain);
        assert(!Domain::open(main_dir.string()));
        auto first = domain->begin();
        assert(first);
        stage_reward(*first);
        std::vector<uint8_t> bytes;
        assert(first->get("inventory", "ore", bytes) == Status::ok && bytes == ore);
        check_reward(*domain, false);
        auto observer = domain->begin();
        assert(observer->get("rewards", "sword", bytes) == Status::missing);
        assert(first->commit() == Status::ok);
        assert(first->commit() == Status::closed);
        assert(observer->get("inventory", "ore", bytes) == Status::conflict);
        assert(observer->commit() == Status::conflict);
        check_reward(*domain, true);

        const auto initial_size = fs::file_size(main_dir / wal);
        auto rollback = domain->begin();
        assert(rollback->erase("inventory", "ore") == Status::ok);
        assert(rollback->get("inventory", "ore", bytes) == Status::missing);
        assert(rollback->set("rewards", "extra", {}) == Status::ok);
        assert(rollback->get("rewards", "extra", bytes) == Status::ok && bytes.empty());
        assert(rollback->rollback() == Status::ok);
        assert(rollback->set("inventory", "ore", {}) == Status::closed);
        check_reward(*domain, true);
        assert(domain->get("rewards", "extra", bytes) == Status::missing);
        auto read_only = domain->begin();
        assert(read_only->get("inventory", "ore", bytes) == Status::ok);
        assert(read_only->commit() == Status::ok);
        assert(fs::file_size(main_dir / wal) == initial_size);

        auto mixed = domain->begin();
        assert(mixed->set("", "bad", ore) == Status::invalid);
        assert(mixed->set("inventory", std::string("bad\0key", 7), ore) == Status::invalid);
        assert(mixed->set("inventory", "too_big", std::vector<uint8_t>(Journal::max_payload)) == Status::limit);
        assert(mixed->set("inventory", "ore", {}) == Status::ok);
        assert(mixed->erase("inventory", "ore") == Status::ok);
        assert(mixed->set("inventory", "ore", ore) == Status::ok);
        assert(mixed->set("rewards", "empty", {}) == Status::ok);
        assert(mixed->commit() == Status::ok);
        assert(domain->get("rewards", "empty", bytes) == Status::ok && bytes.empty());

        // Both workers have read the absence of the same reservation at the
        // same revision. Exactly one successful commit is possible.
        std::atomic<int> ready{0};
        std::array<Status, 2> outcomes{};
        std::array<std::thread, 2> workers;
        for (size_t i = 0; i < workers.size(); ++i) {
            workers[i] = std::thread([&, i]() {
                auto tx = domain->begin();
                std::vector<uint8_t> result;
                assert(tx->get("quest_reservations", "unique", result) == Status::missing);
                assert(tx->set("quest_reservations", "unique", {static_cast<uint8_t>(i)}) == Status::ok);
                ++ready;
                while (ready.load() != 2) { std::this_thread::yield(); }
                outcomes[i] = tx->commit();
            });
        }
        for (auto& worker : workers) { worker.join(); }
        assert((outcomes[0] == Status::ok && outcomes[1] == Status::conflict)
            || (outcomes[1] == Status::ok && outcomes[0] == Status::conflict));
        assert(domain->get("quest_reservations", "unique", bytes) == Status::ok);
        assert(bytes.size() == 1);
    }
    {
        auto domain = Domain::open(main_dir.string());
        assert(domain);
        check_reward(*domain, true);
        std::vector<uint8_t> bytes;
        assert(domain->get("rewards", "empty", bytes) == Status::ok && bytes.empty());
        assert(domain->get("quest_reservations", "unique", bytes) == Status::ok);
        auto remove = domain->begin();
        assert(remove->erase("rewards", "sword") == Status::ok);
        assert(remove->commit() == Status::ok);
    }
    {
        auto reopened = Domain::open(main_dir.string());
        std::vector<uint8_t> bytes;
        assert(reopened->get("rewards", "sword", bytes) == Status::missing);
        assert(reopened->get("inventory", "ore", bytes) == Status::ok && bytes == ore);
    }

    for (bool partial : {true, false}) {
        const auto dir = base / (partial ? "partial" : "sync");
        fs::create_directories(dir);
        {
            auto domain = Domain::open(dir.string());
            auto tx = domain->begin();
            stage_reward(*tx);
            auto another = domain->begin();
            write_fault = partial ? 1 : 0;
            sync_fault = !partial;
            assert(tx->commit() == Status::indeterminate);
            write_fault = 0;
            sync_fault = false;
            std::vector<uint8_t> bytes{99};
            assert(domain->get("inventory", "ore", bytes) == Status::unavailable && bytes.empty());
            assert(!domain->begin());
            assert(another->commit() == Status::unavailable);
        }
        auto reopened = Domain::open(dir.string());
        assert(reopened);
        check_reward(*reopened, !partial);
    }

    // Crash-like process exit without destructors after successful commit.
    const auto crash = base / "crash";
    fs::create_directories(crash);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        auto domain = Domain::open(crash.string());
        if (!domain) { _exit(1); }
        auto tx = domain->begin();
        stage_reward(*tx);
        _exit(tx->commit() == Status::ok ? 0 : 2);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    auto recovered = Domain::open(crash.string());
    assert(recovered);
    check_reward(*recovered, true);

    // A logical schema violation in a complete journal record must fail
    // opening the domain, never publish an otherwise valid prefix.
    const auto invalid = base / "invalid";
    fs::create_directories(invalid);
    {
        Journal journal;
        assert(journal.recover(invalid.string(), [](const Decision&) { return true; }));
        assert(journal.append({1, {{Mutation::set, "inventory", "ore", ore}}}) == AppendResult::committed);
        assert(journal.append({2, {{Mutation::set, "inventory", "", ore}}}) == AppendResult::committed);
    }
    assert(!Domain::open(invalid.string()));

    // A one-key commit must not clone the full corpus or allocate after fsync.
    const auto large = base / "large";
    fs::create_directories(large);
    auto large_domain = Domain::open(large.string());
    auto populate = large_domain->begin();
    for (int i = 0; i < 4096; ++i) {
        assert(populate->set("npc", std::to_string(i), {42}) == Status::ok);
    }
    assert(populate->commit() == Status::ok);
    auto sparse = large_domain->begin();
    assert(sparse->set("npc", "103", {7}) == Status::ok);
    assert(sparse->erase("npc", "102") == Status::ok);
    assert(sparse->set("npc", "new", {1}) == Status::ok);
    allocation_budget = 128;
    forbid_alloc_after_sync = true;
    const auto sparse_result = sparse->commit();
    forbid_alloc_after_sync = false;
    allocation_budget = -1;
    assert(sparse_result == Status::ok);
    std::vector<uint8_t> sparse_value;
    assert(large_domain->get("npc", "103", sparse_value) == Status::ok && sparse_value[0] == 7);
    assert(large_domain->get("npc", "102", sparse_value) == Status::missing);
    assert(large_domain->get("npc", "999", sparse_value) == Status::ok && sparse_value[0] == 42);
    large_domain.reset();
    large_domain = Domain::open(large.string());
    assert(large_domain->get("npc", "new", sparse_value) == Status::ok && sparse_value[0] == 1);

    // Atomic checkpoint reduces overwrite history and invalidates old sessions.
    const auto compact = base / "checkpoint";
    fs::create_directories(compact);
    auto compact_domain = Domain::open(compact.string());
    for (int i=0;i<30;++i) {
        auto tx = compact_domain->begin();
        assert(tx->set("inventory","ore",ore) == Status::ok);
        assert(tx->commit() == Status::ok);
    }
    const auto old_size = fs::file_size(compact / wal);
    auto stale = compact_domain->begin();
    fail_sync_call = 1; // temp file fsync: previous WAL must remain authoritative
    assert(compact_domain->checkpoint() == Status::unavailable);
    assert(fs::file_size(compact / wal) == old_size);
    assert(compact_domain->checkpoint() == Status::ok);
    assert(fs::file_size(compact / wal) < old_size);
    assert(stale->commit() == Status::conflict);
    assert(!Domain::open(compact.string()));
    // Directory fsync after atomic rename: outcome uncertain, fail closed.
    fail_sync_call = 2;
    assert(compact_domain->checkpoint() == Status::indeterminate);
    std::vector<uint8_t> checkpoint_value;
    assert(compact_domain->get("inventory","ore",checkpoint_value) == Status::unavailable);
    compact_domain.reset();
    compact_domain=Domain::open(compact.string());
    assert(compact_domain && compact_domain->get("inventory","ore",checkpoint_value)==Status::ok);
    assert(checkpoint_value==ore);
    auto empty=compact_domain->begin();
    assert(empty->erase("inventory","ore")==Status::ok && empty->commit()==Status::ok);
    auto empty_stale=compact_domain->begin();
    assert(compact_domain->checkpoint()==Status::ok && empty_stale->commit()==Status::conflict);
    compact_domain.reset();
    compact_domain=Domain::open(compact.string());
    assert(compact_domain && compact_domain->get("inventory","ore",checkpoint_value)==Status::missing);
    auto next=compact_domain->begin();
    assert(next->set("inventory","ore",ore)==Status::ok && next->commit()==Status::ok);
    compact_domain.reset();
    compact_domain=Domain::open(compact.string());
    assert(compact_domain->get("inventory","ore",checkpoint_value)==Status::ok && checkpoint_value==ore);
    // More than 16 MiB of live state must be checkpointed in multiple frames.
    const auto multi=base/"multi_frame";
    fs::create_directories(multi);
    auto multi_domain=Domain::open(multi.string());
    const std::vector<uint8_t> blob(9U*1024U*1024U,0x5a);
    for(const auto* key : {"first","second"}) {
        auto tx=multi_domain->begin();
        assert(tx->set("blobs",key,blob)==Status::ok && tx->commit()==Status::ok);
    }
    assert(multi_domain->checkpoint()==Status::ok);
    multi_domain.reset();
    multi_domain=Domain::open(multi.string());
    assert(multi_domain && multi_domain->get("blobs","first",checkpoint_value)==Status::ok && checkpoint_value==blob);
    assert(multi_domain->get("blobs","second",checkpoint_value)==Status::ok && checkpoint_value==blob);

    std::cout << "PASS journal-managed KV domain: isolation, conflict, rollback, durability, fail-closed recovery\n";
}
