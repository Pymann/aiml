#include "db_tx_domain.h"

#include <mutex>
#include <limits>
#include <new>
#include <utility>

namespace aiml::db_tx {
namespace {

using Key = std::pair<std::string, std::string>;
using Bytes = std::vector<uint8_t>;
using State = std::map<Key, Bytes>;
constexpr size_t operation_header_size = 13;  // journal frame's per-operation metadata

bool valid_key(const std::string& store, const std::string& key) {
    return !store.empty() && !key.empty() && store.find('\0') == std::string::npos
        && key.find('\0') == std::string::npos;
}

size_t operation_size(const Key& key, size_t value_size) {
    return operation_header_size + key.first.size() + key.second.size() + value_size;
}

bool apply_decision(State& target, const Decision& decision) {
    for (const auto& op : decision.operations) {
        if (!valid_key(op.store, op.key)) { return false; }
        Key key{op.store, op.key};
        if (op.mutation == Mutation::set) { target.insert_or_assign(std::move(key), op.value); }
        else if (op.mutation == Mutation::erase) { target.erase(key); }
        else { return false; }
    }
    return true;
}

Status copy_value(const State& state, const Key& key, Bytes& out) {
    const auto it = state.find(key);
    if (it == state.end()) { return Status::missing; }
    out = it->second;
    return Status::ok;
}

}  // namespace

struct DomainState {
    std::mutex mutex;
    Journal journal;
    State committed;
    uint64_t revision = 0;
    bool ready = false;
};

Domain::Domain(std::shared_ptr<DomainState> state) : state_(std::move(state)) {}

std::unique_ptr<Domain> Domain::open(const std::string& directory) {
    try {
        auto state = std::make_shared<DomainState>();
        if (!state->journal.recover(directory, [&](const Decision& decision) {
                if (!apply_decision(state->committed, decision)) { return false; }
                state->revision = decision.id;
                return true;
            })) { return nullptr; }
        state->revision = state->journal.next_id()-1;
        state->ready = true;
        return std::unique_ptr<Domain>(new Domain(std::move(state)));
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

Status Domain::get(const std::string& store, const std::string& key, Bytes& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->ready) { return Status::unavailable; }
    if (!valid_key(store, key)) { return Status::invalid; }
    try { return copy_value(state_->committed, {store, key}, out); }
    catch (const std::bad_alloc&) { return Status::unavailable; }
}

std::unique_ptr<Session> Domain::begin() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->ready) { return nullptr; }
    try { return std::unique_ptr<Session>(new Session(state_, state_->revision)); }
    catch (const std::bad_alloc&) { return nullptr; }
}

Status Domain::checkpoint() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->ready) { return Status::unavailable; }
    if (state_->revision == std::numeric_limits<uint64_t>::max()) { return Status::limit; }
    auto it = state_->committed.begin();
    const auto end = state_->committed.end();
    AppendResult outcome;
    try {
        outcome = state_->journal.checkpoint([&](Decision& decision) {
            size_t payload = 0;
            while (it != end && decision.operations.size() < Journal::max_operations) {
                const auto& [key, value] = *it;
                const auto size = operation_size(key, value.size());
                if (size > Journal::max_payload - payload) { break; }
                decision.operations.push_back({Mutation::set, key.first, key.second, value});
                payload += size;
                ++it;
            }
            return !decision.operations.empty();
        });
    } catch (...) {
        state_->ready = false;
        return Status::indeterminate;
    }
    if (outcome == AppendResult::rejected) { return Status::unavailable; }
    if (outcome == AppendResult::indeterminate) {
        state_->ready = false;
        return Status::indeterminate;
    }
    ++state_->revision;
    return Status::ok;
}

Session::Session(const std::shared_ptr<DomainState>& state, uint64_t revision)
    : state_(state), revision_(revision) {}

Status Session::check(const DomainState& state) {
    if (closed_) { return Status::closed; }
    if (!state.ready) { return Status::unavailable; }
    if (conflicted_ || state.revision != revision_) {
        conflicted_ = true;
        return Status::conflict;
    }
    return Status::ok;
}

void Session::clear() {
    staged_.clear();
    payload_ = 0;
}

Status Session::get(const std::string& store, const std::string& key, Bytes& out) {
    out.clear();
    if (closed_) { return Status::closed; }
    auto state = state_.lock();
    if (!state) { return Status::unavailable; }
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto status = check(*state);
    if (status != Status::ok) { return status; }
    if (!valid_key(store, key)) { return Status::invalid; }
    try {
        const Key index{store, key};
        const auto it = staged_.find(index);
        if (it != staged_.end()) {
            if (!it->second) { return Status::missing; }
            out = *it->second;
            return Status::ok;
        }
        return copy_value(state->committed, index, out);
    } catch (const std::bad_alloc&) { return Status::unavailable; }
}

Status Session::set(const std::string& store, const std::string& key, const Bytes& value) {
    return stage(store, key, &value);
}

Status Session::erase(const std::string& store, const std::string& key) {
    return stage(store, key, nullptr);
}

Status Session::stage(const std::string& store, const std::string& key, const Bytes* value) {
    if (closed_) { return Status::closed; }
    auto state = state_.lock();
    if (!state) { return Status::unavailable; }
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto status = check(*state);
    if (status != Status::ok) { return status; }
    if (!valid_key(store, key)) { return Status::invalid; }
    const size_t value_size = value != nullptr ? value->size() : 0;
    if (store.size() > Journal::max_payload || key.size() > Journal::max_payload
        || value_size > Journal::max_payload) { return Status::limit; }
    try {
        Key index{store, key};
        const auto it = staged_.find(index);
        const size_t old_size = it != staged_.end()
            ? operation_size(it->first, it->second ? it->second->size() : 0) : 0;
        const size_t new_size = operation_size(index, value_size);
        const size_t remaining = Journal::max_payload - (payload_ - old_size);
        if (new_size > remaining || (it == staged_.end() && staged_.size() == Journal::max_operations)) {
            return Status::limit;
        }
        // Allocate the replacement before changing the staged map or counters.
        Value replacement;
        if (value != nullptr) { replacement = *value; }
        staged_.insert_or_assign(std::move(index), std::move(replacement));
        payload_ = payload_ - old_size + new_size;
        return Status::ok;
    } catch (const std::bad_alloc&) { return Status::unavailable; }
}

Status Session::commit() {
    if (closed_) { return Status::closed; }
    auto state = state_.lock();
    if (!state) { return Status::unavailable; }
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto status = check(*state);
    if (status != Status::ok) { return status; }
    if (staged_.empty()) {
        closed_ = true;
        return Status::ok;
    }

    if (state->revision == std::numeric_limits<uint64_t>::max()) { return Status::limit; }

    // Prepare only replacement nodes and the redo decision before fsync.
    // std::map node handles transfer without allocating (same allocator).
    // The domain lock excludes all readers until publication is complete.
    State replacements;
    Decision decision;
    try {
        decision.id = state->journal.next_id();
        decision.operations.reserve(staged_.size());
        for (const auto& [key, value] : staged_) {
            decision.operations.push_back({
                value ? Mutation::set : Mutation::erase, key.first, key.second,
                value ? *value : Bytes{}
            });
            if (value) { replacements.emplace(key, *value); }
        }
    } catch (const std::bad_alloc&) { return Status::unavailable; }

    AppendResult outcome = AppendResult::indeterminate;
    try { outcome = state->journal.append(decision); }
    catch (...) {
        // A failure during append cannot safely be classified as pre-write.
        outcome = AppendResult::indeterminate;
    }
    if (outcome == AppendResult::rejected) { return Status::invalid; }
    if (outcome == AppendResult::indeterminate) {
        state->ready = false;
        closed_ = true;
        clear();
        return Status::indeterminate;
    }
    // Committed decision is durable. No allocation or fallible store/index
    // operation may occur between acknowledgment and this atomic publication.
    for (const auto& [key, value] : staged_) {
        state->committed.erase(key);
        if (value) { state->committed.insert(replacements.extract(key)); }
    }
    ++state->revision;
    closed_ = true;
    clear();
    return Status::ok;
}

Status Session::rollback() {
    if (closed_) { return Status::closed; }
    closed_ = true;
    clear();
    return Status::ok;
}

}  // namespace aiml::db_tx
