#pragma once
#include <cstdint>

// Opt-in managed texture cache, separate from the legacy raw-handle registry.
extern "C" {
int32_t aiml_asset_lease_register_path(const char* stem, const char* path);
int32_t aiml_asset_lease_unregister_path(const char* stem);
int64_t aiml_asset_lease_acquire(const char* stem);
int64_t aiml_asset_lease_acquire_path(const char* path);
int32_t aiml_asset_lease_bind(int64_t lease, int32_t slot);
int32_t aiml_asset_lease_release(int64_t lease);
int32_t aiml_asset_lease_evict(int64_t max_bytes, int64_t idle_ms);
int64_t aiml_asset_lease_cache_bytes();
int32_t aiml_asset_lease_cache_entries();
int32_t aiml_asset_lease_cache_close();
}

// Internal render-owner pin. Never exposed as an AIML raw texture.
#ifdef __cplusplus
#include <memory>
std::shared_ptr<void> aiml_asset_lease_retain_texture(int64_t lease);
#endif
