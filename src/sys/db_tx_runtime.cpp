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
    std::shared_ptr<Session> session;
};

// Handles are shared so a call can take a counted reference under the registry
// mutex and then release the mutex: the domain/session it is working on stays
// alive for the duration of the call even if another thread closes it, while a
// commit or checkpoint blocked in fsync no longer holds the registry mutex and
// so does not serialize operations on other domains (spec/31 §5.1.3).
struct Registry {
    std::mutex mutex;
    int64_t next = 1;
    std::map<int64_t, std::shared_ptr<Domain>> domains;
    std::map<int64_t, SessionEntry> sessions;
};

Registry& registry() {
    static Registry reg;
    return reg;
}

std::shared_ptr<Domain> find_domain(int64_t domain) {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    const auto it = reg.domains.find(domain);
    return it == reg.domains.end() ? nullptr : it->second;
}

std::shared_ptr<Session> find_session(int64_t session) {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    const auto it = reg.sessions.find(session);
    return it == reg.sessions.end() ? nullptr : it->second.session;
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

Status read(Session& session, const char* store, const char* key, Bytes& bytes) {
    if (store == nullptr || key == nullptr) { return Status::invalid; }
    const auto status = session.get(store, key, bytes);
    if (status == Status::ok && !text_value(bytes)) { return Status::invalid; }
    return status;
}

// The resolved session's own lock serializes against a concurrent native commit
// between get and set, and its revision check rejects a committed interleaving.
int32_t conditional_set(int64_t session, const char* store, const char* key,
                        const char* expected, const char* replacement, bool absent) {
    try {
        const auto tx = find_session(session);
        if (!tx) { return -1; }
        if (!store || !key || !replacement || (!absent && !expected)) { return -5; }
        const size_t size = aiml::rt::str_length(replacement);
        if (size > aiml::db_tx::Journal::max_payload) { return -6; }
        Bytes current;
        const Status status = read(*tx, store, key, current);
        if (status != Status::ok && status != Status::missing) { return status_code(status); }
        if (absent) {
            if (status != Status::missing) { return 0; }
        } else {
            const auto* start = reinterpret_cast<const uint8_t*>(expected);
            const size_t expected_size = aiml::rt::str_length(expected);
            if (status == Status::missing) { return 0; }
            if (current.size() != expected_size
                || !std::equal(current.begin(), current.end(), start)) { return 0; }
        }
        const auto* start = reinterpret_cast<const uint8_t*>(replacement);
        const Status staged = tx->set(store, key, Bytes(start, start + size));
        return staged == Status::ok ? 1 : status_code(staged);
    } catch (...) { return -3; }
}

int32_t finish(int64_t session, bool commit) {
    try {
        std::shared_ptr<Session> tx;
        {
            auto& reg = registry();
            std::lock_guard<std::mutex> lock(reg.mutex);
            const auto it = reg.sessions.find(session);
            if (it == reg.sessions.end()) { return -1; }
            tx = std::move(it->second.session);
            reg.sessions.erase(it);  // consume the token before the fsync-blocking commit
        }
        // Registry mutex released: the commit's fsync does not stall other domains.
        return status_code(commit ? tx->commit() : tx->rollback());
    } catch (...) { return commit ? -4 : -3; }
}

}  // namespace

extern "C" int64_t aiml_db_tx_open(const char* root) {
    if (root == nullptr || root[0] == '\0') { return 0; }
    try {
        // Reserve a token under the lock, then recover (which fsyncs) without it,
        // so one domain's open does not stall operations on another.
        int64_t id = 0;
        {
            auto& reg = registry();
            std::lock_guard<std::mutex> lock(reg.mutex);
            if (reg.next == std::numeric_limits<int64_t>::max()) { return 0; }
            id = reg.next++;
        }
        auto domain = Domain::open(root);
        if (!domain) { return 0; }
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        reg.domains.emplace(id, std::shared_ptr<Domain>(std::move(domain)));
        return id;
    } catch (...) { return 0; }
}

extern "C" int32_t aiml_db_tx_close(int64_t domain) {
    try {
        std::shared_ptr<Domain> dom;
        std::vector<std::shared_ptr<Session>> dropped;
        {
            auto& reg = registry();
            std::lock_guard<std::mutex> lock(reg.mutex);
            const auto it = reg.domains.find(domain);
            if (it == reg.domains.end()) { return -1; }
            dom = it->second;
            for (auto s = reg.sessions.begin(); s != reg.sessions.end();) {
                if (s->second.domain == domain) {
                    dropped.push_back(std::move(s->second.session));
                    s = reg.sessions.erase(s);
                } else { ++s; }
            }
            reg.domains.erase(it);
        }
        // Destroy the domain and orphaned sessions outside the registry mutex; an
        // in-flight call still holding a reference keeps its object alive until done.
        return 0;
    } catch (...) { return -3; }
}

extern "C" int32_t aiml_db_tx_checkpoint(int64_t domain) {
    try {
        const auto dom = find_domain(domain);
        if (!dom) { return -1; }
        return status_code(dom->checkpoint());  // fsync without the registry mutex
    } catch (...) { return -3; }
}

extern "C" int64_t aiml_db_tx_begin(int64_t domain) {
    try {
        const auto dom = find_domain(domain);
        if (!dom) { return 0; }
        // begin() takes the domain lock, which a concurrent commit may hold across
        // fsync, so resolve and run it without the registry mutex, then re-insert.
        auto tx = dom->begin();
        if (!tx) { return 0; }
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        if (reg.domains.find(domain) == reg.domains.end()
            || reg.next == std::numeric_limits<int64_t>::max()) { return 0; }  // closed meanwhile
        const int64_t id = reg.next++;
        reg.sessions.emplace(id, SessionEntry{domain, std::shared_ptr<Session>(std::move(tx))});
        return id;
    } catch (...) { return 0; }
}

extern "C" int32_t aiml_db_tx_set(int64_t session, const char* store, const char* key, const char* text) {
    try {
        if (store == nullptr || key == nullptr || text == nullptr) { return -5; }
        const auto tx = find_session(session);
        if (!tx) { return -1; }
        const size_t size = aiml::rt::str_length(text);
        if (size > aiml::db_tx::Journal::max_payload) { return -6; }
        const auto* start = reinterpret_cast<const uint8_t*>(text);
        return status_code(tx->set(store, key, Bytes(start, start + size)));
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
        if (store == nullptr || key == nullptr) { return -5; }
        const auto tx = find_session(session);
        if (!tx) { return -1; }
        return status_code(tx->erase(store, key));
    } catch (...) { return -3; }
}

extern "C" int32_t aiml_db_tx_has(int64_t session, const char* store, const char* key) {
    try {
        const auto tx = find_session(session);
        if (!tx) { return -1; }
        Bytes bytes;
        const Status status = read(*tx, store, key, bytes);
        return status == Status::ok ? 1 : status_code(status);
    } catch (...) { return -3; }
}

extern "C" char* aiml_db_tx_get(int64_t session, const char* store, const char* key) {
    try {
        const auto tx = find_session(session);
        if (!tx) { return aiml_str_dup(""); }
        Bytes bytes;
        if (read(*tx, store, key, bytes) != Status::ok) { return aiml_str_dup(""); }
        const std::string text(bytes.begin(), bytes.end());
        return aiml_str_dup(text.c_str());
    } catch (...) { return aiml_str_dup(""); }
}

extern "C" int32_t aiml_db_tx_commit(int64_t session) { return finish(session, true); }
extern "C" int32_t aiml_db_tx_rollback(int64_t session) { return finish(session, false); }
