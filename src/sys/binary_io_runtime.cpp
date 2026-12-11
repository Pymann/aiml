#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "binary_io_runtime.h"
#include "string_runtime.h"
#include <stdio.h>
#include <cstddef>
#include <string.h>
#include <stdint.h>

/* ── open / close ─────────────────────────────────────────────────────────── */

// spec/23 §5.1: io.open — fopen with close-on-exec ("e"), so a sys.exe child never inherits it.
extern "C" void* aiml_io_open(const char* path, const char* mode) {
    if (path == nullptr || mode == nullptr) { return nullptr; }
    char m[16]{};
    size_t n = aiml::rt::str_length(mode);
    if (n > sizeof(m) - 2) { return aiml::rt::file_open(path, mode); }
    aiml::rt::mem_copy(m, mode, n);
    if (aiml::rt::mem_find_byte(mode, 'e', n) == nullptr) { m[n] = 'e'; ++n; }
    m[n] = '\0';
    return aiml::rt::file_open(path, m);
}

extern "C" void* aiml_io_open_binary(const char* path) {
    return aiml::rt::file_open(path, "rbe");   // e: close-on-exec (spec/23 §5.1)
}

extern "C" void aiml_io_close(void* f) {
    if (f != nullptr) { static_cast<void>(aiml::rt::file_close(static_cast<FILE*>(f))); }
}

/* ── zeilenweise lesen ────────────────────────────────────────────────────── */

/* spec/23: `io.read` is a block read and does NOT stop at the end of the line.  For a
 * line there was nothing until 2026-11-01 (backlog item 6) — that is why cai read character by character.
 * Returns the line WITHOUT the line break, an empty string at end of file, and owns
 * the result (aiml_str_dup), like aiml_process_read_line. */
extern "C" char* aiml_io_read_line(void* f) {
    if (f == nullptr) { return aiml_str_dup(""); }
    char*  buf = nullptr;
    size_t cap = 0;
    ssize_t got = getline(&buf, &cap, static_cast<FILE*>(f));
    if (got < 0) { aiml::rt::mem_release(buf); return aiml_str_dup(""); }
    /* Cut off \r\n and \n — a line is its content, not its separator. */
    while (got > 0 && (buf[got - 1] == '\n' || buf[got - 1] == '\r')) { --got; buf[got] = '\0'; }
    char* const out = aiml_str_dup(buf);
    aiml::rt::mem_release(buf);
    return out;
}

/* ── position control ─────────────────────────────────────────────────────── */

extern "C" int64_t aiml_io_tell(void* f) {
    if (f == nullptr) { return -1; }
    return static_cast<int64_t>(aiml::rt::file_tell(static_cast<FILE*>(f)));
}

extern "C" void aiml_io_seek(void* f, int64_t pos) {
    if (f != nullptr) { static_cast<void>(aiml::rt::file_seek(static_cast<FILE*>(f), static_cast<long>(pos), SEEK_SET)); }
}

extern "C" void aiml_io_skip(void* f, int64_t delta) {
    if (f != nullptr) { static_cast<void>(aiml::rt::file_seek(static_cast<FILE*>(f), static_cast<long>(delta), SEEK_CUR)); }
}

extern "C" int32_t aiml_io_eof(void* f) {
    if (f == nullptr) { return 1; }
    return aiml::rt::file_at_end(static_cast<FILE*>(f)) != 0 ? 1 : 0;
}

/* ── scalar little-endian reads ──────────────────────────────────────────── */
/* x86-64 is little-endian — direct fread is sufficient.                      */
/* A read past the end leaves v at 0 and sets the end-of-file flag that       */
/* aiml_io_eof reports, so the fread result is not needed here.               */

extern "C" int32_t aiml_io_read_u8(void* f) {
    if (f == nullptr) { return 0; }
    uint8_t v = 0;
    static_cast<void>(aiml::rt::file_read(&v, 1, 1, static_cast<FILE*>(f)));
    return static_cast<int32_t>(v);
}

extern "C" int32_t aiml_io_read_bool(void* f) {
    return aiml_io_read_u8(f) != 0 ? 1 : 0;
}

extern "C" int32_t aiml_io_read_i32_le(void* f) {
    if (f == nullptr) { return 0; }
    int32_t v = 0;
    static_cast<void>(aiml::rt::file_read(&v, 4, 1, static_cast<FILE*>(f)));
    return v;
}

extern "C" int64_t aiml_io_read_u32_le(void* f) {
    if (f == nullptr) { return 0; }
    uint32_t v = 0;
    static_cast<void>(aiml::rt::file_read(&v, 4, 1, static_cast<FILE*>(f)));
    return static_cast<int64_t>(v);
}

extern "C" int64_t aiml_io_read_i64_le(void* f) {
    if (f == nullptr) { return 0; }
    int64_t v = 0;
    static_cast<void>(aiml::rt::file_read(&v, 8, 1, static_cast<FILE*>(f)));
    return v;
}

extern "C" float32_t aiml_io_read_f32_le(void* f) {
    if (f == nullptr) { return 0.0F; }
    float32_t v = 0.0F;
    static_cast<void>(aiml::rt::file_read(&v, 4, 1, static_cast<FILE*>(f)));
    return v;
}

extern "C" float64_t aiml_io_read_f64_le(void* f) {
    if (f == nullptr) { return 0.0; }
    float64_t v = 0.0;
    static_cast<void>(aiml::rt::file_read(&v, 8, 1, static_cast<FILE*>(f)));
    return v;
}

/* ── string reads ─────────────────────────────────────────────────────────── */

/* Read null-terminated string from current position; returns strdup'd copy. */
extern "C" char* aiml_io_read_cstring(void* f) {
    if (f == nullptr) { return aiml::rt::str_duplicate(""); }
    char buf[4096]{};
    int32_t len = 0;
    while (len < static_cast<int>(sizeof(buf)) - 1) {
        const int32_t c = aiml::rt::file_get_char(static_cast<FILE*>(f));
        if (c == EOF || c == '\0') { break; }
        buf[len] = static_cast<char>(c); ++len;
    }
    buf[len] = '\0';
    return aiml::rt::str_duplicate(buf);
}

/* ── helpers for AimlBinBuffer ─────────────────────────────────────────────── */

namespace {
static AimlBinBuffer* aiml_binbuf_alloc(int32_t n) {
    AimlBinBuffer* const b = static_cast<AimlBinBuffer*>(aiml::rt::mem_alloc(sizeof(AimlBinBuffer)));
    AimlBinBuffer* ret_val{};
    if (b == nullptr) {
        ret_val = nullptr;
    } else {
        b->data = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>((n > 0 ? n : 1))));
        if (b->data == nullptr) {
            aiml::rt::mem_release(b);
            ret_val = nullptr;
        } else {
            b->size      = 0;
            b->capacity  = n;
            b->read_idx  = 0;
            b->write_idx = 0;
            ret_val = b;
        }
    }
    return ret_val;
}
}  // namespace

extern "C" void aiml_io_buf_free(AimlBinBuffer* buf) {
    if (buf == nullptr) { return; }
    aiml::rt::mem_release(buf->data);
    aiml::rt::mem_release(buf);
}

/* ── bulk reads ───────────────────────────────────────────────────────────── */

extern "C" AimlBinBuffer* aiml_io_read_bytes(void* f, int32_t n) {
    AimlBinBuffer* const b = aiml_binbuf_alloc(n);
    if (b == nullptr) { return nullptr; }
    if (f != nullptr && n > 0) {
        const size_t got = aiml::rt::file_read(b->data, 1, static_cast<size_t>(n), static_cast<FILE*>(f));
        b->size      = static_cast<int32_t>(got);
        b->write_idx = static_cast<int32_t>(got);
    }
    return b;
}

/* AimlListRaw layout: { int32_t size, int32_t capacity, void** data } */
namespace {
typedef struct { int32_t size; int32_t capacity; void* data; } AimlListRaw;
}  // namespace

/*
 * Fill an AIML list<f32> alloca with n floats read from f.
 * data is a heap buffer of float; realloc'd if capacity < n.
 */
extern "C" void aiml_io_read_f32_array_fill(void* f, int32_t n, void* list_ptr) {
    if (list_ptr == nullptr || n <= 0) { return; }
    AimlListRaw* const list = static_cast<AimlListRaw*>(list_ptr);
    /* Ensure capacity (data was malloc'd by initList, may be too small) */
    if (list->capacity < n) {
        list->data     = aiml::rt::mem_resize(list->data, static_cast<size_t>(n) * sizeof(float));
        list->capacity = n;
    }
    if (f != nullptr && list->data != nullptr) {
        const size_t got = aiml::rt::file_read(list->data, sizeof(float), static_cast<size_t>(n), static_cast<FILE*>(f));
        list->size = static_cast<int32_t>(got);
    }
}

/* Parallel-friendly: uses pread-style seek+read without touching shared cursor. */
extern "C" AimlBinBuffer* aiml_io_read_at(void* f, int64_t offset, int32_t n) {
    AimlBinBuffer* const b = aiml_binbuf_alloc(n);
    if (b == nullptr) { return nullptr; }
    if (f != nullptr && n > 0) {
        FILE* const fp = static_cast<FILE*>(f);
        const int64_t saved = static_cast<int64_t>(aiml::rt::file_tell(fp));
        // No position to return to, or no seek to the offset: an empty buffer, the cursor stays.
        bool positioned = false;
        if (saved >= 0) { positioned = aiml::rt::file_seek(fp, static_cast<long>(offset), SEEK_SET) == 0; }
        if (positioned) {
            const size_t got = aiml::rt::file_read(b->data, 1, static_cast<size_t>(n), fp);
            if (aiml::rt::file_seek(fp, static_cast<long>(saved), SEEK_SET) != 0) {
                aiml::rt::err_print("[io] read_at: the file position could not be restored\n");
            }
            b->size      = static_cast<int32_t>(got);
            b->write_idx = static_cast<int32_t>(got);
        }
    }
    return b;
}

/* ── binary write (spec/11 buffer.write_to) ──────────────────────────────── */

extern "C" int32_t aiml_buffer_write_to(const void* buf, void* f) {
    if (buf == nullptr || f == nullptr) { return -1; }
    const AimlBinBuffer* const view = static_cast<const AimlBinBuffer*>(buf);
    if (view->size < 0 || (view->size > 0 && view->data == nullptr)) { return -1; }
    const size_t want = static_cast<size_t>(view->size);
    const size_t done = want != 0 ? aiml::rt::file_write(view->data, 1, want, static_cast<FILE*>(f)) : 0;
    if (done != want) { return -1; }
    if (aiml::rt::file_flush(static_cast<FILE*>(f)) != 0) { return -1; }
    return view->size;
}

/* spec/11: buffer.write_string — append the string's bytes at write_idx. */
extern "C" int32_t aiml_buffer_write_string(void* buf, const char* s) {
    if (buf == nullptr || s == nullptr) { return -1; }
    AimlBinBuffer* const b = static_cast<AimlBinBuffer*>(buf);
    const size_t n = aiml::rt::str_length(s);
    if (n == 0) { return 0; }
    if (b->data == nullptr || b->write_idx < 0 || b->capacity < 0) { return -1; }
    if (static_cast<int64_t>(b->write_idx) + static_cast<int64_t>(n) > static_cast<int64_t>(b->capacity)) { return -1; }  // no silent truncation
    aiml::rt::mem_copy(&b->data[b->write_idx], s, n);
    b->write_idx += static_cast<int32_t>(n);
    if (b->write_idx > b->size) { b->size = b->write_idx; }
    return static_cast<int32_t>(n);
}

/* ── standard streams (spec/23: the process's own stdin/stdout/stderr) ───────── */

extern "C" void* aiml_io_std_stream(int32_t fd) {
    return fd == 0 ? static_cast<void*>(stdin) : fd == 1 ? static_cast<void*>(stdout) : static_cast<void*>(stderr);
}
