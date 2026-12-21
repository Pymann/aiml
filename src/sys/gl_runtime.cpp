/*
 * gl_runtime.cpp — AIML gl namespace implementation
 * Backend (Desktop): GLEW + Desktop GL 3.3 Core
 * Backend (Web):     Emscripten WebGL2 via <GLES3/gl3.h> (no extension loader)
 *
 * stb_image is provided by gltf_runtime.cpp (no STB_IMAGE_IMPLEMENTATION here)
 */

#include <array>
#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "gl_runtime.h"
#include "string_runtime.h"

#ifdef __EMSCRIPTEN__
/* WebGL2 ≈ OpenGL ES 3.0. Emscripten provides the GLES3 headers; symbols are
 * resolved at link time from the emscripten GL library — no glewInit needed. */
#  include <GLES3/gl3.h>
#  include <GLES2/gl2ext.h>
#  include <emscripten/html5_webgl.h>
#else
/* GLEW must be included BEFORE all other GL headers */
#  include <GL/glew.h>
#endif

/* stb_image: declarations only — the implementation lives in gltf_runtime.cpp,
 * in BOTH builds.
 *
 * Until 2026-10-15 the web build owned it here, on the grounds that cgltf
 * could not be compiled under emcc.  That is not true: gltf_runtime.cpp
 * compiles unchanged (measured), it just was not in the source list
 * of exodus-wasm-runtime.json.  Now that it is in there, these would be two
 * implementations — the linker promptly reported duplicate symbols. */
#include <stb/stb_image.h>

#include <cmath>
#include <cstdio>
#include <cstddef>
#include <unordered_map>
#include <string>
#include <vector>
#include <algorithm>
#include <new>
#include <limits>

/* WebP texture decode for gl.tex:
 *   Native — libwebp (WebPDecodeRGBA), like img_runtime; libwebp is linked.
 *   Web     — the browser (createImageBitmap) via aiml_art_decode_texture
 *             (art_runtime); libwebp is NOT linked under emcc. */
#ifndef __EMSCRIPTEN__
#include <webp/decode.h>
#endif
#include "checked_alloc.h"
#include "art_runtime.h"

/* ── Interne Struct-Definitionen ────────────────────────────────────────── */

/* Mirrors AIML buffer<T> layout: { i32 size(bytes), i32 cap, i32 ri, i32 wi, u8* data } */
namespace {
struct AimlGLRawBuf {
    int32_t  size;
    int32_t  capacity;
    int32_t  read_idx;
    int32_t  write_idx;
    uint8_t* data;
};

struct AimlGLBuffer {
    GLuint   id;
    GLenum   target;  /* GL_ARRAY_BUFFER or GL_ELEMENT_ARRAY_BUFFER */
    int32_t capacity = 0;
    // Only index buffers need a CPU shadow for checked indexed draws.
    std::vector<uint8_t> indices;
};

struct AimlGLAttrib {
    AimlGLBuffer* buffer = nullptr;
    int32_t components = 0;
    int32_t stride = 0;
    int32_t offset = 0;
    int32_t divisor = 0;
    bool integer = false;
};
struct AimlGLVao {
    GLuint   id;
    GLuint   vbo_id;
    GLuint   ibo_id;
    bool     has_ibo;
    std::vector<AimlGLAttrib> attributes;
    AimlGLBuffer* current_vbo = nullptr;
    AimlGLBuffer* index_buffer = nullptr;
};

// Non-owning lookup tables: entries are removed by the unique owner's delete.
// All operations run on the thread with the owning GL context current.
static std::vector<AimlGLVao*> gl_vaos;

static bool valid_upload(const AimlGLRawBuf* src) {
    return src != nullptr && src->size >= 0 && src->capacity >= src->size
        && (src->size == 0 || src->data != nullptr);
}

struct AimlGLShader {
    GLuint   prog;
    std::unordered_map<std::string, GLint> uniforms;
    GLint location(const char* name) {
        auto it = uniforms.find(name);
        if (it != uniforms.end()) { return it->second; }
        const GLint loc = glGetUniformLocation(prog, name);
        uniforms[name] = loc;
        return loc;
    }
};

struct AimlGLTexture {
    GLuint id;
    int32_t    width  = 0;
    int32_t    height = 0;
    int32_t    channels_unused = 0;   /* keeps ui_runtime's mirror layout */
    GLenum format = 0;            /* spec/43_5 §4; 0 = legacy path */
    int32_t    levels = 0;
    int32_t    owned = 1;             /* spec/43_2 §5.5: 1 owned, 0 runtime-held, 2 view of an attachment */
};

struct AimlGLFramebuffer {
    GLuint fbo;
    GLuint color_tex;
    GLuint depth_rbo;
    int32_t w;
    int32_t h;
    GLenum format = GL_RGBA8;
    bool   has_depth = true;
};

/* gl_mesh: VAO + up to 3 VBOs (pos, uv, normals) + IBO */
struct AimlGLMesh {
    GLuint vao;
    GLuint vbo_pos;
    GLuint vbo_uv;
    GLuint vbo_norm;   /* 0 if no normals */
    GLuint vbo_tan;    /* 0 if no tangents (attrib 3) */
    GLuint vbo_joint;  /* 0 if not skinned (attrib 4) */
    GLuint vbo_weight; /* 0 if not skinned (attrib 5) */
    GLuint ibo;
    int32_t index_count;
    std::array<GLuint, 4> vbo_extra;      /* set_attribute VBOs (locations 6..15), 0 = unused */
    std::array<int32_t, 4> extra_loc;
};

/* ── Hilfsfunktionen ────────────────────────────────────────────────────── */

/* WebGL fixes the kind of a buffer at the FIRST bind (spec/43_2 §3.2):
   an index buffer must be attached to GL_ELEMENT_ARRAY_BUFFER from the start,
   otherwise the browser rejects every later index binding with INVALID_OPERATION
   -- natively this goes unnoticed.  The index binding belongs to the bound
   VAO, which is why it is released for the duration of the upload. */
struct GlPufferZiel {
    GlPufferZiel(const GlPufferZiel&) = delete;
    GlPufferZiel& operator=(const GlPufferZiel&) = delete;
    GlPufferZiel(GlPufferZiel&&) = delete;
    GlPufferZiel& operator=(GlPufferZiel&&) = delete;
    GLenum ziel; GLint vorher = 0; GLint vao = 0; bool index;
    explicit GlPufferZiel(GLenum target) : index(target == GL_ELEMENT_ARRAY_BUFFER) {
        ziel = index ? GL_ELEMENT_ARRAY_BUFFER : GL_COPY_WRITE_BUFFER;
        if (index) {
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
            glBindVertexArray(0);
            glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &vorher);
        } else {
            glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &vorher);
        }
    }
    void binde(GLuint id) const { glBindBuffer(ziel, id); }
    ~GlPufferZiel() {
        glBindBuffer(ziel, static_cast<GLuint>(vorher));
        if (index) glBindVertexArray(static_cast<GLuint>(vao));
    }
};

static AimlGLBuffer* make_buffer(GLenum target, const AimlGLRawBuf* src, GLenum usage) {
    if (src != nullptr && !valid_upload(src)) { return nullptr; }
    auto* const b = new (std::nothrow) AimlGLBuffer();
    if (b == nullptr) { return nullptr; }
    b->target = target;
    b->capacity = src != nullptr ? src->size : 0;
    try {
        if (target == GL_ELEMENT_ARRAY_BUFFER && b->capacity != 0) {
            b->indices.assign(src->data, &src->data[b->capacity]);
        }
    } catch (const std::bad_alloc&) { delete b; return nullptr; }
    GlPufferZiel ziel(target);
    glGenBuffers(1, &b->id);
    ziel.binde(b->id);
    glBufferData(ziel.ziel, b->capacity, src != nullptr ? src->data : nullptr, usage);
    const bool ok = glGetError() == GL_NO_ERROR && b->id != 0;
    if (!ok) { glDeleteBuffers(1, &b->id); delete b; return nullptr; }
    return b;
}

static void upload_texture(GLuint id, int32_t w, int32_t h, const uint8_t* rgba) {
    glBindTexture(GL_TEXTURE_2D, id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
}

static char* read_file(const char* path) {
    FILE* const f = aiml::rt::file_open(path, "rb");
    char* ret_val{};
    if (f == nullptr) {
        ret_val = nullptr;
    } else {
        // ftell gives -1 on failure: buf[sz] would then write before the buffer.
        const intptr_t sz = (aiml::rt::file_seek(f, 0, SEEK_END) == 0) ? aiml::rt::file_tell(f) : -1;
        bool rewound = false;
        if (sz >= 0) { rewound = aiml::rt::file_seek(f, 0, SEEK_SET) == 0; }
        if (!rewound) {
            static_cast<void>(aiml::rt::file_close(f));
            ret_val = nullptr;
        } else {
            char* buf = static_cast<char*>(aiml::rt::mem_alloc(static_cast<size_t>(sz) + 1));
            if (buf != nullptr) {
                if (aiml::rt::file_read(buf, 1, static_cast<size_t>(sz), f) == static_cast<size_t>(sz)) { buf[sz] = '\0'; }
                else { aiml::rt::mem_release(buf); buf = nullptr; }
            }
            static_cast<void>(aiml::rt::file_close(f));
            ret_val = buf;
        }
    }
    return ret_val;
}

// spec/43_2 §4.1: the GLSL log of the last failed compile_shader/load_shader on this
// thread; empty after a success.  The builtin reads it right after the call and throws
// gl.ShaderError with it.  Until 2026-12-21 the log only went to stderr and the call
// returned null: the program ran on and drew black.
thread_local std::string g_shader_error;

static void note_shader_error(const char* what, const char* log, GLsizei len) {
    if (!g_shader_error.empty()) { g_shader_error += "\n"; }
    g_shader_error += what;
    if (log != nullptr && len > 0) { g_shader_error += ": "; g_shader_error.append(log, static_cast<size_t>(len)); }
    while (!g_shader_error.empty() && (g_shader_error.back() == '\n' || g_shader_error.back() == '\0')) {
        g_shader_error.pop_back();
    }
}

static GLuint compile_stage(GLenum type, const char* src) {
    const GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (ok == 0) {
        std::array<char, 1024> log{}; GLsizei len = 0;
        glGetShaderInfoLog(sh, sizeof(log), &len, log.data());
        aiml::rt::err_print("[aiml_gl] shader compile error: %.*s\n", static_cast<int>(len), log.data());
        note_shader_error(type == GL_VERTEX_SHADER ? "vertex shader compile error"
                                                   : "fragment shader compile error", log.data(), len);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}
}  // namespace

/* ── Initialisierung ────────────────────────────────────────────────────── */

void aiml_gl_init(void) {
#ifdef __EMSCRIPTEN__
    /* WebGL2: context already created by engine.create_window; no loader needed. */
#else
    glewExperimental = GL_TRUE;
    const GLenum err = glewInit();
    if (err != GLEW_OK) {
        aiml::rt::err_print("[aiml_gl] glewInit failed: %s\n", glewGetErrorString(err));
    }
    /* Consume spurious GL_INVALID_ENUM that GLEW generates on some drivers */
    static_cast<void>(glGetError());
#endif
}

/* ── Render-State ───────────────────────────────────────────────────────── */

void aiml_gl_viewport(int32_t x, int32_t y, int32_t w, int32_t h) {
    glViewport(x, y, w, h);
}

void aiml_gl_clear(float32_t r, float32_t g, float32_t b, float32_t a) {
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
}

void aiml_gl_clear_depth(void) {
    glClear(GL_DEPTH_BUFFER_BIT);
}

void aiml_gl_clear_all(float32_t r, float32_t g, float32_t b, float32_t a) {
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void aiml_gl_enable_depth_test(void)  { glEnable(GL_DEPTH_TEST); }
void aiml_gl_disable_depth_test(void) { glDisable(GL_DEPTH_TEST); }

void aiml_gl_enable_blend(void) {
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}
void aiml_gl_disable_blend(void)  { glDisable(GL_BLEND); }

void aiml_gl_enable_cull_face(void) { glEnable(GL_CULL_FACE); }
void aiml_gl_disable_cull_face(void) { glDisable(GL_CULL_FACE); }
void aiml_gl_cull_back(void)   { glCullFace(GL_BACK); }
void aiml_gl_cull_front(void)  { glCullFace(GL_FRONT); }

void aiml_gl_wireframe(int8_t on) {
#ifdef __EMSCRIPTEN__
    /* glPolygonMode is desktop-only; WebGL has no wireframe fill mode.
     * Callers can emulate via GL_LINES topology on the index buffer. */
    (void)on;
#else
    glPolygonMode(GL_FRONT_AND_BACK, on != 0 ? GL_LINE : GL_FILL);
#endif
}
void aiml_gl_polygon_offset(float32_t factor, float32_t units) { glPolygonOffset(factor, units); }
void aiml_gl_enable_polygon_offset_fill(void)  { glEnable(GL_POLYGON_OFFSET_FILL); }
void aiml_gl_disable_polygon_offset_fill(void) { glDisable(GL_POLYGON_OFFSET_FILL); }

/* ── Buffer ─────────────────────────────────────────────────────────────── */

void* aiml_gl_create_buffer(void* data_buf) {
    return make_buffer(GL_ARRAY_BUFFER, static_cast<AimlGLRawBuf*>(data_buf), GL_STATIC_DRAW);
}

void* aiml_gl_create_buffer_dynamic(void* data_buf) {
    return make_buffer(GL_ARRAY_BUFFER, static_cast<AimlGLRawBuf*>(data_buf), GL_DYNAMIC_DRAW);
}

void* aiml_gl_create_index_buffer(void* data_buf) {
    return make_buffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<AimlGLRawBuf*>(data_buf), GL_STATIC_DRAW);
}

int32_t aiml_gl_buffer_update_range(void* buf, int32_t offset, void* data_buf) {
    auto* const b = static_cast<AimlGLBuffer*>(buf);
    auto* const src = static_cast<AimlGLRawBuf*>(data_buf);
    if (b == nullptr || !valid_upload(src) || offset < 0 || offset > b->capacity
        || src->size > b->capacity - offset) { return 0; }
    if (src->size == 0) { return 1; }
    bool ok = false;
    {
        GlPufferZiel ziel(b->target);
        ziel.binde(b->id);
        glBufferSubData(ziel.ziel, offset, src->size, src->data);
        ok = glGetError() == GL_NO_ERROR;
    }
    if (ok && b->target == GL_ELEMENT_ARRAY_BUFFER) {
        aiml::rt::mem_copy(&b->indices.data()[offset], src->data, src->size);
    }
    return ok;
}

void aiml_gl_buffer_update(void* buf, void* data_buf) {
    // Legacy void signature retained; invalid/oversized writes are ignored.
    static_cast<void>(aiml_gl_buffer_update_range(buf, 0, data_buf));
}

int32_t aiml_gl_buffer_reserve_bytes(void* buf, int32_t capacity) {
    auto* const b = static_cast<AimlGLBuffer*>(buf);
    if (b == nullptr || capacity < 0) { return 0; }
    if (capacity <= b->capacity) { return 1; }
    std::vector<uint8_t> indices;
    try {
        if (b->target == GL_ELEMENT_ARRAY_BUFFER) {
            indices = b->indices;
            indices.resize(capacity, 0);
        }
    } catch (const std::bad_alloc&) { return 0; }
    GLint read = 0;
    GLint write = 0;
    GLint vao = 0;
    GLint array = 0;
    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &read);
    glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &write);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array);
    GLuint replacement = 0;
    glGenBuffers(1, &replacement);
    bool ok = false;
    {   // The replacement must be born with the kind of the original (§3.2).
        GlPufferZiel ziel(b->target);
        ziel.binde(replacement);
        glBufferData(ziel.ziel, capacity,
            indices.empty() ? nullptr : indices.data(), GL_DYNAMIC_DRAW);
        ok = glGetError() == GL_NO_ERROR && replacement != 0;
        /* The copy MUST happen inside this scope.  For a non-index buffer the
         * guard's target IS GL_COPY_WRITE_BUFFER, and its destructor restores
         * the previous binding -- which used to run one line too early, so the
         * copy below wrote into whatever had been bound before (usually 0) and
         * every grow of a non-empty vertex buffer failed with
         * GL_INVALID_OPERATION.  Index buffers skip the copy: they are
         * re-filled from b->indices above. */
        if (ok && b->capacity != 0 && b->target != GL_ELEMENT_ARRAY_BUFFER) {
            glBindBuffer(GL_COPY_READ_BUFFER, b->id);
            glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, b->capacity);
            ok = glGetError() == GL_NO_ERROR;
        }
    }
    if (!ok) {
        glBindBuffer(GL_COPY_READ_BUFFER, read);
        glBindBuffer(GL_COPY_WRITE_BUFFER, write);
        glDeleteBuffers(1, &replacement);
        return 0; // Existing storage and every VAO remain untouched.
    }
    const GLuint old = b->id;
    // Preserve logical buffer identity for every managed VAO referencing it.
    for (auto* v : gl_vaos) {
        bool used = v->current_vbo == b || v->index_buffer == b;
        for (const auto& a : v->attributes) { used = used || a.buffer == b; }
        if (!used) { continue; }
        glBindVertexArray(v->id);
        if (v->current_vbo == b) { v->vbo_id = replacement; }
        if (v->index_buffer == b) {
            v->ibo_id = replacement;
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, replacement);
        }
        for (size_t i = 0; i < v->attributes.size(); ++i) {
            auto& a = v->attributes[i];
            if (a.buffer != b) { continue; }
            glBindBuffer(GL_ARRAY_BUFFER, replacement);
            if (a.integer) glVertexAttribIPointer(i, a.components, GL_INT, a.stride,
                reinterpret_cast<const void*>(static_cast<intptr_t>(a.offset)));
            else glVertexAttribPointer(i, a.components, GL_FLOAT, GL_FALSE, a.stride,
                reinterpret_cast<const void*>(static_cast<intptr_t>(a.offset)));
        }
    }
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(array) == old ? replacement : array);
    glBindBuffer(GL_COPY_READ_BUFFER, static_cast<GLuint>(read) == old ? replacement : read);
    glBindBuffer(GL_COPY_WRITE_BUFFER, static_cast<GLuint>(write) == old ? replacement : write);
    b->id = replacement;
    b->capacity = capacity;
    b->indices.swap(indices);
    glDeleteBuffers(1, &old);
    return 1;
}

void aiml_gl_buffer_delete(void* buf) {
    if (buf != nullptr) {
        auto* const b = static_cast<AimlGLBuffer*>(buf);
        // VAOs borrow buffer bindings, never the C++ wrapper. Invalidate stale
        // metadata before GL can reuse an ID; checked draws then fail safely.
        for (auto* v : gl_vaos) {
            if (v->current_vbo == b) { v->current_vbo = nullptr; v->vbo_id = 0; }
            if (v->index_buffer == b) { v->index_buffer = nullptr; v->ibo_id = 0; v->has_ibo = false; }
            for (auto& a : v->attributes) { if (a.buffer == b) { a.buffer = nullptr; } }
        }
        glDeleteBuffers(1, &b->id);
        delete b;
    }
}

/* ── VAO ────────────────────────────────────────────────────────────────── */

void* aiml_gl_create_vao(void) {
    AimlGLVao* const v = new AimlGLVao();
    v->vbo_id = 0; v->ibo_id = 0; v->has_ibo = false;
    glGenVertexArrays(1, &v->id);
    GLint limit = 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &limit);
    v->attributes.resize(limit);
    gl_vaos.push_back(v);
    return v;
}

void aiml_gl_vao_bind_vbo(void* vao, void* vbo) {
    if (vao != nullptr && vbo != nullptr) {
        AimlGLVao*    const v = static_cast<AimlGLVao*>(vao);
        AimlGLBuffer* const b = static_cast<AimlGLBuffer*>(vbo);
        if (!(b->target != GL_ARRAY_BUFFER)) {
            v->current_vbo = b;
            v->vbo_id = b->id;
            glBindVertexArray(v->id);
            glBindBuffer(GL_ARRAY_BUFFER, b->id);
            /* Note: VAO remains bound so that subsequent attrib calls work */
        }
    }
}

void aiml_gl_vao_bind_ibo(void* vao, void* ibo) {
    if (vao != nullptr && ibo != nullptr) {
        AimlGLVao*    const v = static_cast<AimlGLVao*>(vao);
        AimlGLBuffer* const b = static_cast<AimlGLBuffer*>(ibo);
        if (!(b->target != GL_ELEMENT_ARRAY_BUFFER)) {
            v->index_buffer = b;
            v->ibo_id  = b->id;
            v->has_ibo = true;
            glBindVertexArray(v->id);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b->id);
        }
    }
}

void aiml_gl_vao_attrib(void* vao, int32_t idx, int32_t components,
                         int32_t stride, int32_t offset) {
    if (vao == nullptr) { return; }
    AimlGLVao* const v = static_cast<AimlGLVao*>(vao);
    if (idx < 0 || static_cast<size_t>(idx) >= v->attributes.size()
        || components < 1 || components > 4 || stride < 0 || offset < 0 || v->vbo_id == 0) { return; }
    auto& a = v->attributes[idx];
    a.buffer = v->current_vbo; a.components = components; a.stride = stride;
    a.offset = offset; a.integer = false;
    glBindVertexArray(v->id);
    glBindBuffer(GL_ARRAY_BUFFER, v->vbo_id);
    glVertexAttribPointer(static_cast<GLuint>(idx), components, GL_FLOAT, GL_FALSE,
                          stride, reinterpret_cast<const void*>(static_cast<intptr_t>(offset)));
    glEnableVertexAttribArray(static_cast<GLuint>(idx));
}

void aiml_gl_vao_attrib_i(void* vao, int32_t idx, int32_t components,
                           int32_t stride, int32_t offset) {
    if (vao == nullptr) { return; }
    AimlGLVao* const v = static_cast<AimlGLVao*>(vao);
    if (idx < 0 || static_cast<size_t>(idx) >= v->attributes.size()
        || components < 1 || components > 4 || stride < 0 || offset < 0 || v->vbo_id == 0) { return; }
    auto& a = v->attributes[idx];
    a.buffer = v->current_vbo; a.components = components; a.stride = stride;
    a.offset = offset; a.integer = true;
    glBindVertexArray(v->id);
    glBindBuffer(GL_ARRAY_BUFFER, v->vbo_id);
    glVertexAttribIPointer(static_cast<GLuint>(idx), components, GL_INT,
                           stride, reinterpret_cast<const void*>(static_cast<intptr_t>(offset)));
    glEnableVertexAttribArray(static_cast<GLuint>(idx));
}

int32_t aiml_gl_vao_attrib_divisor(void* vao, int32_t location, int32_t divisor) {
    auto* const v = static_cast<AimlGLVao*>(vao);
    if (v == nullptr || location < 0 || static_cast<size_t>(location) >= v->attributes.size()
        || divisor < 0) { return 0; }
    GLint previous = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previous);
    glBindVertexArray(v->id);
    glVertexAttribDivisor(location, divisor);
    const bool ok = glGetError() == GL_NO_ERROR;
    glBindVertexArray(previous);
    if (ok) { v->attributes[location].divisor = divisor; }
    return ok;
}

void aiml_gl_vao_delete(void* vao) {
    if (vao != nullptr) {
        AimlGLVao* const v = static_cast<AimlGLVao*>(vao);
        gl_vaos.erase(std::remove(gl_vaos.begin(), gl_vaos.end(), v), gl_vaos.end());
        glDeleteVertexArrays(1, &v->id);
        delete v;
    }
}

/* ── Shader ─────────────────────────────────────────────────────────────── */

int8_t aiml_gl_shader_failed(void) { return g_shader_error.empty() ? 0 : 1; }

char* aiml_gl_shader_error(void) { return aiml_str_dup(g_shader_error.c_str()); }

void* aiml_gl_compile_shader(const char* vert_src, const char* frag_src) {
    g_shader_error.clear();
    const GLuint vs = compile_stage(GL_VERTEX_SHADER,   vert_src != nullptr ? vert_src : "");
    const GLuint fs = compile_stage(GL_FRAGMENT_SHADER, frag_src != nullptr ? frag_src : "");
    void* ret_val{};
    if (vs == 0 || fs == 0) {
        glDeleteShader(vs); glDeleteShader(fs);
        ret_val = nullptr;
    } else {

        const GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);

        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (ok == 0) {
            std::array<char, 1024> log{}; GLsizei len = 0;
            glGetProgramInfoLog(prog, sizeof(log), &len, log.data());
            aiml::rt::err_print("[aiml_gl] shader link error: %.*s\n", static_cast<int>(len), log.data());
            note_shader_error("shader link error", log.data(), len);
            glDeleteProgram(prog);
            ret_val = nullptr;
        } else {

            AimlGLShader* const s = new AimlGLShader();
            s->prog = prog;
            ret_val = s;
        }
    }
    return ret_val;
}

void* aiml_gl_load_shader(const char* vert_path, const char* frag_path) {
    char* const vs = read_file(vert_path);
    char* const fs = read_file(frag_path);
    void* ret_val{};
    if (vs == nullptr || fs == nullptr) {
        aiml::rt::mem_release(vs); aiml::rt::mem_release(fs);
        aiml::rt::err_print("[aiml_gl] load_shader: cannot open %s or %s\n", vert_path, frag_path);
        g_shader_error = std::string("load_shader: cannot open ") + (vs == nullptr ? (vert_path != nullptr ? vert_path : "(null)")
                                                                                  : (frag_path != nullptr ? frag_path : "(null)"));
        ret_val = nullptr;
    } else {
        void* const sh = aiml_gl_compile_shader(vs, fs);
        aiml::rt::mem_release(vs); aiml::rt::mem_release(fs);
        ret_val = sh;
    }
    return ret_val;
}

void aiml_gl_shader_use(void* shader) {
    if (shader != nullptr) {
        glUseProgram((static_cast<AimlGLShader*>(shader))->prog);
    }
}

void aiml_gl_shader_uniform_f32(void* shader, const char* name, float32_t v) {
    if (shader != nullptr) {
        glUniform1f((static_cast<AimlGLShader*>(shader))->location(name), v);
    }
}

/* spec/43_2 §5.4a: where a name actually landed in the LINKED program.  Without
   this a wrong binding is invisible: setting a uniform that the program does not
   have is a silent no-op, and an attribute the mesh fills but the shader reads
   from another slot draws nothing at all.  -1 = not in the program (or optimised
   out), -2 = no shader/name given. */
int32_t aiml_gl_shader_uniform_location(void* shader, const char* name) {
    int32_t ret_val = -2;
    if (shader != nullptr && name != nullptr) {
        ret_val = static_cast<int32_t>((static_cast<AimlGLShader*>(shader))->location(name));
    }
    return ret_val;
}

int32_t aiml_gl_shader_attrib_location(void* shader, const char* name) {
    int32_t ret_val = -2;
    if (shader != nullptr && name != nullptr) {
        ret_val = static_cast<int32_t>(glGetAttribLocation((static_cast<AimlGLShader*>(shader))->prog, name));
    }
    return ret_val;
}

void aiml_gl_shader_uniform_i32(void* shader, const char* name, int32_t v) {
    if (shader != nullptr) {
        glUniform1i((static_cast<AimlGLShader*>(shader))->location(name), v);
    }
}

void aiml_gl_shader_uniform_vec2(void* shader, const char* name, const float32_t* v) {
    if (shader != nullptr && v != nullptr) {
        glUniform2fv((static_cast<AimlGLShader*>(shader))->location(name), 1, v);
    }
}

void aiml_gl_shader_uniform_vec3(void* shader, const char* name, const float32_t* v) {
    if (shader != nullptr && v != nullptr) {
        glUniform3fv((static_cast<AimlGLShader*>(shader))->location(name), 1, v);
    }
}

void aiml_gl_shader_uniform_vec4(void* shader, const char* name, const float32_t* v) {
    if (shader != nullptr && v != nullptr) {
        glUniform4fv((static_cast<AimlGLShader*>(shader))->location(name), 1, v);
    }
}

void aiml_gl_shader_uniform_mat4(void* shader, const char* name, const float32_t* m) {
    if (shader != nullptr && m != nullptr) {
        glUniformMatrix4fv((static_cast<AimlGLShader*>(shader))->location(name), 1, GL_FALSE, m);
    }
}

void aiml_gl_shader_uniform_mat4_array(void* shader, const char* name,
                                        void* buf, int32_t count) {
    if (shader == nullptr || count == 0) { return; }
    AimlGLRawBuf* const b = static_cast<AimlGLRawBuf*>(buf);
    if (count < 0 || b == nullptr || b->data == nullptr || static_cast<int64_t>(b->size) < static_cast<int64_t>(count) * 16 * static_cast<int64_t>(sizeof(float))) {
        aiml::rt::err_print("[aiml_gl] uniform_mat4_array '%s': buffer too short for %d\n", name != nullptr ? name : "", count);
        return;
    }
    glUniformMatrix4fv((static_cast<AimlGLShader*>(shader))->location(name),
                       count, GL_FALSE, reinterpret_cast<const float*>(b->data));
}

void aiml_gl_shader_delete(void* shader) {
    if (shader != nullptr) {
        AimlGLShader* const s = static_cast<AimlGLShader*>(shader);
        glDeleteProgram(s->prog);
        delete s;
    }
}

/* ── Textur ─────────────────────────────────────────────────────────────── */

// Headless detection: native uses glfwGetCurrentContext; WASM is always in a
// browser GL context (no GLFW), so just always upload.
#ifndef AIML_WASM_BUILD
extern "C" void* glfwGetCurrentContext(void);
extern "C" void  glfwGetFramebufferSize(void* win, int32_t* w, int32_t* h);
static inline bool aiml_gl_has_context() { return glfwGetCurrentContext() != nullptr; }
#else
static inline bool aiml_gl_has_context() { return true; }
#endif

// Managed asset cache backend: all calls are made only on its owning
// thread with the captured render context current.
uint64_t aiml_gl_cache_context() {
#ifdef __EMSCRIPTEN__
    return static_cast<uint64_t>(emscripten_webgl_get_current_context());
#elif !defined(AIML_WASM_BUILD)
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(glfwGetCurrentContext()));
#else
    return 0;
#endif
}

int64_t aiml_gl_cache_texture_bytes(void* tex) {
    if (tex == nullptr) { return 0; }
    const auto* const texture = static_cast<const AimlGLTexture*>(tex);
    if (texture->width <= 0 || texture->height <= 0) { return 0; }
    // File loaders upload RGBA8 and may generate the full mip chain.
    // Count the full chain as a conservative estimate, not driver memory.
    int64_t width = texture->width;
    int64_t height = texture->height;
    int64_t total = 0;
    while (true) {
        if (width > (std::numeric_limits<int64_t>::max() - total) / height / 4) { return 0; }
        total += width * height * 4;
        if (width == 1 && height == 1) { break; }
        width = std::max<int64_t>(1, width / 2);
        height = std::max<int64_t>(1, height / 2);
    }
    return total;
}

void aiml_gl_cache_texture_destroy(void* tex) {
    if (tex == nullptr) { return; }
    auto* const texture = static_cast<AimlGLTexture*>(tex);
    // Headless load creates a CPU-only object with id 0.
    if (texture->id != 0) { glDeleteTextures(1, &texture->id); }
    delete texture;
}

void* aiml_gl_load_texture(const char* path) {
    if (path == nullptr) { return nullptr; }
    // Read the whole file into memory — that way EVERY codec can decode the same bytes
    // (stb cannot do WebP; hence format-detecting instead of stbi_load(path)).
    FILE* const fp = aiml::rt::file_open(path, "rb");
    if (fp == nullptr) { aiml::rt::err_print("[aiml_gl] load_texture: cannot open %s\n", path); return nullptr; }
    const intptr_t flen = (aiml::rt::file_seek(fp, 0, SEEK_END) == 0) ? aiml::rt::file_tell(fp) : -1;
    bool rewound = false;
    if (flen > 0) { rewound = aiml::rt::file_seek(fp, 0, SEEK_SET) == 0; }
    if (!rewound) { static_cast<void>(aiml::rt::file_close(fp)); aiml::rt::err_print("[aiml_gl] load_texture: empty %s\n", path); return nullptr; }
    std::vector<uint8_t> bytes(static_cast<size_t>(flen));
    const size_t rd = aiml::rt::file_read(bytes.data(), 1, static_cast<size_t>(flen), fp);
    static_cast<void>(aiml::rt::file_close(fp));
    if (rd != static_cast<size_t>(flen)) { aiml::rt::err_print("[aiml_gl] load_texture: read failed %s\n", path); return nullptr; }

    const bool is_webp = (flen >= 12 &&
        aiml::rt::mem_compare(bytes.data(), "RIFF", 4) == 0 &&
        aiml::rt::mem_compare(&bytes.data()[8], "WEBP", 4) == 0);

#ifdef __EMSCRIPTEN__
    // Web: decode via the browser (createImageBitmap; PNG/JPG/WebP) — the same
    // proven path as the card art, incl. FLIP_Y to the engine convention.
    struct EncBuf { int32_t size, cap, rIdx, wIdx; char* data; } eb;
    eb.data = (char*)bytes.data();
    eb.size = (int32_t)flen; eb.cap = (int32_t)flen; eb.rIdx = 0; eb.wIdx = (int32_t)flen;
    void* t = aiml_art_decode_texture(&eb);   // AimlArtTex* is layout-identical to AimlGLTexture*
    if (!t) { aiml::rt::file_print(stderr, "[aiml_gl] load_texture: browser decode failed %s\n", path); return nullptr; }
    // Align the gl.tex convention with the native upload_texture: REPEAT (otherwise
    // tiling textures like the lobby background/frame do NOT tile) + mipmaps.
    // aiml_art_decode_texture sets CLAMP_TO_EDGE (correct for card art) — override
    // it here.
    glBindTexture(GL_TEXTURE_2D, ((AimlGLTexture*)t)->id);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    return t;
#else
    int32_t w = 0;
    int32_t h = 0;
    uint8_t* px = nullptr;
    if (is_webp) {
        px = WebPDecodeRGBA(bytes.data(), static_cast<size_t>(flen), &w, &h);   // top-down
        if (px != nullptr) {  // flip to bottom-up (engine convention like stbi flip-on-load)
            const int32_t stride = w * 4;
            for (int32_t y = 0; y < h / 2; ++y) {
                uint8_t* const a = &px[static_cast<size_t>(y) * stride];
                uint8_t* const b = &px[static_cast<size_t>((h - 1 - y)) * stride];
                for (int32_t x = 0; x < stride; ++x) { const uint8_t tmp = a[x]; a[x] = b[x]; b[x] = tmp; }
            }
        }
    } else {
        // stb's flip flag is GLOBAL and sticky.  Setting it here and leaving
        // it set made every image decoded afterwards come out upside down --
        // most visibly the images embedded in a GLB (gltf_runtime), whose
        // materials then sampled the wrong part of their atlas: a scene
        // loaded after any gl.tex() call rendered with scrambled textures
        // (reproduced 2026-11-13 in datacreatures; native only -- the web
        // path decodes in the browser).  Set it for OUR call, then put it
        // back; every other call site states what it wants.
        stbi_set_flip_vertically_on_load(1);
        int32_t ch = 0;
        px = stbi_load_from_memory(bytes.data(), static_cast<int>(flen), &w, &h, &ch, 4);
        stbi_set_flip_vertically_on_load(0);
    }
    if (px == nullptr) { aiml::rt::err_print("[aiml_gl] load_texture: cannot decode %s\n", path); return nullptr; }
    AimlGLTexture* const t = new AimlGLTexture();
    if (aiml_gl_has_context()) {
        glGenTextures(1, &t->id);
        upload_texture(t->id, w, h, px);
    } else {
        t->id = 0;
    }
    t->width  = w;
    t->height = h;
    if (is_webp) { WebPFree(px); } else { stbi_image_free(px); }
    return t;
#endif
}

void* aiml_gl_create_texture(int32_t w, int32_t h, void* px_buf) {
    AimlGLTexture*  const t   = new AimlGLTexture();
    t->width = w; t->height = h;
    glGenTextures(1, &t->id);
    if (px_buf != nullptr) {
        AimlGLRawBuf* const b = static_cast<AimlGLRawBuf*>(px_buf);
        upload_texture(t->id, w, h, b->data);
    } else {
        glBindTexture(GL_TEXTURE_2D, t->id);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    return t;
}

void* aiml_gl_create_texture_raw(int32_t w, int32_t h, const uint8_t* rgba) {
    AimlGLTexture* const t = new AimlGLTexture();
    glGenTextures(1, &t->id);
    upload_texture(t->id, w, h, rgba);
    return t;
}

void aiml_gl_texture_set_wrap(void* tex, int32_t wrap_s, int32_t wrap_t) {
    if (tex != nullptr) {
        glBindTexture(GL_TEXTURE_2D, (static_cast<AimlGLTexture*>(tex))->id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLenum>(wrap_s));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLenum>(wrap_t));
        glBindTexture(GL_TEXTURE_2D, 0);
    }
}

void aiml_gl_texture_set_filter(void* tex, int32_t min_filter, int32_t mag_filter) {
    if (tex != nullptr) {
        glBindTexture(GL_TEXTURE_2D, (static_cast<AimlGLTexture*>(tex))->id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLenum>(min_filter));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLenum>(mag_filter));
        glBindTexture(GL_TEXTURE_2D, 0);
    }
}

void aiml_gl_texture_gen_mipmaps(void* tex) {
    if (tex != nullptr) {
        glBindTexture(GL_TEXTURE_2D, (static_cast<AimlGLTexture*>(tex))->id);
        glGenerateMipmap(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
}

void aiml_gl_texture_delete(void* tex) {
    if (tex != nullptr) {
        AimlGLTexture* const t = static_cast<AimlGLTexture*>(tex);
        glDeleteTextures(1, &t->id);
        delete t;
    }
}

/* spec/43_2 §5.5: owner drop / tex.delete(): deletes an owned texture, frees only a view block,
 * leaves a runtime-held texture alone. */
void aiml_gl_texture_release(void* tex) {
    if (tex != nullptr) {
        AimlGLTexture* const t = static_cast<AimlGLTexture*>(tex);
        if (!(t->owned == 0)) {
            if (t->owned == 1) { glDeleteTextures(1, &t->id); }
            delete t;
        }
    }
}

/* The runtime (asset cache, preview) keeps the texture; the program's drop no longer deletes it. */
void aiml_gl_texture_disown(void* tex) {
    if (tex != nullptr && (static_cast<AimlGLTexture*>(tex))->owned == 1) { (static_cast<AimlGLTexture*>(tex))->owned = 0; }
}

void aiml_gl_bind_texture(void* tex, int32_t slot) {
    if (tex != nullptr) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(slot));
        glBindTexture(GL_TEXTURE_2D, (static_cast<AimlGLTexture*>(tex))->id);
    }
}

/* ── Draw calls ─────────────────────────────────────────────────────────── */

void aiml_gl_draw_arrays(void* vao, int32_t count) {
    if (vao != nullptr) {
        glBindVertexArray((static_cast<AimlGLVao*>(vao))->id);
        glDrawArrays(GL_TRIANGLES, 0, count);
    }
}

void aiml_gl_draw_elements(void* vao, int32_t count) {
    if (vao != nullptr) {
        glBindVertexArray((static_cast<AimlGLVao*>(vao))->id);
        glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_INT, nullptr);
    }
}

int32_t aiml_gl_draw_elements_instanced(void* vao, int32_t count, int32_t instances) {
    if (count < 0 || instances < 0) { return 0; }
    if (count == 0 || instances == 0) { return 1; }
    auto* const v = static_cast<AimlGLVao*>(vao);
    if (v == nullptr || !v->has_ibo) { return 0; }
    auto* const ib = v->index_buffer;
    if (ib == nullptr || static_cast<uint64_t>(count) * 4 > ib->indices.size()) { return 0; }
    uint32_t maximum = 0;
    for (int32_t i = 0; i < count; ++i) {
        uint32_t index{};
        aiml::rt::mem_copy(&index, &ib->indices.data()[static_cast<size_t>(i) * 4], 4);
        maximum = std::max(maximum, index);
    }
    for (const auto& a : v->attributes) {
        if (a.components == 0) { continue; } // Disabled attribute uses GL's constant value.
        auto* const vb = a.buffer;
        if (vb == nullptr) { return 0; }
        const uint64_t last = a.divisor != 0 ? static_cast<uint64_t>(instances - 1) / a.divisor : maximum;
        const uint64_t width = static_cast<uint64_t>(a.components) * 4;
        const uint64_t stride = a.stride != 0 ? a.stride : width;
        if (static_cast<uint64_t>(a.offset) + last * stride + width > static_cast<uint64_t>(vb->capacity)) { return 0; }
    }
    glBindVertexArray(v->id);
    glDrawElementsInstanced(GL_TRIANGLES, count, GL_UNSIGNED_INT, nullptr, instances);
    return glGetError() == GL_NO_ERROR;
}

void aiml_gl_draw_lines(void* vao, int32_t count) {
    if (vao != nullptr) {
        glBindVertexArray((static_cast<AimlGLVao*>(vao))->id);
        glDrawElements(GL_LINES, count, GL_UNSIGNED_INT, nullptr);
    }
}

void aiml_gl_draw_arrays_mode(void* vao, int32_t mode, int32_t count) {
    if (vao != nullptr) {
        glBindVertexArray((static_cast<AimlGLVao*>(vao))->id);
        glDrawArrays(static_cast<GLenum>(mode), 0, count);
    }
}

/* ── Framebuffer ────────────────────────────────────────────────────────── */

void* aiml_gl_create_framebuffer(int32_t w, int32_t h) {
    AimlGLFramebuffer* const fb = new AimlGLFramebuffer();
    fb->w = w; fb->h = h;

    /* Color attachment texture */
    glGenTextures(1, &fb->color_tex);
    glBindTexture(GL_TEXTURE_2D, fb->color_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, 0);

    /* Depth renderbuffer */
    glGenRenderbuffers(1, &fb->depth_rbo);
    glBindRenderbuffer(GL_RENDERBUFFER, fb->depth_rbo);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);

    /* FBO */
    glGenFramebuffers(1, &fb->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fb->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, fb->color_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                              GL_RENDERBUFFER, fb->depth_rbo);

    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        aiml::rt::err_print("[aiml_gl] framebuffer incomplete: 0x%x\n", status);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return fb;
}

void aiml_gl_bind_framebuffer(void* fbo) {
    if (fbo != nullptr) {
        AimlGLFramebuffer* const fb = static_cast<AimlGLFramebuffer*>(fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fb->fbo);
        glViewport(0, 0, fb->w, fb->h);
    }
}

void aiml_gl_bind_default_framebuffer(void) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void* aiml_gl_framebuffer_color_texture(void* fbo) {
    void* ret_val = nullptr;
    if (fbo != nullptr) {
        /* Return a lightweight AimlGLTexture wrapping the color_tex id.
         * Caller must NOT delete this — it is owned by the framebuffer. */
        AimlGLFramebuffer* const fb = static_cast<AimlGLFramebuffer*>(fbo);
        AimlGLTexture* const t = new AimlGLTexture();
        t->id = fb->color_tex;
        t->width = fb->w; t->height = fb->h;
        t->owned = 2;
        ret_val = t;
    }
    return ret_val;
}

void aiml_gl_framebuffer_resize(void* fbo, int32_t w, int32_t h) {
    if (fbo != nullptr) {
        AimlGLFramebuffer* const fb = static_cast<AimlGLFramebuffer*>(fbo);
        fb->w = w; fb->h = h;

        glBindTexture(GL_TEXTURE_2D, fb->color_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);

        glBindRenderbuffer(GL_RENDERBUFFER, fb->depth_rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
    }
}

void aiml_gl_framebuffer_delete(void* fbo) {
    if (fbo != nullptr) {
        AimlGLFramebuffer* const fb = static_cast<AimlGLFramebuffer*>(fbo);
        glDeleteFramebuffers(1, &fb->fbo);
        glDeleteTextures(1, &fb->color_tex);
        glDeleteRenderbuffers(1, &fb->depth_rbo);
        delete fb;
    }
}

/* ── gl_mesh ─────────────────────────────────────────────────────────────── */

namespace {
static GLuint upload_vbo(const AimlGLRawBuf* buf) {
    GLuint ret_val = 0;
    if (buf != nullptr && !(buf->data == nullptr) && !(buf->size <= 0)) {
        GLuint id = 0;
        glGenBuffers(1, &id);
        glBindBuffer(GL_ARRAY_BUFFER, id);
        glBufferData(GL_ARRAY_BUFFER, buf->size, buf->data, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        ret_val = id;
    }
    return ret_val;
}
}  // namespace

void* aiml_gl_create_mesh(void* pos_buf, void* uvs_buf, void* normals_buf, void* idx_buf) {
    void* ret_val = nullptr;
    if (pos_buf != nullptr && idx_buf != nullptr) {

        auto* const p  = static_cast<AimlGLRawBuf*>(pos_buf);
        auto* const u  = static_cast<AimlGLRawBuf*>(uvs_buf);
        auto* const n  = static_cast<AimlGLRawBuf*>(normals_buf);
        auto* const ix = static_cast<AimlGLRawBuf*>(idx_buf);

        AimlGLMesh* const m = new AimlGLMesh();
        m->index_count = (ix->size > 0) ? (ix->size / static_cast<int32_t>(sizeof(uint32_t))) : 0;

        /* Upload VBOs before binding VAO so GL_ARRAY_BUFFER state is independent */
        m->vbo_pos  = upload_vbo(p);
        m->vbo_uv   = u != nullptr  ? upload_vbo(u) : 0;
        m->vbo_norm = n != nullptr  ? upload_vbo(n) : 0;

        /* IBO */
        glGenBuffers(1, &m->ibo);

        /* VAO */
        glGenVertexArrays(1, &m->vao);
        glBindVertexArray(m->vao);

        /* Bind IBO inside VAO so it's remembered */
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m->ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, ix->size, ix->data, GL_STATIC_DRAW);

        /* Attrib 0: position (xyz, 3×f32, stride 12) */
        glBindBuffer(GL_ARRAY_BUFFER, m->vbo_pos);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 12, nullptr);

        /* Attrib 1: UV (uv, 2×f32, stride 8) */
        if (m->vbo_uv != 0) {
            glBindBuffer(GL_ARRAY_BUFFER, m->vbo_uv);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 8, nullptr);
        }

        /* Attrib 2: normal (xyz, 3×f32, stride 12) */
        if (m->vbo_norm != 0) {
            glBindBuffer(GL_ARRAY_BUFFER, m->vbo_norm);
            glEnableVertexAttribArray(2);
            glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, 12, nullptr);
        }

        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindVertexArray(0);

        ret_val = m;
    }
    return ret_val;
}

void aiml_gl_mesh_draw(void* mesh) {
    if (mesh != nullptr) {
        auto* const m = static_cast<AimlGLMesh*>(mesh);
        glBindVertexArray(m->vao);
        glDrawElements(GL_TRIANGLES, m->index_count, GL_UNSIGNED_INT, nullptr);
        glBindVertexArray(0);
    }
}

void aiml_gl_mesh_draw_count(void* mesh, int32_t count) {
    if (mesh != nullptr) {
        auto* const m = static_cast<AimlGLMesh*>(mesh);
        glBindVertexArray(m->vao);
        glDrawElements(GL_TRIANGLES, count, GL_UNSIGNED_INT, nullptr);
        glBindVertexArray(0);
    }
}

int32_t aiml_gl_mesh_index_count(void* mesh) {
    return mesh != nullptr ? (static_cast<AimlGLMesh*>(mesh))->index_count : 0;
}

/* spec/43_2 §3.4: attrib 3 = tangent (xyzw, 4×f32, stride 16), e.g. glTF TANGENT */
void aiml_gl_mesh_set_tangents(void* mesh, void* tan_buf) {
    auto* const m = static_cast<AimlGLMesh*>(mesh);
    auto* const t = static_cast<AimlGLRawBuf*>(tan_buf);
    if (m != nullptr && t != nullptr && !(t->data == nullptr) && !(t->size <= 0)) {
        if (m->vbo_tan != 0) glDeleteBuffers(1, &m->vbo_tan);
        m->vbo_tan = upload_vbo(t);
        glBindVertexArray(m->vao);
        glBindBuffer(GL_ARRAY_BUFFER, m->vbo_tan);
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, 16, nullptr);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindVertexArray(0);
    }
}

/* spec/43_2 §3.4: attrib 4 = joint indices, attrib 5 = weights (4×f32 each, stride 16), glTF skin */
void aiml_gl_mesh_set_skin(void* mesh, void* joint_buf, void* weight_buf) {
    auto* const m = static_cast<AimlGLMesh*>(mesh);
    auto* const j = static_cast<AimlGLRawBuf*>(joint_buf);
    auto* const w = static_cast<AimlGLRawBuf*>(weight_buf);
    if (m != nullptr && j != nullptr && w != nullptr && !(j->data == nullptr) && !(w->data == nullptr) && !(j->size <= 0) && !(j->size != w->size)) {
        if (m->vbo_joint != 0)  glDeleteBuffers(1, &m->vbo_joint);
        if (m->vbo_weight != 0) glDeleteBuffers(1, &m->vbo_weight);
        m->vbo_joint  = upload_vbo(j);
        m->vbo_weight = upload_vbo(w);
        glBindVertexArray(m->vao);
        glBindBuffer(GL_ARRAY_BUFFER, m->vbo_joint);
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, 16, nullptr);
        glBindBuffer(GL_ARRAY_BUFFER, m->vbo_weight);
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, 16, nullptr);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindVertexArray(0);
    }
}

int32_t aiml_gl_mesh_set_attribute(void* mesh, int32_t location, int32_t components, void* data_buf) {
    auto* const m = static_cast<AimlGLMesh*>(mesh);
    auto* const d = static_cast<AimlGLRawBuf*>(data_buf);
    if (m == nullptr || d == nullptr || d->data == nullptr || d->size <= 0) { return 0; }
    if (location < 6 || location > 15 || components < 1 || components > 4) { return 0; }
    if (d->size % (components * 4) != 0) { return 0; }
    int32_t slot = -1;
    for (int32_t i = 0; i < 4; ++i) { if (m->vbo_extra[i] != 0 && m->extra_loc[i] == location) { slot = i; } }
    if (slot < 0) { for (int32_t i = 0; i < 4 && slot < 0; ++i) { if (m->vbo_extra[i] == 0) { slot = i; } } }
    if (slot < 0) { return 0; }
    const GLuint vbo = upload_vbo(d);
    if (vbo == 0) { return 0; }
    if (m->vbo_extra[slot] != 0) glDeleteBuffers(1, &m->vbo_extra[slot]);
    m->vbo_extra[slot] = vbo;
    m->extra_loc[slot] = location;
    GLint prev_vao = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prev_vao);
    glBindVertexArray(m->vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glEnableVertexAttribArray(static_cast<GLuint>(location));
    glVertexAttribPointer(static_cast<GLuint>(location), components, GL_FLOAT, GL_FALSE, components * 4, nullptr);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(static_cast<GLuint>(prev_vao));
    return 1;
}

void aiml_gl_mesh_delete(void* mesh) {
    if (mesh != nullptr) {
        auto* const m = static_cast<AimlGLMesh*>(mesh);
        for (int32_t i = 0; i < 4; ++i) { if (m->vbo_extra[i] != 0) glDeleteBuffers(1, &m->vbo_extra[i]); }
        glDeleteVertexArrays(1, &m->vao);
        glDeleteBuffers(1, &m->ibo);
        if (m->vbo_pos != 0)  glDeleteBuffers(1, &m->vbo_pos);
        if (m->vbo_uv != 0)   glDeleteBuffers(1, &m->vbo_uv);
        if (m->vbo_norm != 0) glDeleteBuffers(1, &m->vbo_norm);
        if (m->vbo_tan != 0)  glDeleteBuffers(1, &m->vbo_tan);
        if (m->vbo_joint != 0)  glDeleteBuffers(1, &m->vbo_joint);
        if (m->vbo_weight != 0) glDeleteBuffers(1, &m->vbo_weight);
        delete m;
    }
}

/* ── spec/43_5: explicit formats, HDR targets, state, capabilities, readback ── */

#ifndef GL_FRAMEBUFFER_SRGB
#  define GL_FRAMEBUFFER_SRGB 0x8DB9
#endif

namespace {
static void gl_clear_errors() { while (glGetError() != GL_NO_ERROR) {} }

static int32_t gl_max_texture_size() {
    GLint v = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v);
    return v;
}

// A texture or framebuffer size GL can hold; the limit is queried only for a positive size.
static bool gl_size_ok(int32_t w, int32_t h) {
    bool ok = w > 0 && h > 0;
    if (ok) {
        const int32_t max_size = gl_max_texture_size();
        ok = w <= max_size && h <= max_size;
    }
    return ok;
}

static int32_t mip_levels(int32_t w, int32_t h) {
    int32_t m = w > h ? w : h;
    int32_t n = 1;
    while (m > 1) { m >>= 1; ++n; }
    return n;
}

/* Validates dims and the exact element count of `buf` (comp bytes per channel, 4 channels). */
static bool tex_input_ok(const char* fn, int32_t w, int32_t h, const AimlGLRawBuf* b, int32_t comp) {
    bool ret_val{};
    if (!gl_size_ok(w, h)) {
        aiml::rt::err_print("[aiml_gl] %s: invalid size %dx%d\n", fn, w, h);
        ret_val = false;
    } else {
        const int64_t need = static_cast<int64_t>(w) * h * 4 * comp;
        if (b == nullptr || b->data == nullptr || static_cast<int64_t>(b->size) != need) {
            aiml::rt::err_print("[aiml_gl] %s: expected %lld bytes, got %d\n", fn,
                    static_cast<long long>(need), b != nullptr ? b->size : -1);
            ret_val = false;
        } else {
            ret_val = true;
        }
    }
    return ret_val;
}

static AimlGLTexture* tex_alloc(int32_t w, int32_t h, GLenum ifmt, GLenum type,
                                const void* px, bool mipmaps) {
    GLint prev = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
    gl_clear_errors();
    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(ifmt), w, h, 0, GL_RGBA, type, px);
    if (mipmaps) glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (!mipmaps) { glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0); }
    const GLenum err = glGetError();
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev));
    if (err != GL_NO_ERROR) {
        aiml::rt::err_print("[aiml_gl] texture upload failed: GL error 0x%x\n", err);
        glDeleteTextures(1, &id);
        return nullptr;
    }
    AimlGLTexture* const t = new AimlGLTexture();
    t->id = id; t->width = w; t->height = h; t->format = ifmt;
    t->levels = mipmaps ? mip_levels(w, h) : 1;
    return t;
}
}  // namespace

void* aiml_gl_create_texture_format(int32_t w, int32_t h, void* px_buf, int32_t format, int32_t mipmaps) {
    void* ret_val{};
    if (format != GL_RGBA8 && format != GL_SRGB8_ALPHA8) {
        aiml::rt::err_print("[aiml_gl] create_texture_format: unsupported format 0x%x\n", format);
        ret_val = nullptr;
    } else {
        auto* const b = static_cast<AimlGLRawBuf*>(px_buf);
        if (!tex_input_ok("create_texture_format", w, h, b, 1)) {
            ret_val = nullptr;
        } else {
            ret_val = tex_alloc(w, h, static_cast<GLenum>(format), GL_UNSIGNED_BYTE, b->data, mipmaps != 0);
        }
    }
    return ret_val;
}

void* aiml_gl_create_texture_f32(int32_t w, int32_t h, void* px_buf, int32_t mipmaps) {
    auto* const b = static_cast<AimlGLRawBuf*>(px_buf);
    void* ret_val{};
    bool ret_found = false;
    if (!tex_input_ok("create_texture_f32", w, h, b, 4)) {
        ret_val = nullptr;
    } else {
        const float32_t* const f = reinterpret_cast<const float*>(b->data);
        const int64_t n = static_cast<int64_t>(w) * h * 4;
        for (int64_t i = 0; i < n; ++i) {
            if (!std::isfinite(f[i])) {
                aiml::rt::err_print("[aiml_gl] create_texture_f32: non-finite component %lld\n", static_cast<long long>(i));
                ret_val = nullptr;
                ret_found = true;
                break;
            }
        }
        if (!ret_found) {
            ret_val = tex_alloc(w, h, GL_RGBA16F, GL_FLOAT, f, mipmaps != 0);
        }
    }
    return ret_val;
}

int32_t aiml_gl_texture_width (void* tex) { return tex != nullptr ? (static_cast<AimlGLTexture*>(tex))->width : 0; }
int32_t aiml_gl_texture_height(void* tex) { return tex != nullptr ? (static_cast<AimlGLTexture*>(tex))->height : 0; }
int32_t aiml_gl_texture_format(void* tex) {
    int32_t ret_val = 0;
    if (tex != nullptr) {
        auto* const t = static_cast<AimlGLTexture*>(tex);
        ret_val = t->format != 0 ? static_cast<int32_t>(t->format) : (t->id != 0 ? GL_RGBA8 : 0);
    }
    return ret_val;
}
int32_t aiml_gl_texture_levels(void* tex) { return tex != nullptr ? (static_cast<AimlGLTexture*>(tex))->levels : 0; }

/* Allocates color (+ optional depth) storage for fb's current ids; false + GL objects intact on error. */
namespace {
static bool fb_storage(GLuint color, GLuint depth, int32_t w, int32_t h, GLenum fmt) {
    gl_clear_errors();
    glBindTexture(GL_TEXTURE_2D, color);
    glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(fmt), w, h, 0, GL_RGBA,
                 fmt == GL_RGBA16F ? GL_FLOAT : GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    if (depth != 0) {
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
    }
    return glGetError() == GL_NO_ERROR;
}

struct GlBindSave {
    GlBindSave(const GlBindSave&) = delete;
    GlBindSave& operator=(const GlBindSave&) = delete;
    GlBindSave(GlBindSave&&) = delete;
    GlBindSave& operator=(GlBindSave&&) = delete;
    GLint tex = 0;
    GLint draw = 0;
    GLint read = 0;
    GlBindSave() {
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    }
    ~GlBindSave() {
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tex));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read));
    }
};

/* Builds a complete fbo for (w,h,fmt,depth); all-or-nothing. */
static bool fb_build(AimlGLFramebuffer* fb, int32_t w, int32_t h) {
    GLuint color = 0;
    GLuint depth = 0;
    GLuint fbo = 0;
    glGenTextures(1, &color);
    if (fb->has_depth) glGenRenderbuffers(1, &depth);
    bool ok = fb_storage(color, depth, w, h, fb->format);
    if (ok) {
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        if (depth != 0)
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
        const GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) {
            aiml::rt::err_print("[aiml_gl] framebuffer incomplete: 0x%x\n", st);
            ok = false;
        }
    }
    bool ret_val{};
    if (!ok) {
        if (fbo != 0) glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &color);
        if (depth != 0) glDeleteRenderbuffers(1, &depth);
        ret_val = false;
    } else {
        fb->fbo = fbo; fb->color_tex = color; fb->depth_rbo = depth; fb->w = w; fb->h = h;
        ret_val = true;
    }
    return ret_val;
}
}  // namespace

void* aiml_gl_create_framebuffer_format(int32_t w, int32_t h, int32_t format, int32_t depth) {
    void* ret_val{};
    if (format != GL_RGBA8 && format != GL_RGBA16F) {
        aiml::rt::err_print("[aiml_gl] create_framebuffer_format: unsupported format 0x%x\n", format);
        ret_val = nullptr;
    } else {
        if (!gl_size_ok(w, h)) {
            aiml::rt::err_print("[aiml_gl] create_framebuffer_format: invalid size %dx%d\n", w, h);
            ret_val = nullptr;
        } else {
            GlBindSave save;
            AimlGLFramebuffer* const fb = new AimlGLFramebuffer();
            fb->format = static_cast<GLenum>(format);
            fb->has_depth = depth != 0;
            if (!fb_build(fb, w, h)) {
                delete fb;
                ret_val = nullptr;
            } else {
                ret_val = fb;
            }
        }
    }
    return ret_val;
}

void aiml_gl_framebuffer_bind_color_texture(void* fbo, int32_t unit) {
    if (fbo == nullptr) { return; }
    auto* const fb = static_cast<AimlGLFramebuffer*>(fbo);
    GLint draw = 0;
    GLint units = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
    if (static_cast<GLuint>(draw) == fb->fbo) {
        aiml::rt::err_print("[aiml_gl] bind_color_texture: framebuffer is the current draw target\n");
        return;
    }
    if (unit < 0 || unit >= units) {
        aiml::rt::err_print("[aiml_gl] bind_color_texture: unit %d out of range\n", unit);
        return;
    }
    glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
    glBindTexture(GL_TEXTURE_2D, fb->color_tex);
}

int32_t aiml_gl_framebuffer_resize_checked(void* fbo, int32_t w, int32_t h) {
    int32_t ret_val{};
    if (fbo == nullptr) {
        ret_val = 0;
    } else {
        auto* const fb = static_cast<AimlGLFramebuffer*>(fbo);
        if (!gl_size_ok(w, h)) {
            ret_val = 0;
        } else {
            GlBindSave save;
            AimlGLFramebuffer fresh = *fb;
            if (!fb_build(&fresh, w, h)) {
                ret_val = 0;
            } else {
                glDeleteFramebuffers(1, &fb->fbo);
                glDeleteTextures(1, &fb->color_tex);
                if (fb->depth_rbo != 0) glDeleteRenderbuffers(1, &fb->depth_rbo);
                *fb = fresh;
                ret_val = 1;
            }
        }
    }
    return ret_val;
}

int32_t aiml_gl_framebuffer_width (void* fbo) { return fbo != nullptr ? (static_cast<AimlGLFramebuffer*>(fbo))->w : 0; }
int32_t aiml_gl_framebuffer_height(void* fbo) { return fbo != nullptr ? (static_cast<AimlGLFramebuffer*>(fbo))->h : 0; }
int32_t aiml_gl_framebuffer_format(void* fbo) { return fbo != nullptr ? static_cast<int32_t>((static_cast<AimlGLFramebuffer*>(fbo))->format) : 0; }

void aiml_gl_depth_write(int32_t on) { glDepthMask(on != 0 ? GL_TRUE : GL_FALSE); }
void aiml_gl_depth_func(int32_t mode) {
    if (mode != GL_LESS && mode != GL_LEQUAL) {
        aiml::rt::err_print("[aiml_gl] depth_func: unsupported mode 0x%x\n", mode);
    } else {
        glDepthFunc(static_cast<GLenum>(mode));
    }
}
void aiml_gl_front_face(int32_t mode) {
    if (mode != GL_CW && mode != GL_CCW) {
        aiml::rt::err_print("[aiml_gl] front_face: unsupported mode 0x%x\n", mode);
    } else {
        glFrontFace(static_cast<GLenum>(mode));
    }
}
namespace {
static bool blend_factor_ok(int32_t f) {
    return f == GL_ZERO || f == GL_ONE || f == GL_SRC_ALPHA || f == GL_ONE_MINUS_SRC_ALPHA;
}
}  // namespace
void aiml_gl_blend_func_separate(int32_t src_rgb, int32_t dst_rgb, int32_t src_a, int32_t dst_a) {
    if (!blend_factor_ok(src_rgb) || !blend_factor_ok(dst_rgb) ||
        !blend_factor_ok(src_a) || !blend_factor_ok(dst_a)) {
        aiml::rt::err_print("[aiml_gl] blend_func_separate: unsupported factor\n");
        return;
    }
    glBlendFuncSeparate(static_cast<GLenum>(src_rgb), static_cast<GLenum>(dst_rgb), static_cast<GLenum>(src_a), static_cast<GLenum>(dst_a));
}
int32_t aiml_gl_framebuffer_srgb(int32_t on) {
#ifdef __EMSCRIPTEN__
    return on ? 0 : 1;
#else
    if (on != 0) { glEnable(GL_FRAMEBUFFER_SRGB); } else { glDisable(GL_FRAMEBUFFER_SRGB); }
    return 1;
#endif
}

int32_t aiml_gl_shader_uniform_vec3_array(void* shader, const char* name, void* buf, int32_t count) {
    int32_t ret_val{};
    if (shader == nullptr || name == nullptr || count < 0) {
        aiml::rt::err_print("[aiml_gl] uniform_vec3_array: invalid arguments\n");
        ret_val = 0;
    } else {
        if (count == 0) {
            ret_val = 1;
        } else {
            auto* const b = static_cast<AimlGLRawBuf*>(buf);
            if (b == nullptr || b->data == nullptr || static_cast<int64_t>(b->size) < static_cast<int64_t>(count) * 3 * static_cast<int64_t>(sizeof(float))) {
                aiml::rt::err_print("[aiml_gl] uniform_vec3_array '%s': buffer too short for %d\n", name, count);
                ret_val = 0;
            } else {
                const GLint loc = (static_cast<AimlGLShader*>(shader))->location(name);
                if (loc >= 0) glUniform3fv(loc, count, reinterpret_cast<const float*>(b->data));
                ret_val = 1;
            }
        }
    }
    return ret_val;
}

/* Probes a complete RGBA16F target once per context. */
namespace {
static int32_t probe_rgba16f_renderable() {
    static void* probed_ctx = nullptr;
    static int32_t result = 0;
#ifndef AIML_WASM_BUILD
    void* const cur = glfwGetCurrentContext();
#else
    void* cur = (void*)1;
#endif
    if (cur == probed_ctx) { return result; }
    GlBindSave save;
    AimlGLFramebuffer fb;
    fb.format = GL_RGBA16F; fb.has_depth = false;
    result = fb_build(&fb, 4, 4) ? 1 : 0;
    if (result != 0) { glDeleteFramebuffers(1, &fb.fbo); glDeleteTextures(1, &fb.color_tex); }
    probed_ctx = cur;
    return result;
}

static bool has_gl_extension(const char* name) {
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    bool ret_val{};
    bool ret_found = false;
    for (GLint i = 0; i < n; ++i) {
        const char* const e = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (e != nullptr && aiml::rt::str_compare(e, name) == 0) { ret_val = true; ret_found = true; break; }
    }
    if (!ret_found) {
        ret_val = false;
    }
    return ret_val;
}
}  // namespace

int32_t aiml_gl_supports(const char* feature) {
    if (feature == nullptr) { return 0; }
#ifdef __EMSCRIPTEN__
    const bool desktop = false;
#else
    const bool desktop = true;
#endif
    if (aiml::rt::str_compare(feature, "srgb_texture") == 0)       { return 1; }
    if (aiml::rt::str_compare(feature, "rgba16f_renderable") == 0) { return probe_rgba16f_renderable(); }
    if (aiml::rt::str_compare(feature, "rgba16f_filterable") == 0) {
        bool filterable = desktop;
        if (!filterable) { filterable = has_gl_extension("OES_texture_float_linear"); }
        if (!filterable) { filterable = has_gl_extension("GL_OES_texture_float_linear"); }
        return filterable ? 1 : 0;
    }
    if (aiml::rt::str_compare(feature, "cubemap_float") == 0)      { return 1; }
    if (aiml::rt::str_compare(feature, "timer_query") == 0)        { return desktop ? 1 : 0; }   // WebGL disjoint-timer path not implemented
    if (aiml::rt::str_compare(feature, "framebuffer_srgb") == 0)   { return desktop ? 1 : 0; }
    aiml::rt::err_print("[aiml_gl] supports: unknown feature '%s'\n", feature);
    return 0;
}

int32_t aiml_gl_limit(const char* name) {
    GLint v = -1;
    int32_t ret_val = -1;
    if (name != nullptr) {
        if      (aiml::rt::str_compare(name, "max_texture_size") == 0)            { glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v); }
        else if (aiml::rt::str_compare(name, "max_cube_size") == 0)               { glGetIntegerv(GL_MAX_CUBE_MAP_TEXTURE_SIZE, &v); }
        else if (aiml::rt::str_compare(name, "max_fragment_texture_units") == 0)  { glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &v); }
        else if (aiml::rt::str_compare(name, "max_vertex_uniform_components") == 0) { glGetIntegerv(GL_MAX_VERTEX_UNIFORM_COMPONENTS, &v); }
        else { aiml::rt::err_print("[aiml_gl] limit: unknown name '%s'\n", name); }
        ret_val = v;
    }
    return ret_val;
}

/* Pixel size of the bound read framebuffer (attachment 0 or the default drawable). */
namespace {
static void read_target_size(int32_t* w, int32_t* h) {
    GLint rfb = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb);
#ifndef AIML_WASM_BUILD
    if (rfb == 0) {
        int32_t fw = 0;
        int32_t fh = 0;
        if (void* const win = glfwGetCurrentContext(); win != nullptr) { glfwGetFramebufferSize(win, &fw, &fh); }
        *w = fw; *h = fh;
        return;
    }
    GLint type = 0;
    GLint name = 0;
    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
    if (type == GL_TEXTURE) {
        GLint prev = 0;
        GLint tw = 0;
        GLint th = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(name));
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev));
        *w = tw; *h = th;
        return;
    }
#endif
    std::array<GLint, 4> vp = {0, 0, 0, 0};
    glGetIntegerv(GL_VIEWPORT, vp.data());
    *w = vp[0] + vp[2]; *h = vp[1] + vp[3];
}
}  // namespace

/* Owned buffer<u8> of w*h*4 bytes, top row first; empty on invalid input. */
void* aiml_gl_read_rgba8(int32_t x, int32_t y, int32_t w, int32_t h) {
    auto* const out = static_cast<AimlGLRawBuf*>(aiml_xcalloc(1, sizeof(AimlGLRawBuf)));
    int32_t lim_w = 0;
    int32_t lim_h = 0;
    read_target_size(&lim_w, &lim_h);
    void* ret_val{};
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || static_cast<int64_t>(x) + w > lim_w || static_cast<int64_t>(y) + h > lim_h) {
        aiml::rt::err_print("[aiml_gl] read_rgba8: rectangle %d,%d %dx%d outside %dx%d\n", x, y, w, h, lim_w, lim_h);
        ret_val = out;
    } else {
        const size_t row = static_cast<size_t>(w) * 4;
        const size_t n = row * static_cast<size_t>(h);
        uint8_t* const px = static_cast<uint8_t*>(aiml::rt::mem_alloc(n));
        uint8_t* const tmp = static_cast<uint8_t*>(aiml::rt::mem_alloc(row));
        if (px == nullptr || tmp == nullptr) {
            aiml::rt::mem_release(px); aiml::rt::mem_release(tmp);
            ret_val = out;
        } else {
            GLint pack = 4;
            glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
            glPixelStorei(GL_PACK_ALIGNMENT, pack);
            for (int32_t r = 0; r < h / 2; ++r) {
                aiml::rt::mem_copy(tmp, &px[static_cast<size_t>(r) * row], row);
                aiml::rt::mem_copy(&px[static_cast<size_t>(r) * row], &px[static_cast<size_t>((h - 1 - r)) * row], row);
                aiml::rt::mem_copy(&px[static_cast<size_t>((h - 1 - r)) * row], tmp, row);
            }
            aiml::rt::mem_release(tmp);
            out->data = px; out->size = static_cast<int32_t>(n); out->capacity = static_cast<int32_t>(n); out->write_idx = static_cast<int32_t>(n);
            ret_val = out;
        }
    }
    return ret_val;
}

/* ── spec/43_5 §5: cubemaps (RGBA16F, Class 4) ──────────────────────────── */

#ifndef GL_TEXTURE_CUBE_MAP_SEAMLESS
#  define GL_TEXTURE_CUBE_MAP_SEAMLESS 0x884F
#endif

namespace {
struct AimlGLCubemap {
    GLuint id;
    int32_t    size;
    int32_t    levels;
};

static GLenum cube_face_target(int32_t face) {
    if (face >= 0 && face < 6) { return GL_TEXTURE_CUBE_MAP_POSITIVE_X + static_cast<GLenum>(face); }
    if (face >= static_cast<int32_t>(GL_TEXTURE_CUBE_MAP_POSITIVE_X) && face <= static_cast<int32_t>(GL_TEXTURE_CUBE_MAP_NEGATIVE_Z)) {
        return static_cast<GLenum>(face);
    }
    return 0;
}
}  // namespace

void* aiml_gl_create_cubemap(int32_t size, int32_t levels) {
    GLint max_cube = 0;
    glGetIntegerv(GL_MAX_CUBE_MAP_TEXTURE_SIZE, &max_cube);
    if (size <= 0 || size > max_cube || levels < 1 || levels > mip_levels(size, size)) {
        aiml::rt::err_print("[aiml_gl] create_cubemap: invalid size %d / levels %d\n", size, levels);
        return nullptr;
    }
    GLint prev = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &prev);
    gl_clear_errors();
    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_CUBE_MAP, id);
    std::vector<float> zeros(static_cast<size_t>(size) * size * 4, 0.0F);
    for (int32_t lvl = 0; lvl < levels; ++lvl) {
        int32_t dim = size >> lvl; if (dim < 1) { dim = 1; }
        for (int32_t f = 0; f < 6; ++f) {
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, lvl, GL_RGBA16F, dim, dim, 0, GL_RGBA, GL_FLOAT, zeros.data());
        }
    }
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, levels > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, levels - 1);
#ifndef __EMSCRIPTEN__
    glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
#endif
    const GLenum err = glGetError();
    glBindTexture(GL_TEXTURE_CUBE_MAP, static_cast<GLuint>(prev));
    if (err != GL_NO_ERROR) {
        aiml::rt::err_print("[aiml_gl] create_cubemap failed: GL error 0x%x\n", err);
        glDeleteTextures(1, &id);
        return nullptr;
    }
    AimlGLCubemap* const c = new AimlGLCubemap();
    c->id = id; c->size = size; c->levels = levels;
    return c;
}

int32_t aiml_gl_cubemap_upload_face(void* cube, int32_t face, int32_t level, void* px_buf) {
    auto* const c = static_cast<AimlGLCubemap*>(cube);
    const GLenum target = cube_face_target(face);
    if (c == nullptr || target == 0 || level < 0 || level >= c->levels) {
        aiml::rt::err_print("[aiml_gl] upload_face: invalid face %d / level %d\n", face, level);
        return 0;
    }
    int32_t dim = c->size >> level; if (dim < 1) { dim = 1; }
    auto* const b = static_cast<AimlGLRawBuf*>(px_buf);
    const int64_t need = static_cast<int64_t>(dim) * dim * 4 * static_cast<int64_t>(sizeof(float));
    if (b == nullptr || b->data == nullptr || static_cast<int64_t>(b->size) != need) {
        aiml::rt::err_print("[aiml_gl] upload_face: expected %lld bytes, got %d\n", static_cast<long long>(need), b != nullptr ? b->size : -1);
        return 0;
    }
    const float32_t* const f = reinterpret_cast<const float*>(b->data);
    for (int64_t i = 0; i < static_cast<int64_t>(dim) * dim * 4; ++i) {
        if (!std::isfinite(f[i])) { aiml::rt::err_print("[aiml_gl] upload_face: non-finite value\n"); return 0; }
    }
    GLint prev = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &prev);
    gl_clear_errors();
    glBindTexture(GL_TEXTURE_CUBE_MAP, c->id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(target, level, 0, 0, dim, dim, GL_RGBA, GL_FLOAT, f);
    const GLenum err = glGetError();
    glBindTexture(GL_TEXTURE_CUBE_MAP, static_cast<GLuint>(prev));
    return err == GL_NO_ERROR ? 1 : 0;
}

void aiml_gl_bind_cubemap(void* cube, int32_t unit) {
    if (cube == nullptr) { return; }
    GLint units = 0;
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
    if (unit < 0 || unit >= units) {
        aiml::rt::err_print("[aiml_gl] bind_cubemap: unit %d out of range\n", unit);
        return;
    }
    glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
    glBindTexture(GL_TEXTURE_CUBE_MAP, (static_cast<AimlGLCubemap*>(cube))->id);
}

/* Owner drop / cube.delete(): null-safe single close. */
#ifndef __EMSCRIPTEN__
// spec/43_5 §9: TIME_ELAPSED queries; one active at a time, results never waited for.
namespace {
struct AimlGLTimerQuery { GLuint id; int32_t state; int64_t result; };   // state 0 idle, 1 active, 2 pending, 3 done
static AimlGLTimerQuery* g_active_timer = nullptr;
}  // namespace

void* aiml_gl_create_timer_query(void) {
    void* ret_val{};
    if (aiml_gl_supports("timer_query") == 0) {
        ret_val = nullptr;
    } else {
        auto* const q = new AimlGLTimerQuery{0, 0, -1};
        glGenQueries(1, &q->id);
        if (q->id == 0) {
            delete q;
            ret_val = nullptr;
        } else {
            ret_val = q;
        }
    }
    return ret_val;
}

int32_t aiml_gl_timer_query_begin(void* query) {
    auto* const q = static_cast<AimlGLTimerQuery*>(query);
    int32_t ret_val = 0;
    if (q != nullptr && g_active_timer == nullptr && !(q->state == 2)) {
        glBeginQuery(GL_TIME_ELAPSED, q->id);
        q->state = 1; q->result = -1;
        g_active_timer = q;
        ret_val = 1;
    }
    return ret_val;
}

int32_t aiml_gl_timer_query_end(void* query) {
    auto* const q = static_cast<AimlGLTimerQuery*>(query);
    int32_t ret_val = 0;
    if (q != nullptr && !(q->state != 1) && g_active_timer == q) {
        glEndQuery(GL_TIME_ELAPSED);
        q->state = 2;
        g_active_timer = nullptr;
        ret_val = 1;
    }
    return ret_val;
}

int32_t aiml_gl_timer_query_ready(void* query) {
    auto* const q = static_cast<AimlGLTimerQuery*>(query);
    int32_t ret_val{};
    if (q == nullptr || q->state == 0 || q->state == 1) {
        ret_val = 0;
    } else {
        if (q->state == 3) {
            ret_val = 1;
        } else {
            GLint avail = 0;
            glGetQueryObjectiv(q->id, GL_QUERY_RESULT_AVAILABLE, &avail);
            if (avail == 0) {
                ret_val = 0;
            } else {
                GLuint64 ns = 0;
                glGetQueryObjectui64v(q->id, GL_QUERY_RESULT, &ns);
                q->result = static_cast<int64_t>(ns);
                q->state = 3;
                ret_val = 1;
            }
        }
    }
    return ret_val;
}

int64_t aiml_gl_timer_query_result_ns(void* query) {
    auto* const q = static_cast<AimlGLTimerQuery*>(query);
    int64_t ret_val = -1;
    if (q != nullptr) {
        if (aiml_gl_timer_query_ready(q) != 0) { ret_val = q->result; }
    }
    return ret_val;
}

void aiml_gl_timer_query_release(void* query) {
    if (query != nullptr) {
        auto* const q = static_cast<AimlGLTimerQuery*>(query);
        if (g_active_timer == q) { glEndQuery(GL_TIME_ELAPSED); g_active_timer = nullptr; }
        glDeleteQueries(1, &q->id);
        delete q;
    }
}
#else
void* aiml_gl_create_timer_query(void) { return nullptr; }
int32_t aiml_gl_timer_query_begin(void*) { return 0; }
int32_t aiml_gl_timer_query_end(void*) { return 0; }
int32_t aiml_gl_timer_query_ready(void*) { return 0; }
int64_t aiml_gl_timer_query_result_ns(void*) { return -1; }
void aiml_gl_timer_query_release(void*) {}
#endif

void aiml_gl_cubemap_release(void* cube) {
    if (cube != nullptr) {
        auto* const c = static_cast<AimlGLCubemap*>(cube);
        glDeleteTextures(1, &c->id);
        delete c;
    }
}
