#include "src/sys/db_tx_journal.h"

#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace aiml::db_tx;

// Linker wrappers inject I/O errors only in the journal append under test.
static int write_fault = 0;
static bool sync_fault = false;
extern "C" ssize_t __real_write(int fd, const void* src, size_t count);
extern "C" int __real_fsync(int fd);
extern "C" ssize_t __wrap_write(int fd, const void* src, size_t count) {
    if (write_fault == 1) {
        write_fault = 2;
        return __real_write(fd, src, count > 7 ? 7 : count);
    }
    if (write_fault == 2) { errno = EIO; return -1; }
    return __real_write(fd, src, count);
}
extern "C" int __wrap_fsync(int fd) {
    if (sync_fault) { errno = EIO; return -1; }
    return __real_fsync(fd);
}

static constexpr const char* wal = ".aiondb_transactions.wal";

static Decision transaction(uint64_t id) {
    return {id, {
        {Mutation::set, "inventory", "ore", {3, 0, 0, 0}},
        {Mutation::set, "rewards", "sword", {1, 0, 0, 0}},
        {Mutation::erase, "offers", "consumed", {}}
    }};
}

static bool ignore(const Decision&) { return true; }

static std::vector<char> bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

static void write_bytes(const fs::path& path, const std::vector<char>& data, size_t count) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(data.data(), static_cast<std::streamsize>(count));
    assert(output.good());
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const fs::path base(argv[1]);
    const auto original = base / "original";
    fs::create_directories(original);
    size_t first_size = 0;
    {
        Journal journal;
        assert(journal.recover(original.string(), ignore));
        Decision wrong = transaction(2);
        assert(journal.append(wrong) == AppendResult::rejected);
        wrong = transaction(1);
        wrong.operations[0].mutation = static_cast<Mutation>(99);
        assert(journal.append(wrong) == AppendResult::rejected);
        wrong = transaction(1);
        wrong.operations[0].value.resize(Journal::max_payload);
        assert(journal.append(wrong) == AppendResult::rejected);
        assert(fs::file_size(original / wal) == 0);
        assert(journal.append(transaction(1)) == AppendResult::committed);
        first_size = fs::file_size(original / wal);
        assert(journal.append(transaction(2)) == AppendResult::committed);
        assert(journal.next_id() == 3);
        // Independent opens, even in the same process, may not write concurrently.
        Journal concurrent;
        assert(!concurrent.recover(original.string(), ignore));
        assert(concurrent.append(transaction(3)) == AppendResult::indeterminate);
    }
    const auto complete = bytes(original / wal);
    assert(first_size > 32 && complete.size() == first_size * 2);
    for (size_t cut = first_size; cut < complete.size(); ++cut) {
        const auto dir = base / "torn";
        fs::create_directories(dir);
        write_bytes(dir / wal, complete, cut);
        Journal reader;
        size_t seen = 0;
        assert(reader.recover(dir.string(), [&](const Decision& decision) {
            assert(decision.id == ++seen);
            assert(decision.operations.size() == 3);
            return true;
        }));
        assert(seen == 1 && reader.next_id() == 2);
        assert(fs::file_size(dir / wal) == first_size);
        assert(reader.append(transaction(2)) == AppendResult::committed);
        assert(bytes(dir / wal) == complete);
    }

    // A full frame with corruption is not a torn tail: stop, preserve bytes.
    for (size_t offset : {first_size, first_size + 12, first_size + 31,
                          first_size + 33, complete.size() - 1}) {
        auto corrupted = complete;
        corrupted[offset] ^= 0x40;
        const auto dir = base / "corrupt";
        fs::create_directories(dir);
        write_bytes(dir / wal, corrupted, corrupted.size());
        Journal reader;
        assert(!reader.recover(dir.string(), ignore));
        assert(reader.append(transaction(2)) == AppendResult::indeterminate);
        assert(bytes(dir / wal) == corrupted);
    }

    // A partial write or failed fsync freezes the handle. Reopen determines
    // outcome instead of blindly rolling back a possibly durable decision.
    for (bool partial : {true, false}) {
        const auto dir = base / (partial ? "write_error" : "sync_error");
        fs::create_directories(dir);
        {
            Journal writer;
            assert(writer.recover(dir.string(), ignore));
            assert(writer.append(transaction(1)) == AppendResult::committed);
            write_fault = partial ? 1 : 0;
            sync_fault = !partial;
            assert(writer.append(transaction(2)) == AppendResult::indeterminate);
            write_fault = 0;
            sync_fault = false;
            assert(writer.append(transaction(2)) == AppendResult::indeterminate);
        }
        Journal reader;
        size_t seen = 0;
        assert(reader.recover(dir.string(), [&](const Decision& decision) {
            assert(decision.id == ++seen);
            return true;
        }));
        assert(seen == (partial ? 1U : 2U));
        assert(reader.next_id() == (partial ? 2U : 3U));
    }

    // Child exits without running destructors after fsync; recover both stores.
    const auto killed = base / "process";
    fs::create_directories(killed);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        Journal writer;
        if (!writer.recover(killed.string(), ignore)) { _exit(1); }
        if (writer.append(transaction(1)) != AppendResult::committed) { _exit(2); }
        _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    std::map<std::pair<std::string, std::string>, std::vector<uint8_t>> state;
    auto apply = [&](const Decision& decision) {
        for (const auto& op : decision.operations) {
            const auto key = std::make_pair(op.store, op.key);
            if (op.mutation == Mutation::set) { state[key] = op.value; }
            else { state.erase(key); }
        }
        return true;
    };
    for (int pass = 0; pass < 2; ++pass) {
        Journal reader;
        assert(reader.recover(killed.string(), apply));
        assert(reader.next_id() == 2);
        assert(state.size() == 2);
        assert(state.at(std::make_pair("inventory", "ore"))[0] == 3);
        assert(state.at(std::make_pair("rewards", "sword"))[0] == 1);
    }
    {
        Journal rejected;
        assert(!rejected.recover(killed.string(), [](const Decision&) { return false; }));
        assert(rejected.append(transaction(2)) == AppendResult::indeterminate);
    }
    std::cout << "PASS transaction decision journal: torn tails, CRC, exclusive writer, process exit, redo\n";
}
