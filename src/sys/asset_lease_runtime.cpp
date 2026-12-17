#include "asset_lease_runtime.h"
#include "gl_runtime.h"
#include "../core/asset_scanner.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <limits>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

struct Entry {
    void* texture = nullptr;
    int64_t bytes = 0;
    size_t pins = 0;
    Clock::time_point used;
    uint64_t touch = 0;
};

struct Cache {
    std::mutex mutex;
    bool owned = false;
    std::thread::id thread;
    uint64_t context = 0;
    int64_t next = 1;
    int64_t bytes = 0;
    uint64_t sequence = 0;
    std::unordered_map<std::string, Entry> entries;
    std::unordered_map<std::string, std::string> paths;
    std::unordered_map<int64_t, Entry*> leases;
};

const std::shared_ptr<Cache>& cache_owner() {
    static const auto state = std::make_shared<Cache>();
    return state;
}
Cache& cache() { return *cache_owner(); }

bool on_owner(const Cache& state) {
    return !state.owned || (state.thread == std::this_thread::get_id()
        && state.context == aiml_gl_cache_context());
}

std::string normalized_path(const char* path) {
    if (!path || !*path) { return {}; }
    std::error_code error;
    const auto absolute = std::filesystem::absolute(std::filesystem::path(path), error);
    if (error) { return {}; }
    const auto canonical = std::filesystem::weakly_canonical(absolute, error);
    return (error ? absolute.lexically_normal() : canonical).string();
}

void touch(Cache& state, Entry& entry) {
    entry.used = Clock::now();
    entry.touch = ++state.sequence;
}

// Lifetime of the CPU bookkeeping survives static teardown ordering. Destruction
// never calls GL; only the cache owner can evict an unpinned GPU texture.
struct RenderPin {
    std::shared_ptr<Cache> state;
    Entry* entry;
    RenderPin(std::shared_ptr<Cache> owner, Entry* held)
        : state(std::move(owner)), entry(held) {}
    ~RenderPin() {
        std::lock_guard<std::mutex> lock(state->mutex);
        --entry->pins;
        touch(*state, *entry);
    }
};
}  // namespace

extern "C" int64_t aiml_asset_lease_acquire_path(const char* path) {
    if (path == nullptr || *path == '\0') { return 0; }
    auto& state = cache();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!on_owner(state) || state.next == std::numeric_limits<int64_t>::max()) { return 0; }
    try {
        const std::string owned_path = normalized_path(path);
        if (owned_path.empty()) { return 0; }
        auto it = state.entries.find(owned_path);
        if (it == state.entries.end()) {
            void* const texture = aiml_gl_load_texture(owned_path.c_str());
            if (texture == nullptr) { return 0; }
            const int64_t bytes = aiml_gl_cache_texture_bytes(texture);
            if (bytes <= 0 || bytes > std::numeric_limits<int64_t>::max() - state.bytes) {
                aiml_gl_cache_texture_destroy(texture);
                return 0;
            }
            try {
                it = state.entries.emplace(owned_path, Entry{texture, bytes, 0, Clock::now(), 0}).first;
            } catch (...) {
                aiml_gl_cache_texture_destroy(texture);
                return 0;
            }
            if (!state.owned) {
                state.owned = true;
                state.thread = std::this_thread::get_id();
                state.context = aiml_gl_cache_context();
            }
            state.bytes += bytes;
        }
        auto& entry = it->second;
        const int64_t token = state.next++;
        state.leases.emplace(token, &entry);
        ++entry.pins;
        touch(state, entry);
        return token;
    } catch (...) { return 0; }
}

extern "C" int32_t aiml_asset_lease_register_path(const char* stem, const char* path) {
    if (!stem || !*stem || !path || !*path) { return -1; }
    try {
        auto resolved = normalized_path(path);
        if (resolved.empty()) { return -1; }
        auto& state = cache();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.paths.insert_or_assign(stem, std::move(resolved));
        return 0;
    } catch (...) { return -1; }
}

extern "C" int32_t aiml_asset_lease_unregister_path(const char* stem) {
    if (!stem || !*stem) { return -1; }
    try {
        auto& state = cache();
        std::lock_guard<std::mutex> lock(state.mutex);
        return state.paths.erase(stem) == 1 ? 0 : -1;
    } catch (...) { return -1; }
}

extern "C" int64_t aiml_asset_lease_acquire(const char* stem) {
    if (!stem || !*stem) { return 0; }
    try {
        std::string resolved;
        {
            auto& state = cache();
            std::lock_guard<std::mutex> lock(state.mutex);
            if (!on_owner(state)) { return 0; }
            const auto mapped = state.paths.find(stem);
            if (mapped != state.paths.end()) { resolved = mapped->second; }
            else {
                const char* const path = AIML::AssetScanner::instance().lookup_abs_path(AIML::AssetKind::Texture, stem);
                if (!path) { return 0; }
                resolved = path;
            }
        }
        // A later mapping change affects future calls, not this acquisition.
        return aiml_asset_lease_acquire_path(resolved.c_str());
    } catch (...) { return 0; }
}

extern "C" int32_t aiml_asset_lease_bind(int64_t lease, int32_t slot) {
    auto& state = cache();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!on_owner(state) || state.context == 0 || slot < 0) { return -1; }
    const auto it = state.leases.find(lease);
    if (it == state.leases.end()) { return -1; }
    aiml_gl_bind_texture(it->second->texture, slot);
    touch(state, *it->second);
    return 0;
}

std::shared_ptr<void> aiml_asset_lease_retain_texture(int64_t lease) {
    try {
        const auto owner = cache_owner();
        std::lock_guard<std::mutex> lock(owner->mutex);
        if (!on_owner(*owner) || owner->context == 0) { return {}; }
        const auto it = owner->leases.find(lease);
        if (it == owner->leases.end() || it->second->pins == std::numeric_limits<size_t>::max()) {
            return {};
        }
        Entry* const entry = it->second;
        // Allocate first; after the pin is counted, alias construction is noexcept.
        const auto pin = std::make_shared<RenderPin>(owner, entry);
        ++entry->pins;
        touch(*owner, *entry);
        return std::shared_ptr<void>(pin, entry->texture);
    } catch (...) { return {}; }
}

extern "C" int32_t aiml_asset_lease_release(int64_t lease) {
    auto& state = cache();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!on_owner(state)) { return -1; }
    const auto it = state.leases.find(lease);
    if (it == state.leases.end()) { return -1; }
    --it->second->pins;
    state.leases.erase(it);
    return 0;
}

extern "C" int32_t aiml_asset_lease_evict(int64_t max_bytes, int64_t idle_ms) {
    auto& state = cache();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!on_owner(state) || max_bytes < 0 || idle_ms < 0) { return -1; }
    try {
        std::vector<decltype(state.entries.begin())> candidates;
        for (auto it = state.entries.begin(); it != state.entries.end(); ++it) {
            if (it->second.pins == 0) { candidates.push_back(it); }
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            return a->second.touch < b->second.touch;
        });
        const auto now = Clock::now();
        int32_t removed = 0;
        for (auto& it : candidates) {
            const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second.used).count();
            if (state.bytes > max_bytes || age >= idle_ms) {
                state.bytes -= it->second.bytes;
                aiml_gl_cache_texture_destroy(it->second.texture);
                state.entries.erase(it);
                ++removed;
            }
        }
        return removed;
    } catch (...) { return -1; }
}

extern "C" int64_t aiml_asset_lease_cache_bytes() {
    auto& state = cache();
    std::lock_guard<std::mutex> lock(state.mutex);
    return on_owner(state) ? state.bytes : -1;
}

extern "C" int32_t aiml_asset_lease_cache_entries() {
    auto& state = cache();
    std::lock_guard<std::mutex> lock(state.mutex);
    return on_owner(state) ? static_cast<int32_t>(state.entries.size()) : -1;
}

extern "C" int32_t aiml_asset_lease_cache_close() {
    auto& state = cache();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!on_owner(state) || !state.leases.empty()
        || std::any_of(state.entries.begin(), state.entries.end(),
                       [](const auto& pair) { return pair.second.pins != 0; })) { return -1; }
    for (const auto& [path, entry] : state.entries) {
        aiml_gl_cache_texture_destroy(entry.texture);
    }
    state.entries.clear();
    state.bytes = 0;
    state.owned = false;
    state.context = 0;
    return 0;
}
