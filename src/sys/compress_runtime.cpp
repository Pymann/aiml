#include <array>
#include "compress_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"
#include "untar_runtime.h"

#include <zlib.h>
#include <brotli/encode.h>
#include <brotli/decode.h>
#include <zstd.h>
#include <lz4.h>
#include <zip.h>

#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <stddef.h>  /* for offsetof */

/* ── Buffer helpers ──────────────────────────────────────────────────────── */

namespace {
static AimlCompressBuffer* make_cbuf(uint8_t* data, int32_t size) {
    AimlCompressBuffer* const b = static_cast<AimlCompressBuffer*>(aiml::rt::mem_alloc(sizeof(AimlCompressBuffer)));
    AimlCompressBuffer* ret_val{};
    if (b == nullptr) {
        aiml::rt::mem_release(data);
        ret_val = nullptr;
    } else {
        b->data      = data;
        b->size      = size;
        b->capacity  = size;
        b->read_idx  = 0;
        b->write_idx = size;
        ret_val = b;
    }
    return ret_val;
}

/* Resolve input length: -1 → strlen, otherwise use given length */
static int32_t resolve_len(const char* data, int32_t len) {
    return (len < 0) ? static_cast<int32_t>(aiml::rt::str_length(data)) : len;
}

/* Convert decompressed buffer to null-terminated string */
static char* cbuf_to_str(AimlCompressBuffer* b) {
    char* ret_val = nullptr;
    if (b != nullptr) {
        char* const s = static_cast<char*>(aiml::rt::mem_alloc(static_cast<size_t>(b->size) + 1));
        if (s != nullptr) {
            aiml::rt::mem_copy(s, b->data, static_cast<size_t>(b->size));
            s[b->size] = '\0';
            aiml::rt::mem_release(b->data);
            aiml::rt::mem_release(b);
            ret_val = s;
        }
    }
    return ret_val;
}

/* ── zlib inflate helper (handles gzip / zlib / raw deflate) ─────────────── */

static AimlCompressBuffer* inflate_all(const uint8_t* comp, int32_t comp_size, int32_t windowBits) {
    int32_t out_size = comp_size * 4 + 4096;
    uint8_t* out = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(out_size)));
    if (out == nullptr) { return nullptr; }

    z_stream zs;
    aiml::rt::mem_fill(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, windowBits) != Z_OK) { aiml::rt::mem_release(out); return nullptr; }

    zs.next_in  = const_cast<Bytef*>(comp);
    zs.avail_in = static_cast<uInt>(comp_size);

    int32_t rc{};
    do {
        if (static_cast<int32_t>(zs.total_out) >= out_size) {
            const int32_t new_size = out_size * 2;
            uint8_t* const tmp = static_cast<uint8_t*>(aiml::rt::mem_resize(out, static_cast<size_t>(new_size)));
            if (tmp == nullptr) { static_cast<void>(inflateEnd(&zs)); aiml::rt::mem_release(out); return nullptr; }
            out      = tmp;
            out_size = new_size;
        }
        zs.next_out  = &out[zs.total_out];
        zs.avail_out = static_cast<uInt>((out_size - static_cast<int32_t>(zs.total_out)));
        rc = inflate(&zs, Z_NO_FLUSH);
    } while (rc == Z_OK);

    const int32_t used = static_cast<int32_t>(zs.total_out);
    static_cast<void>(inflateEnd(&zs));

    if (rc != Z_STREAM_END) { aiml::rt::mem_release(out); return nullptr; }
    return make_cbuf(out, used);
}
}  // namespace

/* ── gzip ────────────────────────────────────────────────────────────────── */

AimlCompressBuffer* aiml_compress_gzip(const char* data, int32_t len, int32_t level) {
    if (data == nullptr) { return nullptr; }
    const int32_t in_len = resolve_len(data, len);

    const uLong bound = compressBound(static_cast<uLong>(in_len)) + 64;
    uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(bound)));
    if (out == nullptr) { return nullptr; }

    z_stream zs;
    aiml::rt::mem_fill(&zs, 0, sizeof(zs));
    const int32_t lv = (level <= 0) ? Z_DEFAULT_COMPRESSION : level;
    if (deflateInit2(&zs, lv, Z_DEFLATED, 15 | 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        aiml::rt::mem_release(out); return nullptr;
    }
    zs.next_in   = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
    zs.avail_in  = static_cast<uInt>(in_len);
    zs.next_out  = out;
    zs.avail_out = static_cast<uInt>(bound);
    const int32_t rc = deflate(&zs, Z_FINISH);
    static_cast<void>(deflateEnd(&zs));
    if (rc != Z_STREAM_END) { aiml::rt::mem_release(out); return nullptr; }
    return make_cbuf(out, static_cast<int32_t>(zs.total_out));
}

AimlCompressBuffer* aiml_compress_gunzip(const AimlCompressBuffer* in) {
    if (in == nullptr || in->data == nullptr || in->size <= 0) { return nullptr; }
    return inflate_all(in->data, in->size, 15 | 32); /* 32 = auto gzip/zlib */
}

char* aiml_compress_gunzip_str(const AimlCompressBuffer* in) {
    return cbuf_to_str(aiml_compress_gunzip(in));
}

/* ── raw deflate ─────────────────────────────────────────────────────────── */

AimlCompressBuffer* aiml_compress_deflate(const char* data, int32_t len, int32_t level) {
    if (data == nullptr) { return nullptr; }
    const int32_t in_len = resolve_len(data, len);

    const uLong bound = compressBound(static_cast<uLong>(in_len));
    uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(bound)));
    if (out == nullptr) { return nullptr; }

    z_stream zs;
    aiml::rt::mem_fill(&zs, 0, sizeof(zs));
    const int32_t lv = (level <= 0) ? Z_DEFAULT_COMPRESSION : level;
    if (deflateInit2(&zs, lv, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        aiml::rt::mem_release(out); return nullptr;
    }
    zs.next_in   = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
    zs.avail_in  = static_cast<uInt>(in_len);
    zs.next_out  = out;
    zs.avail_out = static_cast<uInt>(bound);
    const int32_t rc = deflate(&zs, Z_FINISH);
    static_cast<void>(deflateEnd(&zs));
    if (rc != Z_STREAM_END) { aiml::rt::mem_release(out); return nullptr; }
    return make_cbuf(out, static_cast<int32_t>(zs.total_out));
}

AimlCompressBuffer* aiml_compress_inflate(const AimlCompressBuffer* in) {
    if (in == nullptr || in->data == nullptr || in->size <= 0) { return nullptr; }
    return inflate_all(in->data, in->size, -15); /* raw deflate */
}

char* aiml_compress_inflate_str(const AimlCompressBuffer* in) {
    return cbuf_to_str(aiml_compress_inflate(in));
}

/* ── zlib-wrapped deflate ────────────────────────────────────────────────── */

AimlCompressBuffer* aiml_compress_zlib(const char* data, int32_t len, int32_t level) {
    AimlCompressBuffer* ret_val{};
    if (data == nullptr) {
        ret_val = nullptr;
    } else {
        const int32_t in_len = resolve_len(data, len);

        const uLong bound = compressBound(static_cast<uLong>(in_len));
        uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(bound)));
        if (out == nullptr) {
            ret_val = nullptr;
        } else {

            z_stream zs;
            aiml::rt::mem_fill(&zs, 0, sizeof(zs));
            const int32_t lv = (level <= 0) ? Z_DEFAULT_COMPRESSION : level;
            if (deflateInit(&zs, lv) != Z_OK) {
                aiml::rt::mem_release(out);
                ret_val = nullptr;
            } else {
                zs.next_in   = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
                zs.avail_in  = static_cast<uInt>(in_len);
                zs.next_out  = out;
                zs.avail_out = static_cast<uInt>(bound);
                const int32_t rc = deflate(&zs, Z_FINISH);
                static_cast<void>(deflateEnd(&zs));
                if (rc != Z_STREAM_END) {
                    aiml::rt::mem_release(out);
                    ret_val = nullptr;
                } else {
                    ret_val = make_cbuf(out, static_cast<int32_t>(zs.total_out));
                }
            }
        }
    }
    return ret_val;
}

AimlCompressBuffer* aiml_compress_zlib_decompress(const AimlCompressBuffer* in) {
    if (in == nullptr || in->data == nullptr || in->size <= 0) { return nullptr; }
    return inflate_all(in->data, in->size, 15); /* zlib format */
}

char* aiml_compress_zlib_decompress_str(const AimlCompressBuffer* in) {
    return cbuf_to_str(aiml_compress_zlib_decompress(in));
}

/* ── brotli ──────────────────────────────────────────────────────────────── */

AimlCompressBuffer* aiml_compress_brotli(const char* data, int32_t len, int32_t level) {
    if (data == nullptr) { return nullptr; }
    const int32_t in_len = resolve_len(data, len);

    size_t out_size = BrotliEncoderMaxCompressedSize(static_cast<size_t>(in_len));
    uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(out_size));
    if (out == nullptr) { return nullptr; }

    const int32_t lv = (level <= 0) ? BROTLI_DEFAULT_QUALITY : level;
    if (BrotliEncoderCompress(lv, BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE,
                               static_cast<size_t>(in_len), reinterpret_cast<const uint8_t*>(data),
                               &out_size, out) == 0) {
        aiml::rt::mem_release(out); return nullptr;
    }
    return make_cbuf(out, static_cast<int32_t>(out_size));
}

AimlCompressBuffer* aiml_compress_brotli_decompress(const AimlCompressBuffer* in) {
    AimlCompressBuffer* ret_val{};
    if (in == nullptr || in->data == nullptr || in->size <= 0) {
        ret_val = nullptr;
    } else {

        size_t out_size = static_cast<size_t>(in->size) * 8 + 4096;
        uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(out_size));
        if (out == nullptr) {
            ret_val = nullptr;
        } else {

            const BrotliDecoderResult res = BrotliDecoderDecompress(
                static_cast<size_t>(in->size), in->data, &out_size, out);
            if (res != BROTLI_DECODER_RESULT_SUCCESS) {
                aiml::rt::mem_release(out);
                ret_val = nullptr;
            } else {
                ret_val = make_cbuf(out, static_cast<int32_t>(out_size));
            }
        }
    }
    return ret_val;
}

char* aiml_compress_brotli_decompress_str(const AimlCompressBuffer* in) {
    return cbuf_to_str(aiml_compress_brotli_decompress(in));
}

/* ── zstd ────────────────────────────────────────────────────────────────── */

AimlCompressBuffer* aiml_compress_zstd(const char* data, int32_t len, int32_t level) {
    AimlCompressBuffer* ret_val{};
    if (data == nullptr) {
        ret_val = nullptr;
    } else {
        const int32_t in_len = resolve_len(data, len);

        const int32_t lv = (level <= 0) ? 3 : level;
        const size_t bound = ZSTD_compressBound(static_cast<size_t>(in_len));
        uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(bound));
        if (out == nullptr) {
            ret_val = nullptr;
        } else {

            const size_t result = ZSTD_compress(out, bound, data, static_cast<size_t>(in_len), lv);
            if (ZSTD_isError(result) != 0) {
                aiml::rt::mem_release(out);
                ret_val = nullptr;
            } else {
                ret_val = make_cbuf(out, static_cast<int32_t>(result));
            }
        }
    }
    return ret_val;
}

AimlCompressBuffer* aiml_compress_zstd_decompress(const AimlCompressBuffer* in) {
    AimlCompressBuffer* ret_val{};
    if (in == nullptr || in->data == nullptr || in->size <= 0) {
        ret_val = nullptr;
    } else {

        const uint64_t orig = ZSTD_getFrameContentSize(in->data, static_cast<size_t>(in->size));
        int32_t out_size{};
        if (orig == ZSTD_CONTENTSIZE_UNKNOWN || orig == ZSTD_CONTENTSIZE_ERROR) {
            out_size = in->size * 8 + 4096;
        }
        else {
            out_size = static_cast<int32_t>(orig);
        }

        uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(out_size)));
        if (out == nullptr) {
            ret_val = nullptr;
        } else {

            const size_t result = ZSTD_decompress(out, static_cast<size_t>(out_size), in->data, static_cast<size_t>(in->size));
            if (ZSTD_isError(result) != 0) {
                aiml::rt::mem_release(out);
                ret_val = nullptr;
            } else {
                ret_val = make_cbuf(out, static_cast<int32_t>(result));
            }
        }
    }
    return ret_val;
}

char* aiml_compress_zstd_decompress_str(const AimlCompressBuffer* in) {
    return cbuf_to_str(aiml_compress_zstd_decompress(in));
}

/* ── lz4 ─────────────────────────────────────────────────────────────────── */
/*
 * Frame format: [4 bytes LE: original size] [compressed data]
 * This simple header is sufficient for our in-memory round-trips.
 */

AimlCompressBuffer* aiml_compress_lz4(const char* data, int32_t len) {
    AimlCompressBuffer* ret_val{};
    if (data == nullptr) {
        ret_val = nullptr;
    } else {
        int32_t in_len = resolve_len(data, len);

        const int32_t bound = LZ4_compressBound(in_len);
        if (bound <= 0) {
            ret_val = nullptr;
        } else {
            uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(bound) + 4));
            if (out == nullptr) {
                ret_val = nullptr;
            } else {

                /* Store original size as 4-byte LE header */
                aiml::rt::mem_copy(out, &in_len, 4);
                const int32_t comp_size = LZ4_compress_default(data, reinterpret_cast<char*>((&out[4])), in_len, bound);
                if (comp_size <= 0) {
                    aiml::rt::mem_release(out);
                    ret_val = nullptr;
                } else {
                    ret_val = make_cbuf(out, comp_size + 4);
                }
            }
        }
    }
    return ret_val;
}

AimlCompressBuffer* aiml_compress_lz4_decompress(const AimlCompressBuffer* in) {
    AimlCompressBuffer* ret_val{};
    if (in == nullptr || in->data == nullptr || in->size < 4) {
        ret_val = nullptr;
    } else {

        int32_t orig_size{};
        aiml::rt::mem_copy(&orig_size, in->data, 4);
        if (orig_size <= 0 || orig_size > 256 * 1024 * 1024) {
            ret_val = nullptr;
        } else {

            uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(orig_size)));
            if (out == nullptr) {
                ret_val = nullptr;
            } else {

                const int32_t result = LZ4_decompress_safe(reinterpret_cast<const char*>((&in->data[4])), reinterpret_cast<char*>(out),
                                                  in->size - 4, orig_size);
                if (result < 0) {
                    aiml::rt::mem_release(out);
                    ret_val = nullptr;
                } else {
                    ret_val = make_cbuf(out, result);
                }
            }
        }
    }
    return ret_val;
}

char* aiml_compress_lz4_decompress_str(const AimlCompressBuffer* in) {
    return cbuf_to_str(aiml_compress_lz4_decompress(in));
}

/* ══════════════════════════════════════════════════════════════════════════
 * tar.gz  (ustar format + gzip via zlib)
 * ════════════════════════════════════════════════════════════════════════ */

#define USTAR_BLOCK 512

namespace {
static void compute_tar_checksum(char hdr[USTAR_BLOCK]) {
    aiml::rt::mem_fill(&hdr[148], ' ', 8);
    uint32_t sum = 0;
    for (int32_t i = 0; i < USTAR_BLOCK; i++) {
        sum += static_cast<unsigned char>(hdr[i]);
    }
    aiml::rt::text_write(&hdr[148], 7, "%06o", sum);
    hdr[154] = '\0';
    hdr[155] = ' ';
}

static void fill_ustar_header(char hdr[USTAR_BLOCK], const char* name,
                               mode_t mode, uint64_t size,
                               time_t mtime, char type) {
    aiml::rt::mem_fill(hdr, 0, USTAR_BLOCK);
    aiml::rt::str_copy_n(hdr,          name, 99);
    aiml::rt::text_write(&hdr[100],  8,  "%07o",    static_cast<unsigned>((mode & 0xFFF)));
    aiml::rt::text_write(&hdr[108],  8,  "%07o",    0U);  /* uid */
    aiml::rt::text_write(&hdr[116],  8,  "%07o",    0U);  /* gid */
    aiml::rt::text_write(&hdr[124],  12, "%011llo",  static_cast<unsigned long long>(size));
    aiml::rt::text_write(&hdr[136],  12, "%011llo",  static_cast<unsigned long long>(static_cast<unsigned long>(mtime)));
    hdr[156] = type;
    aiml::rt::mem_copy(&hdr[257], "ustar", 5);
    hdr[263] = '0'; hdr[264] = '0';
    compute_tar_checksum(hdr);
}

/* Simple dynamic string vector */
typedef struct { char** items; int32_t n; int32_t cap; } StrVec;

static void sv_push(StrVec* v, const char* s) {
    if (v->n >= v->cap) {
        v->cap  = v->cap != 0 ? v->cap * 2 : 32;
        v->items = static_cast<char**>(aiml::rt::mem_resize(v->items, static_cast<size_t>(v->cap) * sizeof(char*)));
    }
    v->items[v->n] = aiml::rt::str_duplicate(s); ++v->n;
}

static void sv_free(StrVec* v) {
    for (int32_t i = 0; i < v->n; i++) { aiml::rt::mem_release(v->items[i]); }
    aiml::rt::mem_release(v->items);
    v->items = nullptr; v->n = 0; v->cap = 0;
}

/* Recursively collect dirs and regular files relative to base_root */
static void collect_entries(const char* base_root, const char* rel,
                             StrVec* dirs, StrVec* files) {
    std::array<char, 4096> full{};
    if (rel != nullptr && rel[0] != 0) {
        aiml::rt::text_write(full.data(), sizeof(full), "%s/%s", base_root, rel);
    }
    else {
        aiml::rt::text_write(full.data(), sizeof(full), "%s", base_root);
    }

    struct stat st;
    if (lstat(full.data(), &st) != 0) { return; }

    if (S_ISDIR(st.st_mode)) {
        if (rel != nullptr && rel[0] != 0) { sv_push(dirs, rel); }
        DIR* const d = opendir(full.data());
        if (d == nullptr) { return; }
        struct dirent* ent = nullptr;
        for (ent = readdir(d); ent != nullptr; ent = readdir(d)) {
            if (aiml::rt::str_compare(ent->d_name, ".") == 0 || aiml::rt::str_compare(ent->d_name, "..") == 0) { continue; }
            std::array<char, 4096> child{};
            if (rel != nullptr && rel[0] != 0) {
                aiml::rt::text_write(child.data(), sizeof(child), "%s/%s", rel, ent->d_name);
            }
            else {
                aiml::rt::text_write(child.data(), sizeof(child), "%s", ent->d_name);
            }
            collect_entries(base_root, child.data(), dirs, files);
        }
        static_cast<void>(closedir(d));
    } else if (S_ISREG(st.st_mode)) {
        if (rel != nullptr && rel[0] != 0) { sv_push(files, rel); }
    } else {
        // No other case.
    }
}

/* mkdir -p implementation */
static void mkdir_p(const char* path) {
    std::array<char, 4096> tmp{};
    aiml::rt::text_write(tmp.data(), sizeof(tmp), "%s", path);
    size_t len = aiml::rt::str_length(tmp.data());
    if (len > 0 && tmp[len - 1] == '/') { --len; tmp[len] = '\0'; }
    for (char* p = &tmp[1]; *p != 0; p++) {
        if (*p == '/') {
            *p = '\0';
            // EEXIST is the usual answer; a real failure shows when the file is opened.
            static_cast<void>(mkdir(tmp.data(), (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH)));
            *p = '/';
        }
    }
    static_cast<void>(mkdir(tmp.data(), (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH)));
}
}  // namespace

int32_t aiml_compress_tar_gz(const char* src, const char* dst) {
    if (src == nullptr || dst == nullptr) { return -1; }

    struct stat src_stat;
    if (lstat(src, &src_stat) != 0) { return -2; }

    /* Derive base_root (parent dir of src) and arc_name (name in archive) */
    std::array<char, 4096> base_root{};
    std::array<char, 256> arc_name{};
    const char* const slash = aiml::rt::str_find_last_char(src, '/');
    if (slash != nullptr && slash[1] != '\0') {
        const size_t plen = static_cast<size_t>((slash - src));
        aiml::rt::mem_copy(base_root.data(), src, plen);
        base_root[plen] = '\0';
        aiml::rt::text_write(arc_name.data(), sizeof(arc_name), "%s", &slash[1]);
    } else {
        aiml::rt::text_write(base_root.data(), sizeof(base_root), ".");
        aiml::rt::text_write(arc_name.data(),  sizeof(arc_name),  "%s", src);
    }

    const gzFile gz = gzopen(dst, "wb");
    if (gz == nullptr) { return -3; }

    std::array<char, USTAR_BLOCK> hdr{};
    std::array<char, USTAR_BLOCK> zero_block{};
    aiml::rt::mem_fill(zero_block.data(), 0, USTAR_BLOCK);
    // Every write is checked: a short write (full disk) or a member whose size
    // differs from its header leaves an archive that cannot be read back.
    bool failed = false;
    const auto put = [&](const void* data, size_t n) {
        if (!failed) {
            if (gzwrite(gz, data, static_cast<unsigned>(n)) != static_cast<int>(n)) { failed = true; }
        }
    };

    if (S_ISREG(src_stat.st_mode)) {
        fill_ustar_header(hdr.data(), arc_name.data(), src_stat.st_mode,
                          static_cast<uint64_t>(src_stat.st_size), src_stat.st_mtime, '0');
        put(hdr.data(), USTAR_BLOCK);

        FILE* const f = aiml::rt::file_open(src, "rb");
        if (f == nullptr) { static_cast<void>(gzclose(gz)); return -4; }
        std::array<char, 65536> buf{};
        size_t total = 0;
        size_t n{};
        for (n = aiml::rt::file_read(buf.data(), 1, sizeof(buf), f); n > 0; n = aiml::rt::file_read(buf.data(), 1, sizeof(buf), f)) {
            put(buf.data(), n);
            total += n;
        }
        static_cast<void>(aiml::rt::file_close(f));
        if (total != static_cast<uint64_t>(src_stat.st_size)) { failed = true; }
        const size_t pad = (USTAR_BLOCK - (total % USTAR_BLOCK)) % USTAR_BLOCK;
        if (pad > 0) { put(zero_block.data(), pad); }

    } else if (S_ISDIR(src_stat.st_mode)) {
        StrVec dirs = {};
        StrVec files = {};
        collect_entries(base_root.data(), arc_name.data(), &dirs, &files);

        /* Root directory entry */
        std::array<char, 260> dname{};
        aiml::rt::text_write(dname.data(), sizeof(dname), "%s/", arc_name.data());
        fill_ustar_header(hdr.data(), dname.data(), src_stat.st_mode, 0, src_stat.st_mtime, '5');
        put(hdr.data(), USTAR_BLOCK);

        for (int32_t i = 0; i < dirs.n; i++) {
            std::array<char, 4096> full{};
            aiml::rt::text_write(full.data(), sizeof(full), "%s/%s", base_root.data(), dirs.items[i]);
            struct stat st{};
            if (lstat(full.data(), &st) != 0) { failed = true; break; }
            aiml::rt::text_write(dname.data(), sizeof(dname), "%s/", dirs.items[i]);
            fill_ustar_header(hdr.data(), dname.data(), st.st_mode, 0, st.st_mtime, '5');
            put(hdr.data(), USTAR_BLOCK);
        }

        for (int32_t i = 0; i < files.n; i++) {
            std::array<char, 4096> full{};
            aiml::rt::text_write(full.data(), sizeof(full), "%s/%s", base_root.data(), files.items[i]);
            struct stat st{};
            if (lstat(full.data(), &st) != 0) { failed = true; break; }
            fill_ustar_header(hdr.data(), files.items[i], st.st_mode,
                              static_cast<uint64_t>(st.st_size), st.st_mtime, '0');
            put(hdr.data(), USTAR_BLOCK);
            FILE* const f = aiml::rt::file_open(full.data(), "rb");
            // The header above announced st_size bytes: a member that cannot be
            // read would leave the archive out of step.
            if (f == nullptr) { failed = true; break; }
            std::array<char, 65536> buf{};
            size_t total = 0;
            size_t n{};
            for (n = aiml::rt::file_read(buf.data(), 1, sizeof(buf), f); n > 0; n = aiml::rt::file_read(buf.data(), 1, sizeof(buf), f)) {
                put(buf.data(), n);
                total += n;
            }
            static_cast<void>(aiml::rt::file_close(f));
            if (total != static_cast<uint64_t>(st.st_size)) { failed = true; }
            const size_t pad = (USTAR_BLOCK - (total % USTAR_BLOCK)) % USTAR_BLOCK;
            if (pad > 0) { put(zero_block.data(), pad); }
        }

        sv_free(&dirs);
        sv_free(&files);
    } else {
        static_cast<void>(gzclose(gz));
        return -5; /* unsupported type */
    }

    /* Two zero end-of-archive blocks */
    put(zero_block.data(), USTAR_BLOCK);
    put(zero_block.data(), USTAR_BLOCK);
    if (gzclose(gz) != Z_OK) { failed = true; }
    if (failed) { static_cast<void>(unlink(dst)); return -6; }
    return 0;
}

// compress.untar_gz is compress.untar (spec/33_2 §3.7a): any compression, safe paths,
// links, long names and pax — the earlier ustar-only reader wrote "../" entries outside
// dst_dir and dropped names longer than 100 bytes.
int32_t aiml_compress_untar_gz(const char* src, const char* dst_dir) {
    return aiml_compress_untar(src, dst_dir);
}

/* ══════════════════════════════════════════════════════════════════════════
 * zip  (libzip)
 * ════════════════════════════════════════════════════════════════════════ */

namespace {
static void add_dir_to_zip(zip_t* za, const char* base_root, const char* rel_dir) {
    std::array<char, 4096> full{};
    if (rel_dir != nullptr && rel_dir[0] != 0) {
        aiml::rt::text_write(full.data(), sizeof(full), "%s/%s", base_root, rel_dir);
    }
    else {
        aiml::rt::text_write(full.data(), sizeof(full), "%s", base_root);
    }

    DIR* const d = opendir(full.data());
    if (d != nullptr) {

        struct dirent* ent = nullptr;
        for (ent = readdir(d); ent != nullptr; ent = readdir(d)) {
            if (aiml::rt::str_compare(ent->d_name, ".") == 0 || aiml::rt::str_compare(ent->d_name, "..") == 0) { continue; }

            std::array<char, 4096> child_rel{};
            if (rel_dir != nullptr && rel_dir[0] != 0) {
                aiml::rt::text_write(child_rel.data(), sizeof(child_rel), "%s/%s", rel_dir, ent->d_name);
            }
            else {
                aiml::rt::text_write(child_rel.data(), sizeof(child_rel), "%s", ent->d_name);
            }

            std::array<char, 4096> child_full{};
            aiml::rt::text_write(child_full.data(), sizeof(child_full), "%s/%s", full.data(), ent->d_name);

            struct stat st;
            if (lstat(child_full.data(), &st) != 0) { continue; }

            if (S_ISDIR(st.st_mode)) {
                std::array<char, 4096> dir_entry{};
                aiml::rt::text_write(dir_entry.data(), sizeof(dir_entry), "%s/", child_rel.data());
                // A directory entry only records the empty directory; its files follow anyway.
                static_cast<void>(zip_dir_add(za, dir_entry.data(), ZIP_FL_ENC_UTF_8));
                add_dir_to_zip(za, base_root, child_rel.data());
            } else if (S_ISREG(st.st_mode)) {
                zip_source_t* const zs = zip_source_file(za, child_full.data(), 0, -1);
                if (zs != nullptr) {
                    // On failure the source stays the caller's (libzip).
                    if (zip_file_add(za, child_rel.data(), zs, ZIP_FL_ENC_UTF_8 | ZIP_FL_OVERWRITE) < 0) { zip_source_free(zs); }
                }
            } else {
                // No other case.
            }
        }
        static_cast<void>(closedir(d));
    }
}
}  // namespace

int32_t aiml_compress_zip(const char* src, const char* dst) {
    if (src == nullptr || dst == nullptr) { return -1; }

    struct stat src_stat;
    if (lstat(src, &src_stat) != 0) { return -2; }

    int32_t err{};
    zip_t* const za = zip_open(dst, ZIP_CREATE | ZIP_TRUNCATE, &err);
    if (za == nullptr) { return -3; }

    if (S_ISREG(src_stat.st_mode)) {
        const char* const base = aiml::rt::str_find_last_char(src, '/');
        const char* const name = base != nullptr ? &base[1] : src;
        zip_source_t* const zs = zip_source_file(za, src, 0, -1);
        if (zs == nullptr) { zip_discard(za); return -6; }
        if (zip_file_add(za, name, zs, ZIP_FL_ENC_UTF_8 | ZIP_FL_OVERWRITE) < 0) {
            zip_source_free(zs);
            zip_discard(za);
            return -6;
        }

    } else if (S_ISDIR(src_stat.st_mode)) {
        const char* const slash    = aiml::rt::str_find_last_char(src, '/');
        const char* const arc_base = (slash != nullptr && slash[1] != '\0') ? &slash[1] : src;

        std::array<char, 4096> base_root{};
        if (slash != nullptr && slash[1] != '\0') {
            const size_t plen = static_cast<size_t>((slash - src));
            aiml::rt::mem_copy(base_root.data(), src, plen);
            base_root[plen] = '\0';
        } else {
            aiml::rt::text_write(base_root.data(), sizeof(base_root), ".");
        }

        std::array<char, 512> dir_entry{};
        aiml::rt::text_write(dir_entry.data(), sizeof(dir_entry), "%s/", arc_base);
        static_cast<void>(zip_dir_add(za, dir_entry.data(), ZIP_FL_ENC_UTF_8));
        add_dir_to_zip(za, base_root.data(), arc_base);
    } else {
        zip_discard(za);
        return -4;
    }

    if (zip_close(za) != 0) { return -5; }
    return 0;
}

int32_t aiml_compress_unzip(const char* src, const char* dst_dir) {
    int32_t ret_val{};
    if (src == nullptr || dst_dir == nullptr) {
        ret_val = -1;
    } else {

        int32_t err{};
        zip_t* const za = zip_open(src, ZIP_RDONLY, &err);
        if (za == nullptr) {
            ret_val = -2;
        } else {

            bool write_failed = false;
            const zip_int64_t count = zip_get_num_entries(za, 0);
            for (zip_int64_t i = 0; i < count; i++) {
                zip_stat_t st;
                if (zip_stat_index(za, static_cast<zip_uint64_t>(i), 0, &st) != 0) { continue; }
                if (st.name == nullptr) { continue; }

                /* Security: block path traversal */
                if (aiml::rt::str_find(st.name, "..") != nullptr) { continue; }

                std::array<char, 4096> out_path{};
                aiml::rt::text_write(out_path.data(), sizeof(out_path), "%s/%s", dst_dir, st.name);

                const size_t name_len = aiml::rt::str_length(st.name);
                if (name_len > 0 && st.name[name_len - 1] == '/') {
                    mkdir_p(out_path.data());
                } else {
                    /* Create parent directories */
                    std::array<char, 4096> parent{};
                    aiml::rt::text_write(parent.data(), sizeof(parent), "%s", out_path.data());
                    char* const sl = aiml::rt::str_find_last_char(parent.data(), '/');
                    if (sl != nullptr) { *sl = '\0'; mkdir_p(parent.data()); }

                    zip_file_t* const zf = zip_fopen_index(za, static_cast<zip_uint64_t>(i), 0);
                    if (zf == nullptr) { continue; }

                    FILE* const f = aiml::rt::file_open(out_path.data(), "wb");
                    if (f == nullptr) {
                        write_failed = true;
                    } else {
                        std::array<char, 65536> buf{};
                        zip_int64_t n{};
                        for (n = zip_fread(zf, buf.data(), sizeof(buf)); n > 0; n = zip_fread(zf, buf.data(), sizeof(buf))) {
                            if (aiml::rt::file_write(buf.data(), 1, static_cast<size_t>(n), f) != static_cast<size_t>(n)) { write_failed = true; break; }
                        }
                        if (n < 0) { write_failed = true; }
                        if (aiml::rt::file_close(f) != 0) { write_failed = true; }
                    }
                    static_cast<void>(zip_fclose(zf));
                }
            }

            static_cast<void>(zip_close(za));
            ret_val = write_failed ? -3 : 0;
        }
    }
    return ret_val;
}

/* ── Archive traversal ──────────────────────────────────────────────────── */

static_assert(sizeof(AimlZipEntry) == 40, "AimlZipEntry size mismatch");
static_assert(sizeof(AimlTarEntry) == 24, "AimlTarEntry size mismatch");
static_assert(offsetof(AimlZipEntry, name)            == 0,  "");
static_assert(offsetof(AimlZipEntry, size)            == 8,  "");
static_assert(offsetof(AimlZipEntry, compressed_size) == 16, "");
static_assert(offsetof(AimlZipEntry, is_dir)          == 24, "");
static_assert(offsetof(AimlZipEntry, crc32)           == 28, "");
static_assert(offsetof(AimlZipEntry, method)          == 32, "");
static_assert(offsetof(AimlTarEntry, name)   == 0,  "");
static_assert(offsetof(AimlTarEntry, size)   == 8,  "");
static_assert(offsetof(AimlTarEntry, is_dir) == 16, "");
static_assert(offsetof(AimlTarEntry, mode)   == 20, "");

/* AimlListRaw mirrors AIML list struct: { i32 size, i32 capacity, void** data } */
namespace {
struct AimlArchiveListRaw {
    int32_t  size;
    int32_t  capacity;
    void**   data;
};
}  // namespace

extern "C" void aiml_compress_zip_entries_fill(const char* path, void* list_ptr) {
    if (path == nullptr || list_ptr == nullptr) { return; }
    AimlArchiveListRaw* const list = static_cast<AimlArchiveListRaw*>(list_ptr);

    int32_t err = 0;
    zip_t* const za = zip_open(path, ZIP_RDONLY, &err);
    if (za == nullptr) { return; }

    const int64_t n = zip_get_num_entries(za, 0);
    if (n <= 0) { zip_discard(za); return; }

    /* Allocate pointer array */
    void** const data = static_cast<void**>(aiml::rt::mem_alloc(static_cast<size_t>(n) * sizeof(void*)));
    if (data == nullptr) { zip_discard(za); return; }
    int32_t count = 0;

    for (int64_t i = 0; i < n; i++) {
        struct zip_stat st;
        zip_stat_init(&st);
        if (zip_stat_index(za, static_cast<zip_uint64_t>(i), 0, &st) != 0) { continue; }

        AimlZipEntry* const e = static_cast<AimlZipEntry*>(aiml::rt::mem_alloc(sizeof(AimlZipEntry)));
        if (e == nullptr) { continue; }

        const size_t nlen = st.name != nullptr ? aiml::rt::str_length(st.name) : 0;
        e->name = aiml_str_dup(st.name != nullptr ? st.name : "");   // spec/61 §7: owned rc string
        if (e->name == nullptr) { aiml::rt::mem_release(e); continue; }

        e->size            = ((st.valid & ZIP_STAT_SIZE) != 0)      ? static_cast<int64_t>(st.size)      : 0;
        e->compressed_size = ((st.valid & ZIP_STAT_COMP_SIZE) != 0) ? static_cast<int64_t>(st.comp_size) : 0;
        e->is_dir          = (nlen > 0 && e->name[nlen - 1] == '/') ? 1 : 0;
        e->crc32           = ((st.valid & ZIP_STAT_CRC) != 0)       ? static_cast<int32_t>(st.crc)       : 0;
        e->method          = ((st.valid & ZIP_STAT_COMP_METHOD) != 0) ? static_cast<int32_t>(st.comp_method) : 0;
        e->_pad            = 0;

        data[count] = e; ++count;
    }
    zip_discard(za);   // opened read-only: nothing to write back

    /* Replace list data */
    aiml::rt::mem_release(list->data);
    list->data     = data;
    list->size     = count;
    list->capacity = static_cast<int32_t>(n);
}

extern "C" void aiml_compress_tar_entries_fill(const char* path, void* list_ptr) {
    if (path == nullptr || list_ptr == nullptr) { return; }
    AimlArchiveListRaw* const list = static_cast<AimlArchiveListRaw*>(list_ptr);

    const gzFile gz = gzopen(path, "rb");
    if (gz == nullptr) { return; }

    int32_t   cap   = 16;
    void** data = static_cast<void**>(aiml::rt::mem_alloc(static_cast<size_t>(cap) * sizeof(void*)));
    int32_t   count = 0;
    char  hdr[USTAR_BLOCK]{};
    int32_t   zero_count = 0;

    for (;;) {
        if (gzread(gz, hdr, USTAR_BLOCK) != USTAR_BLOCK) { break; }

        bool all_zero = true;
        for (int32_t i = 0; i < USTAR_BLOCK; i++) { if (hdr[i] != 0) { all_zero = false; break; } }
        if (all_zero) { if (++zero_count >= 2) { break; } continue; }
        zero_count = 0;

        std::array<char, 101> name{};
        aiml::rt::mem_copy(name.data(), hdr, 100);
        const uint64_t sz   = static_cast<uint64_t>(aiml::rt::text_to_ulong_long(&hdr[124], nullptr, 8));
        const uint32_t mode = static_cast<uint32_t>(aiml::rt::text_to_ulong_long(&hdr[100], nullptr, 8));
        const char     type = hdr[156];

        AimlTarEntry* const e = static_cast<AimlTarEntry*>(aiml::rt::mem_alloc(sizeof(AimlTarEntry)));
        if (e == nullptr) { break; }
        e->name   = aiml_str_dup(name.data());   // spec/61 §7: owned rc string
        e->size   = static_cast<int64_t>(sz);
        e->is_dir = (type == '5') ? 1 : 0;
        e->mode   = static_cast<int32_t>(mode);

        if (count >= cap) {
            cap *= 2;
            void** const nd = static_cast<void**>(aiml::rt::mem_resize(data, static_cast<size_t>(cap) * sizeof(void*)));
            if (nd == nullptr) { aiml_str_decref(e->name); aiml::rt::mem_release(e); break; }
            data = nd;
        }
        data[count] = e; ++count;

        /* Skip data blocks without reading content */
        const uint64_t data_blocks = (sz + USTAR_BLOCK - 1) / USTAR_BLOCK;
        char skip[USTAR_BLOCK]{};
        for (uint64_t i = 0; i < data_blocks; i++) {
            if (gzread(gz, skip, USTAR_BLOCK) != USTAR_BLOCK) { break; }
        }
    }
    static_cast<void>(gzclose(gz));   // read only

    aiml::rt::mem_release(list->data);
    list->data     = data;
    list->size     = count;
    list->capacity = cap;
}
