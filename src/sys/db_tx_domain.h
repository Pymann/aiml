#pragma once

// AionDB's opt-in journal-managed byte KV domain, spec/31 §5.1.2.
// This is an internal native gateway, never a legacy Kv handle.
#include "db_tx_journal.h"

#include <map>
#include <memory>
#include <optional>
#include <utility>

namespace aiml::db_tx {

enum class Status {
    ok, missing, invalid, limit, conflict, unavailable, indeterminate, closed
};

struct DomainState;
class Domain;

class Session {
public:
    ~Session() = default;  // uncommitted staged writes are discarded
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    Status get(const std::string& store, const std::string& key, std::vector<uint8_t>& out);
    Status set(const std::string& store, const std::string& key, const std::vector<uint8_t>& value);
    Status erase(const std::string& store, const std::string& key);
    Status commit();
    Status rollback();

private:
    friend class Domain;
    Session(const std::shared_ptr<DomainState>& state, uint64_t revision);
    using Key = std::pair<std::string, std::string>;
    using Value = std::optional<std::vector<uint8_t>>;
    std::weak_ptr<DomainState> state_;
    uint64_t revision_;
    std::map<Key, Value> staged_;
    size_t payload_ = 0;
    bool closed_ = false;
    bool conflicted_ = false;

    Status check(const DomainState& state);
    Status stage(const std::string& store, const std::string& key,
                 const std::vector<uint8_t>* value);
    void clear();
};

class Domain {
public:
    static std::unique_ptr<Domain> open(const std::string& directory);
    Domain(const Domain&) = delete;
    Domain& operator=(const Domain&) = delete;
    ~Domain() = default;

    // Reads always copy. Never return borrowed state that could outlive a commit.
    Status get(const std::string& store, const std::string& key, std::vector<uint8_t>& out);
    std::unique_ptr<Session> begin();
    Status checkpoint();

private:
    explicit Domain(std::shared_ptr<DomainState> state);
    std::shared_ptr<DomainState> state_;
};

}  // namespace aiml::db_tx
