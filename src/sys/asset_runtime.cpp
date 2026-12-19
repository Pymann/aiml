#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ui_runtime.h"
#include "gl_runtime.h"
#include "audio_runtime.h"
#include "asset_runtime.h"
#include "../core/asset_scanner.h"
#include "../../logger.h"

#include <cstdlib>
#include <filesystem>
#include <unordered_map>
#include <string>
#include <mutex>
#include <fstream>
#include <sstream>
#include <cmath>
#include "checked_alloc.h"


namespace {
std::mutex g_mtx;
std::unordered_map<std::string, void*> g_tex_cache;
std::unordered_map<std::string, void*> g_sfx_cache;
std::unordered_map<std::string, void*> g_music_cache;
std::unordered_map<std::string, void*> g_font_cache;  // key = "stem|size"
}  // namespace

extern "C" void* aiml_asset_get_texture(const char* stem) {
    if (stem == nullptr) { return nullptr; }
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_tex_cache.find(stem);
    if (it != g_tex_cache.end()) { return it->second; }
    const char* const abs = AIML::AssetScanner::instance().lookup_abs_path(
        AIML::AssetKind::Texture, stem);
    if (abs == nullptr) {
        LOG_ERROR(std::string("gl.tex: stem '") + stem + "' not in texture store");
        return nullptr;
    }
    void* const tex = aiml_gl_load_texture(abs);
    aiml_gl_texture_disown(tex);
    g_tex_cache[stem] = tex;
    return tex;
}

// Register a runtime-created texture under a synthetic stem (e.g. "@art:<hash>")
// so load_texture_cached / aiml_asset_get_texture resolve a sprite's texture_path
// to it — the hook for dynamically decoded card artwork.  Idempotent overwrite.
extern "C" void aiml_asset_register_texture(const char* stem, void* tex) {
    if (stem == nullptr || tex == nullptr) { return; }
    std::lock_guard<std::mutex> lk(g_mtx);
    aiml_gl_texture_disown(tex);
    g_tex_cache[stem] = tex;
}

// True (1) if a texture is already registered under this stem — lets the client
// skip re-fetch/decode when the artwork is cached.
extern "C" int32_t aiml_asset_has_texture(const char* stem) {
    if (stem == nullptr) { return 0; }
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_tex_cache.count(stem) != 0 ? 1 : 0;
}

extern "C" int32_t aiml_asset_texture_cache_count(void) {
    std::lock_guard<std::mutex> lk(g_mtx);
    return static_cast<int32_t>(g_tex_cache.size());
}

// SFX: full decode + cache.  One-shot playback via audio_sound.play().
extern "C" void* aiml_asset_get_sfx(const char* stem) {
    if (stem == nullptr) { return nullptr; }
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_sfx_cache.find(stem);
    if (it != g_sfx_cache.end()) { return it->second; }
    const char* const abs = AIML::AssetScanner::instance().lookup_abs_path(
        AIML::AssetKind::Audio, stem);
    if (abs == nullptr) {
        LOG_ERROR(std::string("audio.sfx: stem '") + stem + "' not in audio store");
        return nullptr;
    }
    void* const h = aiml_audio_load(abs);
    if (h != nullptr) { g_sfx_cache[stem] = h; }
    return h;
}

// Music: streamed (no full decode) since tracks can be multi-minute long.
extern "C" void* aiml_asset_get_music(const char* stem) {
    if (stem == nullptr) { return nullptr; }
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_music_cache.find(stem);
    if (it != g_music_cache.end()) { return it->second; }
    const char* const abs = AIML::AssetScanner::instance().lookup_abs_path(
        AIML::AssetKind::Audio, stem);
    if (abs == nullptr) {
        LOG_ERROR(std::string("audio.music: stem '") + stem + "' not in audio store");
        return nullptr;
    }
    void* const h = aiml_audio_load_stream(abs);
    if (h != nullptr) { g_music_cache[stem] = h; }
    return h;
}

extern "C" void* aiml_asset_get_font(const char* stem, float32_t size) {
    if (stem == nullptr) { return nullptr; }
    // Quantize size to one decimal so 18.0 and 18.00 share a cache slot.
    char key[256]{};
    aiml::rt::text_write(key, sizeof(key), "%s|%.1f", stem, size);
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_font_cache.find(key);
    if (it != g_font_cache.end()) { return it->second; }
    const char* const abs = AIML::AssetScanner::instance().lookup_abs_path(
        AIML::AssetKind::Font, stem);
    if (abs == nullptr) {
        LOG_ERROR(std::string("gl.font: stem '") + stem + "' not in font store");
        return nullptr;
    }
    void* const f = aiml_ui_load_font(const_cast<char*>(abs), size);
    g_font_cache[key] = f;
    return f;
}

// Resolve a fragment-shader STEM (e.g. "glitter") to its on-disk path for the
// current target — abs path on native, preload path on wasm — exactly like
// aiml_asset_get_texture/font.  The material system (prefab_runtime) calls this
// so `shader: "<stem>"` works cross-target and is validated at compile time,
// instead of a raw fopen path that silently fell back to the default shader.
// Returns nullptr if the stem is not in the shader store.
extern "C" const char* aiml_asset_shader_path(const char* stem) {
    if (stem == nullptr) { return nullptr; }
    return AIML::AssetScanner::instance().lookup_abs_path(
        AIML::AssetKind::Shader, stem);
}

extern "C" const char* aiml_asset_mesh_path(const char* stem) {
    if (stem == nullptr) { return nullptr; }
    const char* const path = AIML::AssetScanner::instance().lookup_abs_path(
        AIML::AssetKind::Mesh, stem);
    if (path == nullptr) {
        LOG_ERROR(std::string("gltf.model: stem '") + stem + "' not in mesh store");
        return nullptr;
    }
    return path;
}

extern "C" void aiml_asset_init_runtime(const char* roots) {
    if (roots == nullptr || *roots == 0) { return; }
    AIML::AssetScanner::instance().scan(roots);
}

extern "C" void aiml_asset_runtime_register(int32_t kind_int, const char* stem, const char* path) {
    if (stem == nullptr || path == nullptr) { return; }
    AIML::AssetKind k = AIML::AssetKind::Unknown;
    switch (kind_int) {
        case 0: k = AIML::AssetKind::Texture; break;
        case 1: k = AIML::AssetKind::Audio;   break;
        case 2: k = AIML::AssetKind::Shader;  break;
        case 3: k = AIML::AssetKind::Font;    break;
        case 4: k = AIML::AssetKind::Data;    break;
        case 5: k = AIML::AssetKind::Mesh;    break;
        default: return;
    }
    AIML::AssetScanner::instance().register_runtime_entry(k, stem, path);
}

extern "C" void aiml_asset_runtime_register_venv(int32_t kind_int, const char* stem, const char* project,
                                                 const char* rel, const char* path) {
    if (stem == nullptr || project == nullptr || rel == nullptr || path == nullptr) { return; }
    const char* const venv = std::getenv("AIML_VENV");
    if (venv != nullptr && *venv != 0) {
        const std::filesystem::path package = std::filesystem::path(venv) / "assets" / project;
        std::error_code ec;
        if (std::filesystem::is_directory(package, ec)) {
            aiml_asset_runtime_register(kind_int, stem, (package / rel).string().c_str());
            return;
        }
    }
    aiml_asset_runtime_register(kind_int, stem, path);
}

extern "C" const char* aiml_asset_read_data(const char* stem) {
    if (stem == nullptr) { return nullptr; }
    const char* const rel = AIML::AssetScanner::instance().lookup_abs_path(
        AIML::AssetKind::Data, stem);
    if (rel == nullptr) {
        LOG_ERROR(std::string("io.read_asset: stem '") + stem + "' not in data store");
        return nullptr;
    }
    std::ifstream ifs(rel);
    if (!ifs) { return nullptr; }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string s = ss.str();
    char* const buf = static_cast<char*>(aiml_xmalloc(s.size() + 1));
    aiml::rt::mem_copy(buf, s.data(), s.size());
    buf[s.size()] = '\0';
    return buf;
}
