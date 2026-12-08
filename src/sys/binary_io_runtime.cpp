#include "binary_io_runtime.h"
#include "string_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* ── open / close ─────────────────────────────────────────────────────────── */

// spec/23 §5.1: io.open — fopen with close-on-exec ("e"), so a sys.exe child never inherits it.
extern "C" void* aiml_io_open(const char* path, const char* mode) {
    if (!path || !mode) { return nullptr; }
    char m[16];
    size_t n = strlen(mode);
    if (n > sizeof(m) - 2) { return fopen(path, mode); }
    memcpy(m, mode, n);
    if (!memchr(mode, 'e', n)) { m[n++] = 'e'; }
    m[n] = '\0';
    return fopen(path, m);
}

extern "C" void* aiml_io_open_binary(const char* path) {
    return fopen(path, "rbe");   // e: close-on-exec (spec/23 §5.1)
}

extern "C" void aiml_io_close(void* f) {
    if (f) { fclose((FILE*)f); }
}

/* ── zeilenweise lesen ────────────────────────────────────────────────────── */

/* spec/23: `io.read` is a block read and does NOT stop at the end of the line.  For a
 * line there was nothing until 2026-11-01 (backlog item 6) — that is why cai read character by character.
 * Returns the line WITHOUT the line break, an empty string at end of file, and owns
 * the result (aiml_str_dup), like aiml_process_read_line. */
extern "C" char* aiml_io_read_line(void* f) {
    if (!f) { return aiml_str_dup(""); }
    char*  buf = nullptr;
    size_t cap = 0;
    ssize_t got = getline(&buf, &cap, (FILE*)f);
    if (got < 0) { free(buf); return aiml_str_dup(""); }
    /* Cut off \r\n and \n — a line is its content, not its separator. */
    while (got > 0 && (buf[got - 1] == '\n' || buf[got - 1] == '\r')) { buf[--got] = '\0'; }
    char* const out = aiml_str_dup(buf);
    free(buf);
    return out;
}

/* ── position control ─────────────────────────────────────────────────────── */

extern "C" int64_t aiml_io_tell(void* f) {
    if (!f) { return -1; }
    return (int64_t)ftell((FILE*)f);
}

extern "C" void aiml_io_seek(void* f, int64_t pos) {
    if (f) { fseek((FILE*)f, (long)pos, SEEK_SET); }
}

extern "C" void aiml_io_skip(void* f, int64_t delta) {
    if (f) { fseek((FILE*)f, (long)delta, SEEK_CUR); }
}

extern "C" int32_t aiml_io_eof(void* f) {
    if (!f) { return 1; }
    return feof((FILE*)f) ? 1 : 0;
}

/* ── scalar little-endian reads ──────────────────────────────────────────── */
/* x86-64 is little-endian — direct fread is sufficient.                      */

extern "C" int32_t aiml_io_read_u8(void* f) {
    if (!f) { return 0; }
    uint8_t v = 0;
    fread(&v, 1, 1, (FILE*)f);
    return (int32_t)v;
}

extern "C" int32_t aiml_io_read_bool(void* f) {
    return aiml_io_read_u8(f) != 0 ? 1 : 0;
}

extern "C" int32_t aiml_io_read_i32_le(void* f) {
    if (!f) { return 0; }
    int32_t v = 0;
    fread(&v, 4, 1, (FILE*)f);
    return v;
}

extern "C" int64_t aiml_io_read_u32_le(void* f) {
    if (!f) { return 0; }
    uint32_t v = 0;
    fread(&v, 4, 1, (FILE*)f);
    return (int64_t)v;
}

extern "C" int64_t aiml_io_read_i64_le(void* f) {
    if (!f) { return 0; }
    int64_t v = 0;
    fread(&v, 8, 1, (FILE*)f);
    return v;
}

extern "C" float aiml_io_read_f32_le(void* f) {
    if (!f) { return 0.0F; }
    float v = 0.0F;
    fread(&v, 4, 1, (FILE*)f);
    return v;
}

extern "C" double aiml_io_read_f64_le(void* f) {
    if (!f) { return 0.0; }
    double v = 0.0;
    fread(&v, 8, 1, (FILE*)f);
    return v;
}

/* ── string reads ─────────────────────────────────────────────────────────── */

/* Read null-terminated string from current position; returns strdup'd copy. */
extern "C" char* aiml_io_read_cstring(void* f) {
    if (!f) { return strdup(""); }
    char buf[4096];
    int len = 0;
    int c;
    while (len < (int)sizeof(buf) - 1 && (c = fgetc((FILE*)f)) != EOF && c != '\0') {
        buf[len++] = (char)c;
    }
    buf[len] = '\0';
    return strdup(buf);
}

/* ── helpers for AimlBinBuffer ─────────────────────────────────────────────── */

static AimlBinBuffer* aiml_binbuf_alloc(int32_t n) {
    AimlBinBuffer* const b = (AimlBinBuffer*)malloc(sizeof(AimlBinBuffer));
    if (!b) { return nullptr; }
    b->data = (uint8_t*)malloc((size_t)(n > 0 ? n : 1));
    if (!b->data) { free(b); return nullptr; }
    b->size      = 0;
    b->capacity  = n;
    b->read_idx  = 0;
    b->write_idx = 0;
    return b;
}

extern "C" void aiml_io_buf_free(AimlBinBuffer* buf) {
    if (!buf) { return; }
    free(buf->data);
    free(buf);
}

/* ── bulk reads ───────────────────────────────────────────────────────────── */

extern "C" AimlBinBuffer* aiml_io_read_bytes(void* f, int32_t n) {
    AimlBinBuffer* const b = aiml_binbuf_alloc(n);
    if (!b) { return nullptr; }
    if (f && n > 0) {
        size_t got = fread(b->data, 1, (size_t)n, (FILE*)f);
        b->size      = (int32_t)got;
        b->write_idx = (int32_t)got;
    }
    return b;
}

/* AimlListRaw layout: { int32_t size, int32_t capacity, void** data } */
typedef struct { int32_t size; int32_t capacity; void* data; } AimlListRaw;

/*
 * Fill an AIML list<f32> alloca with n floats read from f.
 * data is a heap buffer of float; realloc'd if capacity < n.
 */
extern "C" void aiml_io_read_f32_array_fill(void* f, int32_t n, void* list_ptr) {
    if (!list_ptr || n <= 0) { return; }
    AimlListRaw* const list = (AimlListRaw*)list_ptr;
    /* Ensure capacity (data was malloc'd by initList, may be too small) */
    if (list->capacity < n) {
        list->data     = realloc(list->data, (size_t)n * sizeof(float));
        list->capacity = n;
    }
    if (f && list->data) {
        size_t got = fread(list->data, sizeof(float), (size_t)n, (FILE*)f);
        list->size = (int32_t)got;
    }
}

/* Parallel-friendly: uses pread-style seek+read without touching shared cursor. */
extern "C" AimlBinBuffer* aiml_io_read_at(void* f, int64_t offset, int32_t n) {
    AimlBinBuffer* const b = aiml_binbuf_alloc(n);
    if (!b) { return nullptr; }
    if (f && n > 0) {
        const int64_t saved = (int64_t)ftell((FILE*)f);
        fseek((FILE*)f, (long)offset, SEEK_SET);
        size_t got = fread(b->data, 1, (size_t)n, (FILE*)f);
        fseek((FILE*)f, (long)saved, SEEK_SET);
        b->size      = (int32_t)got;
        b->write_idx = (int32_t)got;
    }
    return b;
}

/* ── binary write (spec/11 buffer.write_to) ──────────────────────────────── */

extern "C" int32_t aiml_buffer_write_to(const void* buf, void* f) {
    if (!buf || !f) { return -1; }
    const AimlBinBuffer* const view = (const AimlBinBuffer*)buf;
    if (view->size < 0 || (view->size > 0 && !view->data)) { return -1; }
    const size_t want = (size_t)view->size;
    size_t done = want ? fwrite(view->data, 1, want, (FILE*)f) : 0;
    if (done != want) { return -1; }
    if (fflush((FILE*)f) != 0) { return -1; }
    return view->size;
}

/* spec/11: buffer.write_string — append the string's bytes at write_idx. */
extern "C" int32_t aiml_buffer_write_string(void* buf, const char* s) {
    if (!buf || !s) { return -1; }
    AimlBinBuffer* const b = (AimlBinBuffer*)buf;
    const size_t n = strlen(s);
    if (n == 0) { return 0; }
    if (!b->data || b->write_idx < 0 || b->capacity < 0) { return -1; }
    if ((int64_t)b->write_idx + (int64_t)n > (int64_t)b->capacity) { return -1; }  // no silent truncation
    memcpy(b->data + b->write_idx, s, n);
    b->write_idx += (int32_t)n;
    if (b->write_idx > b->size) { b->size = b->write_idx; }
    return (int32_t)n;
}

/* ── standard streams (spec/23: the process's own stdin/stdout/stderr) ───────── */

extern "C" void* aiml_io_std_stream(int32_t fd) {
    return fd == 0 ? (void*)stdin : fd == 1 ? (void*)stdout : (void*)stderr;
}
