#pragma once

// AionDB transaction decision journal (spec/31). Internal native layer only.
// A committed record is a *redo decision*, not evidence that store/index
// application is complete. Integrate with isolation and idempotent application
// before exposing db.begin/commit to AIML.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace aiml::db_tx {

enum class Mutation : uint8_t { set = 1, erase = 2 };

struct Operation {
    Mutation mutation;
    std::string store;  // canonical, schema-checked store identity (not a pointer)
    std::string key;
    std::vector<uint8_t> value;  // already serialized, never a borrowed pointer
};

struct Decision {
    uint64_t id = 0;
    std::vector<Operation> operations;
};

enum class AppendResult {
    committed,     // complete frame and fsync succeeded
    rejected,      // invalid request; no bytes written
    indeterminate  // I/O failed; do not retry/rollback blindly; reopen and recover
};

class Journal {
public:
    Journal() = default;
    ~Journal();
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;

    // Root must exist. One owning process/Journal at a time, via an exclusive
    // file lock. A visitor is called in sequence order only for verified records.
    // On any error the caller must discard its recovery state and not serve reads.
    bool recover(const std::string& root,
                 const std::function<bool(const Decision&)>& visitor);
    AppendResult append(const Decision& decision);
    AppendResult checkpoint(const std::function<bool(Decision&)>& produce);
    uint64_t next_id() const { return next_id_; }
    const std::string& error() const { return error_; }

    static constexpr uint32_t max_payload = 16U * 1024U * 1024U;
    static constexpr uint32_t max_operations = 65536U;

private:
    int fd_ = -1;
    int dir_fd_ = -1;
    int lock_fd_ = -1;
    bool ready_ = false;
    uint64_t next_id_ = 1;
    std::string error_;
    bool fail(const char* reason);
};

}  // namespace aiml::db_tx
