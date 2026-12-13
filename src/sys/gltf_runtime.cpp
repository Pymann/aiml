/*
 * gltf_runtime.cpp — AIML gltf namespace runtime
 *
 * Backend: cgltf (single-header, MIT)  for parsing
 *          stb_image (single-header)    for image decoding
 *
 * All vertex-data accessors normalise to float32 / uint32 and return a
 * heap-allocated AimlGltfBuffer* that the caller (compiler stub) copies
 * into a stack-alloca via memcpy.
 */

#define CGLTF_IMPLEMENTATION
#include <array>
#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"
#include "../vendor/cgltf_third_party.h"

#define STB_IMAGE_IMPLEMENTATION
#include <stb/stb_image.h>

#include "gltf_runtime.h"
#include "gl_runtime.h"

#include <cstddef>
#include <cmath>
#include <mutex>
#include <vector>
#include "checked_alloc.h"


/* ── Internal helpers ────────────────────────────────────────────────────── */

namespace {
struct AimlGltfScene {
    cgltf_data* data;
    char*       error_msg;
};

/* Wrapper carrying an image pointer + owning scene for buffer resolution */
struct AimlGltfImageRef {
    cgltf_image* ptr;
    cgltf_data*  data;
};

/* Wrapper for gltf_texture (needs data for sampler lookup) */
struct AimlGltfTexRef {
    cgltf_texture* ptr;
    cgltf_data*    data;
};

/* Loaded scenes, for scene-local indices of raw material/texture pointers (spec/43_5 §3). */
static std::mutex             g_live_mu;
static std::vector<cgltf_data*> g_live;

static void live_add(cgltf_data* d) {
    std::lock_guard<std::mutex> lk(g_live_mu);
    g_live.push_back(d);
}
static void live_remove(const cgltf_data* d) {
    std::lock_guard<std::mutex> lk(g_live_mu);
    for (size_t i = 0; i < g_live.size(); ++i) {
        if (g_live[i] == d) { g_live.erase(g_live.begin() + static_cast<long>(i)); return; }
    }
}
template <typename T>
static int32_t live_index(const T* elem, T* cgltf_data::*arr, cgltf_size cgltf_data::*count) {
    int32_t ret_val{};
    bool ret_found = false;
    if (!elem) {
        ret_val = -1;
    } else {
        std::lock_guard<std::mutex> lk(g_live_mu);
        for (cgltf_data* d : g_live) {
            T* base = d->*arr;
            if (base && elem >= base && elem < base + d->*count) { ret_val = static_cast<int32_t>((elem - base)); ret_found = true; break; }
        }
        if (!ret_found) {
            ret_val = -1;
        }
    }
    return ret_val;
}

/* ── Buffer helpers ──────────────────────────────────────────────────────── */

static AimlGltfBuffer* make_buffer(uint32_t byte_count) {
    AimlGltfBuffer* const b = static_cast<AimlGltfBuffer*>(aiml_xmalloc(sizeof(AimlGltfBuffer)));
    b->data       = byte_count != 0 ? static_cast<uint8_t*>(aiml::rt::mem_alloc(byte_count)) : nullptr;
    b->size       = static_cast<int32_t>(byte_count);
    b->capacity   = static_cast<int32_t>(byte_count);
    b->read_idx   = 0;
    b->write_idx  = static_cast<int32_t>(byte_count);
    return b;
}

static AimlGltfBuffer* make_empty_buffer() {
    return make_buffer(0);
}

/* Fill an AimlGltfListRaw; realloc if needed */
static void list_push_ptr(AimlGltfListRaw* lst, void* ptr) {
    if (lst->size >= lst->capacity) {
        const int32_t new_cap = lst->capacity != 0 ? lst->capacity * 2 : 8;
        lst->data     = static_cast<void**>(aiml::rt::mem_resize(lst->data, static_cast<size_t>(new_cap) * sizeof(void*)));
        lst->capacity = new_cap;
    }
    lst->data[lst->size] = ptr; ++lst->size;
}

/* ── cgltf accessor → float buffer ──────────────────────────────────────── */

/*
 * Unpack a cgltf_accessor into a freshly malloc'd float array.
 * Always returns float32 regardless of source component type.
 * Returns NULL if accessor is NULL or has no data.
 */
static AimlGltfBuffer* accessor_to_float_buf(const cgltf_accessor* acc) {
    AimlGltfBuffer* ret_val{};
    if (acc == nullptr || acc->count == 0) {
        ret_val = make_empty_buffer();
    } else {

        const int32_t num_components = static_cast<int>(cgltf_num_components(acc->type));
        const uint32_t total     = static_cast<uint32_t>((acc->count * num_components));
        AimlGltfBuffer* const b  = make_buffer(total * sizeof(float));
        float32_t* dst         = reinterpret_cast<float*>(b->data);

        for (cgltf_size i = 0; i < acc->count; ++i) {
            if (!cgltf_accessor_read_float(acc, i, dst, static_cast<cgltf_size>(num_components))) {
                aiml::rt::mem_fill(dst, 0, static_cast<size_t>(num_components) * sizeof(float));   // unreadable element: zeros
            }
            dst = &dst[num_components];
        }
        ret_val = b;
    }
    return ret_val;
}

/* Unpack accessor → uint32 buffer (for indices; normalises u8/u16/u32). */
static AimlGltfBuffer* accessor_to_u32_buf(const cgltf_accessor* acc) {
    AimlGltfBuffer* ret_val{};
    if (acc == nullptr || acc->count == 0) {
        ret_val = make_empty_buffer();
    } else {

        const uint32_t total    = static_cast<uint32_t>(acc->count);
        AimlGltfBuffer* const b = make_buffer(total * sizeof(uint32_t));
        uint32_t* const dst     = reinterpret_cast<uint32_t*>(b->data);

        for (cgltf_size i = 0; i < acc->count; ++i) {
            uint32_t idx = 0;
            if (!cgltf_accessor_read_uint(acc, i, &idx, 1)) { idx = 0; }
            dst[i] = idx;
        }
        ret_val = b;
    }
    return ret_val;
}

/* Unpack accessor → uint16 buffer (for joint indices). */
static AimlGltfBuffer* accessor_to_u16_buf(const cgltf_accessor* acc) {
    AimlGltfBuffer* ret_val{};
    if (acc == nullptr || acc->count == 0) {
        ret_val = make_empty_buffer();
    } else {

        const int32_t num_comp      = static_cast<int>(cgltf_num_components(acc->type));
        const uint32_t total    = static_cast<uint32_t>((acc->count * num_comp));
        AimlGltfBuffer* const b = make_buffer(total * sizeof(uint16_t));
        uint16_t* const dst     = reinterpret_cast<uint16_t*>(b->data);

        for (cgltf_size i = 0; i < acc->count; ++i) {
            /* Read as uint (cgltf normalises) then truncate to u16 */
            std::array<uint32_t, 4> tmp = {};
            if (!cgltf_accessor_read_uint(acc, i, tmp.data(), static_cast<cgltf_size>(num_comp))) { aiml::rt::mem_fill(tmp.data(), 0, sizeof(tmp)); }
            for (int32_t c = 0; c < num_comp; ++c) {
                dst[i * num_comp + c] = static_cast<uint16_t>(tmp[c]);
            }
        }
        ret_val = b;
    }
    return ret_val;
}

/* ── find accessors by attribute name ───────────────────────────────────── */

static const cgltf_accessor* find_attr(const cgltf_primitive* prim,
                                       cgltf_attribute_type type, int32_t idx) {
    for (cgltf_size i = 0; i < prim->attributes_count; ++i) {
        auto& a = prim->attributes[i];
        if (a.type == type && a.index == idx) {
            return a.data;
        }
    }
    return nullptr;
}

/* ── Sampler constant → string ───────────────────────────────────────────── */

static const char* wrap_str(int32_t w) {
    switch (w) {
        case 33071: return "CLAMP_TO_EDGE";
        case 33648: return "MIRRORED_REPEAT";
        default:    return "REPEAT";
    }
}

static const char* filter_str(int32_t f) {
    switch (f) {
        case 9728: return "NEAREST";
        case 9729: return "LINEAR";
        case 9984: return "NEAREST_MIPMAP_NEAREST";
        case 9985: return "LINEAR_MIPMAP_NEAREST";
        case 9986: return "NEAREST_MIPMAP_LINEAR";
        case 9987: return "LINEAR_MIPMAP_LINEAR";
        default:   return "";   /* undefined: the viewer chooses (glTF 2.0 §5.26) */
    }
}

/* ── Node world matrix (TRS → 4x4 column-major) ─────────────────────────── */

static void mat4_identity(float32_t* m) {
    aiml::rt::mem_fill(m, 0, 16 * sizeof(float));
    m[0] = 1.F; m[5] = 1.F; m[10] = 1.F; m[15] = 1.F;
}

static void node_local_matrix(const cgltf_node* n, float32_t* m) {
    if (n->has_matrix) {
        aiml::rt::mem_copy(m, n->matrix, 16 * sizeof(float));
    } else {
        mat4_identity(m);
        /* Translation */
        if (n->has_translation) {
            m[12] = n->translation[0];
            m[13] = n->translation[1];
            m[14] = n->translation[2];
        }
        /* Rotation (quaternion → mat3 embedded in mat4) */
        if (n->has_rotation) {
            const float32_t x = n->rotation[0];
            const float32_t y = n->rotation[1];
            const float32_t z = n->rotation[2];
            const float32_t w = n->rotation[3];
            m[0]  = 1 - 2*(y*y + z*z);
            m[1]  =     2*(x*y + w*z);
            m[2]  =     2*(x*z - w*y);
            m[4]  =     2*(x*y - w*z);
            m[5]  = 1 - 2*(x*x + z*z);
            m[6]  =     2*(y*z + w*x);
            m[8]  =     2*(x*z + w*y);
            m[9]  =     2*(y*z - w*x);
            m[10] = 1 - 2*(x*x + y*y);
        }
        /* Scale */
        if (n->has_scale) {
            m[0]  *= n->scale[0];
            m[1]  *= n->scale[0];
            m[2]  *= n->scale[0];
            m[4]  *= n->scale[1];
            m[5]  *= n->scale[1];
            m[6]  *= n->scale[1];
            m[8]  *= n->scale[2];
            m[9]  *= n->scale[2];
            m[10] *= n->scale[2];
        }
    }
}
}  // namespace

/* ── Animation sampling ──────────────────────────────────────────────────── */

/* ────────────────────────────────────────────────────────────────────────── */
/* Public API                                                                 */
/* ────────────────────────────────────────────────────────────────────────── */

extern "C" {

/* ── Load / free ─────────────────────────────────────────────────────────── */

void* aiml_gltf_load(const char* path) {
    AimlGltfScene* const s = static_cast<AimlGltfScene*>(aiml_xcalloc(1, sizeof(AimlGltfScene)));

    cgltf_options opts = {};
    cgltf_result  rc   = cgltf_parse_file(&opts, path, &s->data);
    void* ret_val{};
    if (rc != cgltf_result_success) {
        char buf[256]{};
        aiml::rt::text_write(buf, sizeof(buf), "cgltf_parse_file failed: %d", static_cast<int>(rc));
        s->error_msg = aiml::rt::str_duplicate(buf);
        ret_val = s;
    } else {
        rc = cgltf_load_buffers(&opts, s->data, path);
        if (rc != cgltf_result_success) {
            char buf[256]{};
            aiml::rt::text_write(buf, sizeof(buf), "cgltf_load_buffers failed: %d", static_cast<int>(rc));
            s->error_msg = aiml::rt::str_duplicate(buf);
            cgltf_free(s->data);
            s->data = nullptr;
            ret_val = s;
        } else {
            live_add(s->data);
            ret_val = s;
        }
    }
    return ret_val;
}

int32_t aiml_gltf_scene_valid(void* scene) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    return (s != nullptr && s->data != nullptr && s->error_msg == nullptr) ? 1 : 0;
}

const char* aiml_gltf_scene_error(void* scene) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    return (s != nullptr && s->error_msg != nullptr) ? s->error_msg : "";
}

void aiml_gltf_scene_free(void* scene) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    if (s != nullptr) {
        if (s->data != nullptr) { live_remove(s->data); cgltf_free(s->data); }
        if (s->error_msg != nullptr) { aiml::rt::mem_release(s->error_msg); }
        aiml::rt::mem_release(s);
    }
}

/* ── Scene list fills ────────────────────────────────────────────────────── */

void aiml_gltf_scene_nodes_fill(void* scene, void* list_ptr) {
    auto* const s   = static_cast<AimlGltfScene*>(scene);
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    if (s != nullptr && !(s->data == nullptr)) {
        /* Use the first scene's root nodes if present, otherwise all nodes */
        if (s->data->scenes_count > 0) {
            auto& sc = s->data->scenes[0];
            for (cgltf_size i = 0; i < sc.nodes_count; ++i) {
                list_push_ptr(lst, sc.nodes[i]);
            }
        } else {
            for (cgltf_size i = 0; i < s->data->nodes_count; ++i) {
                list_push_ptr(lst, &s->data->nodes[i]);
            }
        }
    }
}

void aiml_gltf_scene_meshes_fill(void* scene, void* list_ptr) {
    auto* const s   = static_cast<AimlGltfScene*>(scene);
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    if (s != nullptr && !(s->data == nullptr)) {
        for (cgltf_size i = 0; i < s->data->meshes_count; ++i) {
            list_push_ptr(lst, &s->data->meshes[i]);
        }
    }
}

void aiml_gltf_scene_materials_fill(void* scene, void* list_ptr) {
    auto* const s   = static_cast<AimlGltfScene*>(scene);
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    if (s != nullptr && !(s->data == nullptr)) {
        for (cgltf_size i = 0; i < s->data->materials_count; ++i) {
            list_push_ptr(lst, &s->data->materials[i]);
        }
    }
}

void aiml_gltf_scene_animations_fill(void* scene, void* list_ptr) {
    auto* const s   = static_cast<AimlGltfScene*>(scene);
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    if (s != nullptr && !(s->data == nullptr)) {
        for (cgltf_size i = 0; i < s->data->animations_count; ++i) {
            list_push_ptr(lst, &s->data->animations[i]);
        }
    }
}

void aiml_gltf_scene_skins_fill(void* scene, void* list_ptr) {
    auto* const s   = static_cast<AimlGltfScene*>(scene);
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    if (s != nullptr && !(s->data == nullptr)) {
        for (cgltf_size i = 0; i < s->data->skins_count; ++i) {
            list_push_ptr(lst, &s->data->skins[i]);
        }
    }
}

void aiml_gltf_scene_images_fill(void* scene, void* list_ptr) {
    auto* const s   = static_cast<AimlGltfScene*>(scene);
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    if (s != nullptr && !(s->data == nullptr)) {
        for (cgltf_size i = 0; i < s->data->images_count; ++i) {
            AimlGltfImageRef* const ref = static_cast<AimlGltfImageRef*>(aiml_xmalloc(sizeof(AimlGltfImageRef)));
            ref->ptr  = &s->data->images[i];
            ref->data = s->data;
            list_push_ptr(lst, ref);
        }
    }
}

/* ── gltf_node ───────────────────────────────────────────────────────────── */

const char* aiml_gltf_node_name(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->name != nullptr) ? n->name : "";
}
float32_t aiml_gltf_node_translation_x(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_translation) ? n->translation[0] : 0.F;
}
float32_t aiml_gltf_node_translation_y(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_translation) ? n->translation[1] : 0.F;
}
float32_t aiml_gltf_node_translation_z(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_translation) ? n->translation[2] : 0.F;
}
float32_t aiml_gltf_node_rotation_x(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_rotation) ? n->rotation[0] : 0.F;
}
float32_t aiml_gltf_node_rotation_y(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_rotation) ? n->rotation[1] : 0.F;
}
float32_t aiml_gltf_node_rotation_z(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_rotation) ? n->rotation[2] : 0.F;
}
float32_t aiml_gltf_node_rotation_w(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_rotation) ? n->rotation[3] : 1.F;
}
float32_t aiml_gltf_node_scale_x(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_scale) ? n->scale[0] : 1.F;
}
float32_t aiml_gltf_node_scale_y(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_scale) ? n->scale[1] : 1.F;
}
float32_t aiml_gltf_node_scale_z(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return (n != nullptr && n->has_scale) ? n->scale[2] : 1.F;
}
void* aiml_gltf_node_mesh(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return n != nullptr ? n->mesh : nullptr;
}
void* aiml_gltf_node_skin(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    return n != nullptr ? n->skin : nullptr;
}
void aiml_gltf_node_children_fill(void* node, void* list_ptr) {
    auto* const n   = static_cast<cgltf_node*>(node);
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    if (n != nullptr) {
        for (cgltf_size i = 0; i < n->children_count; ++i) {
            list_push_ptr(lst, n->children[i]);
        }
    }
}
void* aiml_gltf_node_local_matrix(void* node) {
    auto* const n = static_cast<cgltf_node*>(node);
    void* ret_val{};
    if (n == nullptr) {
        ret_val = make_empty_buffer();
    } else {
        AimlGltfBuffer* const b = make_buffer(16 * sizeof(float));
        node_local_matrix(n, reinterpret_cast<float*>(b->data));
        ret_val = b;
    }
    return ret_val;
}
void* aiml_gltf_node_world_matrix(void* node) {
    /* We need the cgltf_data* for parent traversal — walk parent chain to root */
    auto* const n = static_cast<cgltf_node*>(node);
    void* ret_val{};
    if (n == nullptr) {
        ret_val = make_empty_buffer();
    } else {
        AimlGltfBuffer* const b = make_buffer(16 * sizeof(float));
        /* cgltf provides cgltf_node_transform_world if CGLTF_IMPLEMENTATION is defined */
        cgltf_node_transform_world(n, reinterpret_cast<float*>(b->data));
        ret_val = b;
    }
    return ret_val;
}

/* ── gltf_mesh ───────────────────────────────────────────────────────────── */

const char* aiml_gltf_mesh_name(void* mesh) {
    auto* const m = static_cast<cgltf_mesh*>(mesh);
    return (m != nullptr && m->name != nullptr) ? m->name : "";
}
int32_t aiml_gltf_mesh_primitive_count(void* mesh) {
    auto* const m = static_cast<cgltf_mesh*>(mesh);
    return m != nullptr ? static_cast<int32_t>(m->primitives_count) : 0;
}
int32_t aiml_gltf_scene_node_count(void* scene) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    return (s != nullptr && s->data != nullptr) ? static_cast<int32_t>(s->data->nodes_count) : 0;
}
int32_t aiml_gltf_scene_image_count(void* scene) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    return (s != nullptr && s->data != nullptr) ? static_cast<int32_t>(s->data->images_count) : 0;
}
void* aiml_gltf_scene_image_at(void* scene, int32_t index) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    void* ret_val = nullptr;
    if (s != nullptr && !(s->data == nullptr) && !(index < 0) && !(static_cast<cgltf_size>(index) >= s->data->images_count)) {
        AimlGltfImageRef* const ref = static_cast<AimlGltfImageRef*>(aiml::rt::mem_alloc(sizeof(AimlGltfImageRef)));
        if (ref != nullptr) {
            ref->ptr  = &s->data->images[index];
            ref->data = s->data;
            ret_val = ref;
        }
    }
    return ret_val;
}
void* aiml_gltf_scene_node_at(void* scene, int32_t index) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    void* ret_val = nullptr;
    if (s != nullptr && !(s->data == nullptr) && !(index < 0) && !(static_cast<cgltf_size>(index) >= s->data->nodes_count)) {
        ret_val = &s->data->nodes[index];
    }
    return ret_val;
}
void* aiml_gltf_mesh_primitive(void* mesh, int32_t idx) {
    auto* const m = static_cast<cgltf_mesh*>(mesh);
    void* ret_val = nullptr;
    if (m != nullptr && !(idx < 0) && !(static_cast<cgltf_size>(idx) >= m->primitives_count)) {
        ret_val = &m->primitives[idx];
    }
    return ret_val;
}

/* ── gltf_primitive ──────────────────────────────────────────────────────── */

void* aiml_gltf_prim_positions(void* prim) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return accessor_to_float_buf(p != nullptr ? find_attr(p, cgltf_attribute_type_position, 0) : nullptr);
}
void* aiml_gltf_prim_normals(void* prim) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return accessor_to_float_buf(p != nullptr ? find_attr(p, cgltf_attribute_type_normal, 0) : nullptr);
}
void* aiml_gltf_prim_tangents(void* prim) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return accessor_to_float_buf(p != nullptr ? find_attr(p, cgltf_attribute_type_tangent, 0) : nullptr);
}
void* aiml_gltf_prim_uvs(void* prim, int32_t set) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return accessor_to_float_buf(p != nullptr ? find_attr(p, cgltf_attribute_type_texcoord, set) : nullptr);
}
void* aiml_gltf_prim_colors(void* prim, int32_t set) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return accessor_to_float_buf(p != nullptr ? find_attr(p, cgltf_attribute_type_color, set) : nullptr);
}
void* aiml_gltf_prim_joints(void* prim, int32_t set) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return accessor_to_u16_buf(p != nullptr ? find_attr(p, cgltf_attribute_type_joints, set) : nullptr);
}
void* aiml_gltf_prim_weights(void* prim, int32_t set) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return accessor_to_float_buf(p != nullptr ? find_attr(p, cgltf_attribute_type_weights, set) : nullptr);
}
void* aiml_gltf_prim_indices(void* prim) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return accessor_to_u32_buf(p != nullptr ? p->indices : nullptr);
}
int32_t aiml_gltf_prim_vertex_count(void* prim) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    int32_t ret_val = 0;
    if (p != nullptr) {
        const cgltf_accessor* const pos = find_attr(p, cgltf_attribute_type_position, 0);
        ret_val = pos != nullptr ? static_cast<int32_t>(pos->count) : 0;
    }
    return ret_val;
}
int32_t aiml_gltf_prim_index_count(void* prim) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return (p != nullptr && p->indices != nullptr) ? static_cast<int32_t>(p->indices->count) : 0;
}
void* aiml_gltf_prim_material(void* prim) {
    auto* const p = static_cast<cgltf_primitive*>(prim);
    return p != nullptr ? p->material : nullptr;
}

/* ── gltf_material ───────────────────────────────────────────────────────── */

const char* aiml_gltf_mat_name(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->name != nullptr) ? m->name : "";
}
const char* aiml_gltf_mat_extras(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->extras.data != nullptr) ? m->extras.data : "";
}
float32_t aiml_gltf_mat_base_color_r(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->has_pbr_metallic_roughness)
        ? m->pbr_metallic_roughness.base_color_factor[0] : 1.F;
}
float32_t aiml_gltf_mat_base_color_g(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->has_pbr_metallic_roughness)
        ? m->pbr_metallic_roughness.base_color_factor[1] : 1.F;
}
float32_t aiml_gltf_mat_base_color_b(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->has_pbr_metallic_roughness)
        ? m->pbr_metallic_roughness.base_color_factor[2] : 1.F;
}
float32_t aiml_gltf_mat_base_color_a(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->has_pbr_metallic_roughness)
        ? m->pbr_metallic_roughness.base_color_factor[3] : 1.F;
}
float32_t aiml_gltf_mat_metallic(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->has_pbr_metallic_roughness)
        ? m->pbr_metallic_roughness.metallic_factor : 0.F;
}
float32_t aiml_gltf_mat_roughness(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->has_pbr_metallic_roughness)
        ? m->pbr_metallic_roughness.roughness_factor : 1.F;
}
float32_t aiml_gltf_mat_emissive_r(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return m != nullptr ? m->emissive_factor[0] : 0.F;
}
float32_t aiml_gltf_mat_emissive_g(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return m != nullptr ? m->emissive_factor[1] : 0.F;
}
float32_t aiml_gltf_mat_emissive_b(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return m != nullptr ? m->emissive_factor[2] : 0.F;
}

void* aiml_gltf_mat_base_color_texture(void* mat) {
    /* mat is cgltf_material*, but we need data* for tex ref creation.
     * We use a workaround: cgltf_material is owned by cgltf_data; traverse
     * parent pointer is not available. Return raw texture ptr for simplicity
     * — callers that need sampler info can still use it. */
    auto* const m = static_cast<cgltf_material*>(mat);
    void* ret_val = nullptr;
    if (m != nullptr && m->has_pbr_metallic_roughness) {
        ret_val = m->pbr_metallic_roughness.base_color_texture.texture;
    }
    return ret_val;
}
void* aiml_gltf_mat_normal_texture(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return m != nullptr ? m->normal_texture.texture : nullptr;
}
void* aiml_gltf_mat_metallic_roughness_texture(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    void* ret_val = nullptr;
    if (m != nullptr && m->has_pbr_metallic_roughness) {
        ret_val = m->pbr_metallic_roughness.metallic_roughness_texture.texture;
    }
    return ret_val;
}
void* aiml_gltf_mat_emissive_texture(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return m != nullptr ? m->emissive_texture.texture : nullptr;
}
void* aiml_gltf_mat_occlusion_texture(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return m != nullptr ? m->occlusion_texture.texture : nullptr;
}

const char* aiml_gltf_mat_alpha_mode(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    if (m == nullptr) { return "OPAQUE"; }
    switch (m->alpha_mode) {
        case cgltf_alpha_mode_mask:  return "MASK";
        case cgltf_alpha_mode_blend: return "BLEND";
        default:                     return "OPAQUE";
    }
}
float32_t aiml_gltf_mat_alpha_cutoff(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return m != nullptr ? m->alpha_cutoff : 0.5F;
}
int32_t aiml_gltf_mat_double_sided(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->double_sided) ? 1 : 0;
}

/* spec/43_5 §3: textureInfo of one material binding, not the shared cgltf_texture. */
static const cgltf_texture_view* mat_slot(void* mat, const char* slot) {
    auto* const m = static_cast<cgltf_material*>(mat);
    const cgltf_texture_view* ret_val = nullptr;
    if (m != nullptr && slot != nullptr) {
        const cgltf_texture_view* v = nullptr;
        if      (aiml::rt::str_compare(slot, "base_color") == 0)         { v = &m->pbr_metallic_roughness.base_color_texture; }
        else if (aiml::rt::str_compare(slot, "metallic_roughness") == 0) { v = &m->pbr_metallic_roughness.metallic_roughness_texture; }
        else if (aiml::rt::str_compare(slot, "normal") == 0)             { v = &m->normal_texture; }
        else if (aiml::rt::str_compare(slot, "occlusion") == 0)          { v = &m->occlusion_texture; }
        else if (aiml::rt::str_compare(slot, "emissive") == 0)           { v = &m->emissive_texture; }
        else { aiml::rt::err_print("gltf_material: unknown texture slot '%s'\n", slot); }
        ret_val = (v != nullptr && v->texture != nullptr) ? v : nullptr;
    }
    return ret_val;
}

int32_t aiml_gltf_mat_index(void* mat) {
    return live_index(static_cast<const cgltf_material*>(mat), &cgltf_data::materials, &cgltf_data::materials_count);
}
float32_t aiml_gltf_mat_normal_scale(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->normal_texture.texture != nullptr) ? m->normal_texture.scale : 1.0F;
}
float32_t aiml_gltf_mat_occlusion_strength(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->occlusion_texture.texture != nullptr) ? m->occlusion_texture.scale : 1.0F;
}
float32_t aiml_gltf_mat_emissive_strength(void* mat) {
    auto* const m = static_cast<cgltf_material*>(mat);
    return (m != nullptr && m->has_emissive_strength) ? m->emissive_strength.emissive_strength : 1.0F;
}
int32_t aiml_gltf_mat_texture_coord(void* mat, const char* slot) {
    const cgltf_texture_view* const v = mat_slot(mat, slot);
    return v != nullptr ? static_cast<int32_t>(v->texcoord) : -1;
}
int32_t aiml_gltf_mat_texture_has_transform(void* mat, const char* slot) {
    const cgltf_texture_view* const v = mat_slot(mat, slot);
    return (v != nullptr && v->has_transform) ? 1 : 0;
}

static void fill_names(char** names, cgltf_size n, void* list_ptr) {
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    for (cgltf_size i = 0; i < n; ++i) { list_push_ptr(lst, aiml_str_dup(names[i] != nullptr ? names[i] : "")); }
}
void aiml_gltf_scene_extensions_used_fill(void* scene, void* list_ptr) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    if (s != nullptr && s->data != nullptr) { fill_names(s->data->extensions_used, s->data->extensions_used_count, list_ptr); }
}
void aiml_gltf_scene_extensions_required_fill(void* scene, void* list_ptr) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    if (s != nullptr && s->data != nullptr) { fill_names(s->data->extensions_required, s->data->extensions_required_count, list_ptr); }
}
const char* aiml_gltf_scene_extras(void* scene) {
    auto* const s = static_cast<AimlGltfScene*>(scene);
    return (s != nullptr && s->data != nullptr && s->data->extras.data != nullptr) ? s->data->extras.data : "";
}

/* ── gltf_texture ────────────────────────────────────────────────────────── */

void* aiml_gltf_tex_image(void* tex) {
    /* tex = cgltf_texture* */
    auto* const t = static_cast<cgltf_texture*>(tex);
    void* ret_val = nullptr;
    if (t != nullptr && !(t->image == nullptr)) {
        AimlGltfImageRef* const ref = static_cast<AimlGltfImageRef*>(aiml_xmalloc(sizeof(AimlGltfImageRef)));
        ref->ptr  = t->image;
        ref->data = nullptr; /* No scene backref from texture path — decode from URI if needed */
        ret_val = ref;
    }
    return ret_val;
}

int32_t aiml_gltf_tex_image_index(void* tex) {
    auto* const t = static_cast<cgltf_texture*>(tex);
    return t != nullptr ? live_index(static_cast<const cgltf_image*>(t->image), &cgltf_data::images, &cgltf_data::images_count) : -1;
}

/* spec/61 Class 4: the handle block from tex.image() is released at owner drop (null-safe). */
void aiml_gltf_image_release(void* img) {
    aiml::rt::mem_release(img);
}

const char* aiml_gltf_tex_wrap_s(void* tex) {
    auto* const t = static_cast<cgltf_texture*>(tex);
    return (t != nullptr && t->sampler != nullptr) ? wrap_str(t->sampler->wrap_s) : "REPEAT";
}
const char* aiml_gltf_tex_wrap_t(void* tex) {
    auto* const t = static_cast<cgltf_texture*>(tex);
    return (t != nullptr && t->sampler != nullptr) ? wrap_str(t->sampler->wrap_t) : "REPEAT";
}
const char* aiml_gltf_tex_min_filter(void* tex) {
    auto* const t = static_cast<cgltf_texture*>(tex);
    return (t != nullptr && t->sampler != nullptr) ? filter_str(t->sampler->min_filter) : "";
}
const char* aiml_gltf_tex_mag_filter(void* tex) {
    auto* const t = static_cast<cgltf_texture*>(tex);
    return (t != nullptr && t->sampler != nullptr) ? filter_str(t->sampler->mag_filter) : "";
}

/* ── gltf_image ──────────────────────────────────────────────────────────── */

void* aiml_gltf_img_pixels_rgba(void* img) {
    auto* const ref = static_cast<AimlGltfImageRef*>(img);
    if (ref == nullptr || ref->ptr == nullptr) { return make_empty_buffer(); }

    cgltf_image* const ci = ref->ptr;

    /* Case 1: embedded buffer view */
    if (ci->buffer_view != nullptr && ci->buffer_view->buffer != nullptr &&
        ci->buffer_view->buffer->data != nullptr) {
        const uint8_t* const raw  = static_cast<const uint8_t*>(ci->buffer_view->buffer->data)
                              + ci->buffer_view->offset;
        const int32_t len             = static_cast<int>(ci->buffer_view->size);
        int32_t w = 0;
        int32_t h = 0;
        int32_t ch = 0;
        // glTF images are top-down.  Say so: stb's flip flag is global, and
        // whoever decoded last may have left it set (see gl_runtime).
        stbi_set_flip_vertically_on_load(0);
        stbi_uc* const px = stbi_load_from_memory(raw, len, &w, &h, &ch, 4);
        if (px == nullptr) { return make_empty_buffer(); }
        const uint32_t sz = static_cast<uint32_t>((w * h * 4));
        AimlGltfBuffer* const b = make_buffer(sz);
        aiml::rt::mem_copy(b->data, px, sz);
        stbi_image_free(px);
        return b;
    }

    /* Case 2: URI file path */
    if (ci->uri != nullptr) {
        int32_t w = 0;
        int32_t h = 0;
        int32_t ch = 0;
        stbi_set_flip_vertically_on_load(0);
        stbi_uc* const px = stbi_load(ci->uri, &w, &h, &ch, 4);
        if (px == nullptr) { return make_empty_buffer(); }
        const uint32_t sz = static_cast<uint32_t>((w * h * 4));
        AimlGltfBuffer* const b = make_buffer(sz);
        aiml::rt::mem_copy(b->data, px, sz);
        stbi_image_free(px);
        return b;
    }

    return make_empty_buffer();
}

int32_t aiml_gltf_img_width(void* img) {
    auto* const ref = static_cast<AimlGltfImageRef*>(img);
    int32_t ret_val{};
    if (ref == nullptr || ref->ptr == nullptr) {
        ret_val = 0;
    } else {
        cgltf_image* const ci = ref->ptr;
        if (ci->buffer_view != nullptr && ci->buffer_view->buffer != nullptr && ci->buffer_view->buffer->data != nullptr) {
            const uint8_t* const raw = static_cast<const uint8_t*>(ci->buffer_view->buffer->data)
                                 + ci->buffer_view->offset;
            int32_t w = 0;
            int32_t h = 0;
            int32_t ch = 0;
            ret_val = (stbi_info_from_memory(raw, static_cast<int>(ci->buffer_view->size), &w, &h, &ch) != 0) ? w : 0;
        } else {
            if (ci->uri != nullptr) {
                int32_t w = 0;
                int32_t h = 0;
                int32_t ch = 0;
                ret_val = (stbi_info(ci->uri, &w, &h, &ch) != 0) ? w : 0;
            } else {
                ret_val = 0;
            }
        }
    }
    return ret_val;
}

int32_t aiml_gltf_img_height(void* img) {
    auto* const ref = static_cast<AimlGltfImageRef*>(img);
    int32_t ret_val{};
    if (ref == nullptr || ref->ptr == nullptr) {
        ret_val = 0;
    } else {
        cgltf_image* const ci = ref->ptr;
        if (ci->buffer_view != nullptr && ci->buffer_view->buffer != nullptr && ci->buffer_view->buffer->data != nullptr) {
            const uint8_t* const raw = static_cast<const uint8_t*>(ci->buffer_view->buffer->data)
                                 + ci->buffer_view->offset;
            int32_t w = 0;
            int32_t h = 0;
            int32_t ch = 0;
            ret_val = (stbi_info_from_memory(raw, static_cast<int>(ci->buffer_view->size), &w, &h, &ch) != 0) ? h : 0;
        } else {
            if (ci->uri != nullptr) {
                int32_t w = 0;
                int32_t h = 0;
                int32_t ch = 0;
                ret_val = (stbi_info(ci->uri, &w, &h, &ch) != 0) ? h : 0;
            } else {
                ret_val = 0;
            }
        }
    }
    return ret_val;
}

void* aiml_gltf_img_to_gl_texture(void* img) {
    auto* const ref = static_cast<AimlGltfImageRef*>(img);
    void* ret_val = nullptr;
    if (ref != nullptr && !(ref->ptr == nullptr)) {

        cgltf_image* const ci = ref->ptr;
        int32_t w = 0;
        int32_t h = 0;
        int32_t ch = 0;
        stbi_uc* px = nullptr;

        // Top-down, like every glTF image -- not whatever the last decoder left
        // in stb's global flip flag.
        stbi_set_flip_vertically_on_load(0);
        if (ci->buffer_view != nullptr && ci->buffer_view->buffer != nullptr && ci->buffer_view->buffer->data != nullptr) {
            const uint8_t* const raw = static_cast<const uint8_t*>(ci->buffer_view->buffer->data)
                                 + ci->buffer_view->offset;
            px = stbi_load_from_memory(raw, static_cast<int>(ci->buffer_view->size), &w, &h, &ch, 4);
        } else if (ci->uri != nullptr) {
            px = stbi_load(ci->uri, &w, &h, &ch, 4);
        } else {
            // No other case.
        }

        if (px != nullptr) {
            void* const tex = aiml_gl_create_texture_raw(w, h, px);
            stbi_image_free(px);
            ret_val = tex;
        }
    }
    return ret_val;
}

/* ── gltf_animation ──────────────────────────────────────────────────────── */

const char* aiml_gltf_anim_name(void* anim) {
    auto* const a = static_cast<cgltf_animation*>(anim);
    return (a != nullptr && a->name != nullptr) ? a->name : "";
}

float32_t aiml_gltf_anim_duration(void* anim) {
    auto* const a = static_cast<cgltf_animation*>(anim);
    float32_t ret_val = 0.F;
    if (a != nullptr) {
        float32_t dur = 0.F;
        for (cgltf_size i = 0; i < a->samplers_count; ++i) {
            const cgltf_accessor* const inp = a->samplers[i].input;
            if (inp != nullptr && inp->count > 0) {
                float32_t t = 0.F;
                static_cast<void>(cgltf_accessor_read_float(inp, inp->count - 1, &t, 1));
                if (t > dur) { dur = t; }
            }
        }
        ret_val = dur;
    }
    return ret_val;
}

static const cgltf_animation_sampler* find_channel_sampler(
        const cgltf_animation* a, const cgltf_node* node,
        cgltf_animation_path_type path_type) {
    for (cgltf_size i = 0; i < a->channels_count; ++i) {
        auto& ch = a->channels[i];
        if (ch.target_node == node && ch.target_path == path_type && ch.sampler != nullptr) {
            return ch.sampler;
        }
    }
    return nullptr;
}

/* spec/43_1 §8: value of one animated property at t; false when the clip does not animate it. */
using GltfVec4 = std::array<float32_t, 4>;   /* x y z (w): translation, rotation or scale */

static bool anim_sample_vec(const cgltf_animation* a, const cgltf_node* n,
                            cgltf_animation_path_type path, float32_t t, GltfVec4& out) {
    const cgltf_animation_sampler* s = find_channel_sampler(a, n, path);
    if (s == nullptr || s->input == nullptr || s->output == nullptr || s->input->count == 0) { return false; }
    int32_t nc = static_cast<int>(cgltf_num_components(s->output->type));
    if (nc > 4) { nc = 4; }
    bool cubic = s->interpolation == cgltf_interpolation_type_cubic_spline;
    cgltf_size cnt = s->input->count;
    const cgltf_size have = cubic ? s->output->count / 3 : s->output->count;
    if (have < cnt) { cnt = have; }
    if (cnt == 0) { return false; }
    auto read_key = [&](cgltf_size k, float* dst) {
        if (!cgltf_accessor_read_float(s->output, cubic ? 3 * k + 1 : k, dst, static_cast<cgltf_size>(nc))) {
            aiml::rt::mem_fill(dst, 0, static_cast<size_t>(nc) * sizeof(float));
        }
    };
    float32_t t0 = 0.F;
    float32_t t1 = 0.F;
    static_cast<void>(cgltf_accessor_read_float(s->input, 0, &t0, 1));
    static_cast<void>(cgltf_accessor_read_float(s->input, cnt - 1, &t1, 1));
    if (cnt == 1 || t <= t0) { read_key(0, out.data()); return true; }
    if (t >= t1) { read_key(cnt - 1, out.data()); return true; }
    cgltf_size seg = 0;
    for (cgltf_size i = 0; i + 1 < cnt; ++i) {
        float32_t ta = 0.F;
        static_cast<void>(cgltf_accessor_read_float(s->input, i, &ta, 1));
        if (ta <= t) { seg = i; } else { break; }
    }
    float32_t ta = 0.F;
    float32_t tb = 0.F;
    static_cast<void>(cgltf_accessor_read_float(s->input, seg, &ta, 1));
    static_cast<void>(cgltf_accessor_read_float(s->input, seg + 1, &tb, 1));
    float32_t va[4] = {};
    float32_t vb[4] = {};
    read_key(seg, va);
    read_key(seg + 1, vb);
    if (s->interpolation == cgltf_interpolation_type_step) {
        aiml::rt::mem_copy(out.data(), va, sizeof(float) * static_cast<size_t>(nc));
        return true;
    }
    const float32_t f = (tb > ta) ? (t - ta) / (tb - ta) : 0.F;
    if (path == cgltf_animation_path_type_rotation && nc == 4) {
        float64_t dot = 0.0;
        for (int32_t c = 0; c < 4; ++c) { dot += static_cast<double>(va[c]) * vb[c]; }
        if (dot < 0.0) { for (int32_t c = 0; c < 4; ++c) { vb[c] = -vb[c]; } dot = -dot; }
        float64_t wa = 1.0 - f;
        float64_t wb = f;
        if (dot < 0.9995) {
            const float64_t th = acos(dot);
            const float64_t st = sin(th);
            wa = sin((1.0 - f) * th) / st;
            wb = sin(f * th) / st;
        }
        float64_t len = 0.0;
        float64_t q[4]{};
        for (int32_t c = 0; c < 4; ++c) { q[c] = wa * va[c] + wb * vb[c]; len += q[c] * q[c]; }
        len = len > 0.0 ? sqrt(len) : 1.0;
        for (int32_t c = 0; c < 4; ++c) { out[c] = static_cast<float>((q[c] / len)); }
        return true;
    }
    for (int32_t c = 0; c < nc; ++c) { out[c] = va[c] + f * (vb[c] - va[c]); }
    return true;
}

static void node_rest_vec(const cgltf_node* n, cgltf_animation_path_type path, GltfVec4& out) {
    float32_t zero[4] = {0.F, 0.F, 0.F, 1.F};
    float32_t one[3] = {1.F, 1.F, 1.F};
    if (path == cgltf_animation_path_type_translation) {
        aiml::rt::mem_copy(out.data(), n != nullptr && n->has_translation ? n->translation : zero, 3 * sizeof(float));
    }
    else if (path == cgltf_animation_path_type_rotation) {
        aiml::rt::mem_copy(out.data(), n != nullptr && n->has_rotation ? n->rotation : zero, 4 * sizeof(float));
    }
    else {
        aiml::rt::mem_copy(out.data(), n != nullptr && n->has_scale ? n->scale : one, 3 * sizeof(float));
    }
}

static float32_t anim_component(void* anim, void* node, cgltf_animation_path_type path,
                            int32_t comp, float32_t t) {
    GltfVec4 v = {0.F, 0.F, 0.F, 1.F};
    auto* const a = static_cast<cgltf_animation*>(anim); auto* const n = static_cast<cgltf_node*>(node);
    bool sampled = a != nullptr && n != nullptr;
    if (sampled) { sampled = anim_sample_vec(a, n, path, t, v); }
    if (!sampled) { node_rest_vec(n, path, v); }
    return v[comp];
}

float32_t aiml_gltf_anim_sample_translation_x(void* anim, void* node, float32_t t) {
    return anim_component(anim, node, cgltf_animation_path_type_translation, 0, t);
}
float32_t aiml_gltf_anim_sample_translation_y(void* anim, void* node, float32_t t) {
    return anim_component(anim, node, cgltf_animation_path_type_translation, 1, t);
}
float32_t aiml_gltf_anim_sample_translation_z(void* anim, void* node, float32_t t) {
    return anim_component(anim, node, cgltf_animation_path_type_translation, 2, t);
}
float32_t aiml_gltf_anim_sample_rotation_x(void* anim, void* node, float32_t t) {
    return anim_component(anim, node, cgltf_animation_path_type_rotation, 0, t);
}
float32_t aiml_gltf_anim_sample_rotation_y(void* anim, void* node, float32_t t) {
    return anim_component(anim, node, cgltf_animation_path_type_rotation, 1, t);
}
float32_t aiml_gltf_anim_sample_rotation_z(void* anim, void* node, float32_t t) {
    return anim_component(anim, node, cgltf_animation_path_type_rotation, 2, t);
}
float32_t aiml_gltf_anim_sample_rotation_w(void* anim, void* node, float32_t t) {
    return anim_component(anim, node, cgltf_animation_path_type_rotation, 3, t);
}

void* aiml_gltf_anim_sample_local_matrix(void* anim, void* node, float32_t t) {
    auto* const a = static_cast<cgltf_animation*>(anim); auto* const n = static_cast<cgltf_node*>(node);
    void* ret_val{};
    if (n == nullptr) {
        ret_val = make_empty_buffer();
    } else {
        AimlGltfBuffer* const b = make_buffer(16 * sizeof(float));
        cgltf_node tmp = *n;
        if (!n->has_matrix) {
            const cgltf_animation_path_type paths[3] = {cgltf_animation_path_type_translation,
                cgltf_animation_path_type_rotation, cgltf_animation_path_type_scale};
            float32_t* dst[3] = {tmp.translation, tmp.rotation, tmp.scale};
            for (int32_t k = 0; k < 3; ++k) {
                GltfVec4 v = {0.F, 0.F, 0.F, 1.F};
                bool sampled = a != nullptr;
                if (sampled) { sampled = anim_sample_vec(a, n, paths[k], t, v); }
                if (!sampled) { node_rest_vec(n, paths[k], v); }
                aiml::rt::mem_copy(dst[k], v.data(), (k == 1 ? 4 : 3) * sizeof(float));
            }
            tmp.has_translation = 1; tmp.has_rotation = 1; tmp.has_scale = 1;
        }
        node_local_matrix(&tmp, reinterpret_cast<float*>(b->data));
        ret_val = b;
    }
    return ret_val;
}

/* ── gltf_skin ───────────────────────────────────────────────────────────── */

int32_t aiml_gltf_skin_joint_count(void* skin) {
    auto* const s = static_cast<cgltf_skin*>(skin);
    return s != nullptr ? static_cast<int32_t>(s->joints_count) : 0;
}

void* aiml_gltf_skin_inverse_bind_matrices(void* skin) {
    auto* const s = static_cast<cgltf_skin*>(skin);
    return accessor_to_float_buf(s != nullptr ? s->inverse_bind_matrices : nullptr);
}

void aiml_gltf_skin_joints_fill(void* skin, void* list_ptr) {
    auto* const s   = static_cast<cgltf_skin*>(skin);
    auto* const lst = static_cast<AimlGltfListRaw*>(list_ptr);
    if (s != nullptr) {
        for (cgltf_size i = 0; i < s->joints_count; ++i) {
            list_push_ptr(lst, s->joints[i]);
        }
    }
}

/* ── prim.to_gl_mesh() ───────────────────────────────────────────────────── */

void* aiml_gltf_prim_to_gl_mesh(void* prim) {
    void* ret_val = nullptr;
    if (prim != nullptr) {
        /* Extract buffers (heap-allocated AimlGltfBuffer*) */
        void* const pos  = aiml_gltf_prim_positions(prim);
        void* const uvs  = aiml_gltf_prim_uvs(prim, 0);
        void* const norm = aiml_gltf_prim_normals(prim);
        void* const idx  = aiml_gltf_prim_indices(prim);

        void* const mesh = aiml_gl_create_mesh(pos, uvs, norm, idx);
        void* const tan  = aiml_gltf_prim_tangents(prim);
        if (mesh != nullptr && tan != nullptr) { aiml_gl_mesh_set_tangents(mesh, tan); }
        if (tan != nullptr)  { aiml::rt::mem_release((static_cast<AimlGltfBuffer*>(tan))->data);  aiml::rt::mem_release(tan); }
        void* const jnt = accessor_to_float_buf(find_attr(static_cast<cgltf_primitive*>(prim), cgltf_attribute_type_joints, 0));
        void* const wgt = accessor_to_float_buf(find_attr(static_cast<cgltf_primitive*>(prim), cgltf_attribute_type_weights, 0));
        if (mesh != nullptr && jnt != nullptr && wgt != nullptr) { aiml_gl_mesh_set_skin(mesh, jnt, wgt); }
        if (jnt != nullptr) { aiml::rt::mem_release((static_cast<AimlGltfBuffer*>(jnt))->data); aiml::rt::mem_release(jnt); }
        if (wgt != nullptr) { aiml::rt::mem_release((static_cast<AimlGltfBuffer*>(wgt))->data); aiml::rt::mem_release(wgt); }

        /* Free intermediate heap buffers — gl_create_mesh has already uploaded to GPU */
        if (pos != nullptr)  { aiml::rt::mem_release((static_cast<AimlGltfBuffer*>(pos))->data);  aiml::rt::mem_release(pos); }
        if (uvs != nullptr)  { aiml::rt::mem_release((static_cast<AimlGltfBuffer*>(uvs))->data);  aiml::rt::mem_release(uvs); }
        if (norm != nullptr) { aiml::rt::mem_release((static_cast<AimlGltfBuffer*>(norm))->data); aiml::rt::mem_release(norm); }
        if (idx != nullptr)  { aiml::rt::mem_release((static_cast<AimlGltfBuffer*>(idx))->data);  aiml::rt::mem_release(idx); }

        ret_val = mesh;
    }
    return ret_val;
}

} /* extern "C" */
