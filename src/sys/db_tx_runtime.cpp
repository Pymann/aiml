#include "db_tx_runtime.h"
#include "db_tx_domain.h"
#include "rt_libc.h"
#include "string_runtime.h"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace {

using aiml::db_tx::Domain;
using aiml::db_tx::Session;
using aiml::db_tx::Status;
using Bytes = std::vector<uint8_t>;

struct SessionEntry {
    int64_t domain;
    std::unique_ptr<Session> session;
};

struct Registry {
    std::mutex mutex;
    int64_t next = 1;
    std::map<int64_t, std::unique_ptr<Domain>> domains;
    std::map<int64_t, SessionEntry> sessions;
};

Registry& registry() {
    static Registry reg;
    return reg;
}

int32_t status_code(Status status) {
    switch (status) {
        case Status::ok: return 0;
        case Status::missing: return 0;
        case Status::closed: return -1;
        case Status::conflict: return -2;
        case Status::unavailable: return -3;
        case Status::indeterminate: return -4;
        case Status::invalid: return -5;
        case Status::limit: return -6;
    }
    return -3;
}

bool text_value(const Bytes& value) {
    return std::find(value.begin(), value.end(), uint8_t{0}) == value.end();
}

Status read(Registry& reg, int64_t session, const char* store, const char* key, Bytes& bytes) {
    const auto it = reg.sessions.find(session);
    if (it == reg.sessions.end()) { return Status::closed; }
    if (store == nullptr || key == nullptr) { return Status::invalid; }
    const auto status = it->second.session->get(store, key, bytes);
    if (status == Status::ok && !text_value(bytes)) { return Status::invalid; }
    return status;
}

// Registry locking serializes calls on a session. The underlying domain
// revision check also rejects concurrent native commits between get and set.
int32_t conditional_set(int64_t session, const char* store, const char* key,
                        const char* expected, const char* replacement, bool absent) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        const auto it = reg.sessions.find(session);
        if (it == reg.sessions.end()) { return -1; }
        if (!store || !key || !replacement || (!absent && !expected)) { return -5; }
        const size_t size = aiml::rt::str_length(replacement);
        if (size > aiml::db_tx::Journal::max_payload) { return -6; }
        Bytes current;
        const Status status = read(reg, session, store, key, current);
        if (status != Status::ok && status != Status::missing) { return status_code(status); }
        if (absent) {
            if (status != Status::missing) { return 0; }
        } else {
            if (status == Status::missing) { return 0; }
            const auto* start = reinterpret_cast<const uint8_t*>(expected);
            const size_t expected_size = aiml::rt::str_length(expected);
            if (current.size() != expected_size
                || !std::equal(current.begin(), current.end(), start)) { return 0; }
        }
        const auto* start = reinterpret_cast<const uint8_t*>(replacement);
        const Status staged = it->second.session->set(store, key, Bytes(start, start+size));
        return staged == Status::ok ? 1 : status_code(staged);
    } catch (...) { return -3; }
}

int32_t finish(int64_t session, bool commit) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        auto it = reg.sessions.find(session);
        if (it == reg.sessions.end()) { return -1; }
        auto tx = std::move(it->second.session);
        reg.sessions.erase(it);
        return status_code(commit ? tx->commit() : tx->rollback());
    } catch (...) { return commit ? -4 : -3; }
}

}  // namespace

extern "C" int64_t aiml_db_tx_open(const char* root) {
    if (root == nullptr || root[0] == '\0') { return 0; }
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        if (reg.next == std::numeric_limits<int64_t>::max()) { return 0; }
        auto domain = Domain::open(root);
        if (!domain) { return 0; }
        const int64_t id = reg.next++;
        reg.domains.emplace(id, std::move(domain));
        return id;
    } catch (...) { return 0; }
}

extern "C" int32_t aiml_db_tx_close(int64_t domain) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        auto it = reg.domains.find(domain);
        if (it == reg.domains.end()) { return -1; }
        for (auto session = reg.sessions.begin(); session != reg.sessions.end();) {
            if (session->second.domain == domain) { session = reg.sessions.erase(session); }
            else { ++session; }
        }
        reg.domains.erase(it);
        return 0;
    } catch (...) { return -3; }
}

extern "C" int32_t aiml_db_tx_checkpoint(int64_t domain) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        const auto it = reg.domains.find(domain);
        if (it == reg.domains.end()) { return -1; }
        return status_code(it->second->checkpoint());
    } catch (...) { return -3; }
}

extern "C" int64_t aiml_db_tx_begin(int64_t domain) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        const auto it = reg.domains.find(domain);
        if (it == reg.domains.end() || reg.next == std::numeric_limits<int64_t>::max()) { return 0; }
        auto tx = it->second->begin();
        if (!tx) { return 0; }
        const int64_t id = reg.next++;
        reg.sessions.emplace(id, SessionEntry{domain, std::move(tx)});
        return id;
    } catch (...) { return 0; }
}

extern "C" int32_t aiml_db_tx_set(int64_t session, const char* store, const char* key, const char* text) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        const auto it = reg.sessions.find(session);
        if (it == reg.sessions.end()) { return -1; }
        if (store == nullptr || key == nullptr || text == nullptr) { return -5; }
        const size_t size = aiml::rt::str_length(text);
        if (size > aiml::db_tx::Journal::max_payload) { return -6; }
        const auto* start = reinterpret_cast<const uint8_t*>(text);
        return status_code(it->second.session->set(store, key, Bytes(start, start + size)));
    } catch (...) { return -3; }
}

extern "C" int32_t aiml_db_tx_insert_if_absent(int64_t session, const char* store, const char* key, const char* value) {
    return conditional_set(session, store, key, nullptr, value, true);
}

extern "C" int32_t aiml_db_tx_compare_exchange(int64_t session, const char* store, const char* key, const char* expected, const char* replacement) {
    return conditional_set(session, store, key, expected, replacement, false);
}

extern "C" int32_t aiml_db_tx_delete(int64_t session, const char* store, const char* key) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        const auto it = reg.sessions.find(session);
        if (it == reg.sessions.end()) { return -1; }
        if (store == nullptr || key == nullptr) { return -5; }
        return status_code(it->second.session->erase(store, key));
    } catch (...) { return -3; }
}

extern "C" int32_t aiml_db_tx_has(int64_t session, const char* store, const char* key) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        Bytes bytes;
        const Status status = read(reg, session, store, key, bytes);
        return status == Status::ok ? 1 : status_code(status);
    } catch (...) { return -3; }
}

extern "C" char* aiml_db_tx_get(int64_t session, const char* store, const char* key) {
    try {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        Bytes bytes;
        if (read(reg, session, store, key, bytes) != Status::ok) { return aiml_str_dup(""); }
        const std::string text(bytes.begin(), bytes.end());
        return aiml_str_dup(text.c_str());
    } catch (...) { return aiml_str_dup(""); }
}

extern "C" int32_t aiml_db_tx_commit(int64_t session) { return finish(session, true); }
extern "C" int32_t aiml_db_tx_rollback(int64_t session) { return finish(session, false); }
