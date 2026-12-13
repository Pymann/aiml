// bytes_runtime.cpp — binary helpers on buffer<u8> (spec/68).
//
// Every function that returns a buffer hands out a malloc'd 24-byte header
// { i32 size, i32 cap, i32 read, i32 write, u8* data } (the AimlBufRaw /
// AimlCompressBuffer layout).  The compiler moves it into a buffer value
// (memV3: a fresh buffer handle) and frees the header — the same ownership
// move as io.read_bytes / base64.decode.  Inputs arrive as (data, len): the
// compiler extracts both from the buffer value, so nothing here relies on NULs.
//
// The functions are mechanisms (git and OCI tooling need them, so do others):
//   slice / concat / u8 / find / be32 / from_be32 / hex / text — byte access
//   read_file                                                  — whole file
//   zlib / zlib_at + zlib_consumed                             — zlib streams
//   crc32 / compare                                            — pack index work
//   delta_apply                                                — git pack delta
//   sha1 is a hash.<algo> (hash_runtime.cpp).
//
// Invalid ranges never read out of bounds: they yield an empty buffer / -1.

#include "string_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "bytes_runtime.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <string>
#include <zlib.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <vector>


namespace {

struct BufHdr { int32_t size; int32_t capacity; int32_t read_idx; int32_t write_idx; uint8_t* data; };

BufHdr* make_hdr(const uint8_t* src, int64_t len) {
    BufHdr* const h = static_cast<BufHdr*>(aiml::rt::mem_alloc_zeroed(1, sizeof(BufHdr)));
    if (h == nullptr) { return nullptr; }
    if (len < 0 || len > INT32_MAX) { len = 0; }
    if (len > 0) {
        h->data = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(len)));
        if (h->data == nullptr) { h->size = 0; return h; }
        if (src != nullptr) { aiml::rt::mem_copy(h->data, src, static_cast<size_t>(len)); }
    }
    h->write_idx = static_cast<int32_t>(len); h->capacity = h->write_idx; h->size = h->capacity;
    return h;
}

// Takes ownership of `data` (malloc'd).
BufHdr* adopt_hdr(uint8_t* data, int64_t len) {
    BufHdr* const h = static_cast<BufHdr*>(aiml::rt::mem_alloc_zeroed(1, sizeof(BufHdr)));
    BufHdr* ret_val{};
    if (h == nullptr) {
        aiml::rt::mem_release(data);
        ret_val = nullptr;
    } else {
        h->data = data;
        h->write_idx = static_cast<int32_t>(len); h->capacity = h->write_idx; h->size = h->capacity;
        ret_val = h;
    }
    return ret_val;
}

bool in_range(int32_t len, int64_t off, int64_t n) {
    return off >= 0 && n >= 0 && off <= len && n <= static_cast<int64_t>(len) - off;
}

char* managed_str(const char* s, size_t n) {
    char* const out = aiml_str_alloc(n);
    if (out != nullptr && n != 0) { aiml::rt::mem_copy(out, s, n); }
    if (out != nullptr) { out[n] = '\0'; }
    return out;
}

thread_local int64_t g_zlib_consumed = -1;

}  // namespace

extern "C" {

// bytes.slice(buf, off, len) — copy of [off, off+len); len < 0 = to the end.
void* aiml_bytes_slice(const uint8_t* data, int32_t size, int64_t off, int64_t n) {
    if (n < 0) { n = static_cast<int64_t>(size) - off; }
    void* ret_val{};
    if (data == nullptr || !in_range(size, off, n)) {
        ret_val = make_hdr(nullptr, 0);
    } else {
        ret_val = make_hdr(&data[off], n);
    }
    return ret_val;
}

// bytes.concat(a, b)
void* aiml_bytes_concat(const uint8_t* a, int32_t alen, const uint8_t* b, int32_t blen) {
    if (alen < 0) { alen = 0; }
    if (blen < 0) { blen = 0; }
    const int64_t total = static_cast<int64_t>(alen) + blen;
    void* ret_val{};
    if (total > INT32_MAX) {
        ret_val = make_hdr(nullptr, 0);
    } else {
        BufHdr* const h = make_hdr(nullptr, total);
        if (h == nullptr || h->data == nullptr) {
            ret_val = h;
        } else {
            if (alen != 0 && a != nullptr) { aiml::rt::mem_copy(h->data, a, static_cast<size_t>(alen)); }
            if (blen != 0 && b != nullptr) { aiml::rt::mem_copy(&h->data[alen], b, static_cast<size_t>(blen)); }
            ret_val = h;
        }
    }
    return ret_val;
}

// bytes.u8(buf, idx) → 0..255, or -1 outside.
int32_t aiml_bytes_u8(const uint8_t* data, int32_t size, int64_t idx) {
    int32_t ret_val = -1;
    if (data != nullptr && !(idx < 0) && !(idx >= size)) {
        ret_val = data[idx];
    }
    return ret_val;
}

// bytes.find(buf, byte, from) → first index ≥ from holding `byte`, or -1.
int64_t aiml_bytes_find(const uint8_t* data, int32_t size, int32_t byte, int64_t from) {
    int64_t ret_val = -1;
    if (data != nullptr && !(from < 0) && !(from >= size)) {
        const void* const hit = aiml::rt::mem_find_byte(&data[from], byte & 0xff, static_cast<size_t>(size - from));
        ret_val = hit != nullptr ? static_cast<const uint8_t*>(hit) - data : -1;
    }
    return ret_val;
}

// bytes.be32(buf, off) → unsigned 32-bit big-endian value, or -1 outside.
int64_t aiml_bytes_be32(const uint8_t* data, int32_t size, int64_t off) {
    int64_t ret_val = -1;
    if (data != nullptr && in_range(size, off, 4)) {
        const uint8_t* const p = &data[off];
        ret_val = (static_cast<int64_t>(p[0]) << 24) | (static_cast<int64_t>(p[1]) << 16) | (static_cast<int64_t>(p[2]) << 8) | p[3];
    }
    return ret_val;
}

// bytes.from_be32(value) → 4 bytes, big-endian.
void* aiml_bytes_from_be32(int64_t v) {
    const std::array<uint8_t, 4> b = { static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16),
                                       static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v) };
    return make_hdr(b.data(), b.size());
}

// bytes.from_u8(value) → 1 byte.
void* aiml_bytes_from_u8(int32_t v) {
    const uint8_t b = static_cast<uint8_t>(v);
    return make_hdr(&b, 1);
}

// bytes.to_hex(buf, off, len) → lower-case hex; "" for an invalid range.
char* aiml_bytes_to_hex(const uint8_t* data, int32_t size, int64_t off, int64_t n) {
    if (n < 0) { n = static_cast<int64_t>(size) - off; }
    char* ret_val{};
    if (data == nullptr || !in_range(size, off, n)) {
        ret_val = managed_str("", 0);
    } else {
        static const char* digits = "0123456789abcdef";
        std::string out;
        out.resize(static_cast<size_t>(n) * 2);
        for (int64_t i = 0; i < n; ++i) {
            out[2 * i] = digits[data[off + i] >> 4];
            out[2 * i + 1] = digits[data[off + i] & 15];
        }
        ret_val = managed_str(out.data(), out.size());
    }
    return ret_val;
}

// bytes.from_hex(text) → bytes; empty for odd length or a non-hex digit.
void* aiml_bytes_from_hex(const char* s) {
    if (s == nullptr) { return make_hdr(nullptr, 0); }
    const size_t n = aiml::rt::str_length(s);
    if ((n % 2) != 0) { return make_hdr(nullptr, 0); }
    std::string out(n / 2, '\0');
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') { return c - '0'; }
        if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
        if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
        return -1;
    };
    for (size_t i = 0; i < n / 2; ++i) {
        const int32_t hi = val(s[2 * i]);
        const int32_t lo = val(s[2 * i + 1]);
        if (hi < 0 || lo < 0) { return make_hdr(nullptr, 0); }
        out[i] = static_cast<char>((hi << 4) | lo);
    }
    return make_hdr(reinterpret_cast<const uint8_t*>(out.data()), static_cast<int64_t>(out.size()));
}

// bytes.from_string(text) → its bytes (no terminator).
void* aiml_bytes_from_string(const char* s) {
    return make_hdr(reinterpret_cast<const uint8_t*>(s != nullptr ? s : ""), s != nullptr ? static_cast<int64_t>(aiml::rt::str_length(s)) : 0);
}

// bytes.text(buf, off, len) → string of that range (stops at a NUL, like every aiml string).
char* aiml_bytes_text(const uint8_t* data, int32_t size, int64_t off, int64_t n) {
    if (n < 0) { n = static_cast<int64_t>(size) - off; }
    char* ret_val{};
    if (data == nullptr || !in_range(size, off, n)) {
        ret_val = managed_str("", 0);
    } else {
        const void* const nul = aiml::rt::mem_find_byte(&data[off], 0, static_cast<size_t>(n));
        if (nul != nullptr) { n = static_cast<const uint8_t*>(nul) - (&data[off]); }
        ret_val = managed_str(reinterpret_cast<const char*>(&data[off]), static_cast<size_t>(n));
    }
    return ret_val;
}

// bytes.read_file(path) → whole file; empty when missing/unreadable (or > 2 GiB).
void* aiml_bytes_read_file(const char* path) {
    if (path == nullptr) { return make_hdr(nullptr, 0); }
    FILE* const f = aiml::rt::file_open(path, "rb");
    if (f == nullptr) { return make_hdr(nullptr, 0); }
    if (aiml::rt::file_seek(f, 0, SEEK_END) != 0) { static_cast<void>(aiml::rt::file_close(f)); return make_hdr(nullptr, 0); }
    const intptr_t len = aiml::rt::file_tell(f);
    bool rewound = len >= 0 && len <= INT32_MAX;
    if (rewound) { rewound = aiml::rt::file_seek(f, 0, SEEK_SET) == 0; }
    if (!rewound) { static_cast<void>(aiml::rt::file_close(f)); return make_hdr(nullptr, 0); }
    BufHdr* const h = make_hdr(nullptr, len);
    bool short_read = false;
    if (h != nullptr && h->data != nullptr && len > 0) {
        short_read = aiml::rt::file_read(h->data, 1, static_cast<size_t>(len), f) != static_cast<size_t>(len);
    }
    if (short_read) {
        aiml::rt::mem_release(h->data); h->data = nullptr; h->size = 0; h->capacity = 0; h->write_idx = 0;
    }
    static_cast<void>(aiml::rt::file_close(f));
    return h;
}

// compress.zlib_bytes(buf, level) → zlib stream of exactly the buffer's bytes.
void* aiml_bytes_zlib(const uint8_t* data, int32_t size, int32_t level) {
    if (size < 0) { size = 0; }
    uLongf bound = compressBound(static_cast<uLong>(size));
    uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(bound != 0 ? bound : 1));
    void* ret_val{};
    if (out == nullptr) {
        ret_val = make_hdr(nullptr, 0);
    } else {
        const int32_t lv = (level <= 0 || level > 9) ? Z_DEFAULT_COMPRESSION : level;
        if (compress2(out, &bound, data != nullptr ? data : reinterpret_cast<const uint8_t*>(""), static_cast<uLong>(size), lv) != Z_OK) {
            aiml::rt::mem_release(out);
            ret_val = make_hdr(nullptr, 0);
        } else {
            ret_val = adopt_hdr(out, static_cast<int64_t>(bound));
        }
    }
    return ret_val;
}

// compress.zlib_at(buf, off) — inflate ONE zlib stream starting at `off` and
// stop at its end (git packs put streams back to back without lengths).
// compress.zlib_consumed() then tells how many input bytes the stream took
// (-1 after an error).  Empty buffer on error.
void* aiml_bytes_zlib_at(const uint8_t* data, int32_t size, int64_t off) {
    g_zlib_consumed = -1;
    if (data == nullptr || off < 0 || off >= size) { return make_hdr(nullptr, 0); }
    z_stream zs;
    aiml::rt::mem_fill(&zs, 0, sizeof(zs));
    if (inflateInit(&zs) != Z_OK) { return make_hdr(nullptr, 0); }
    zs.next_in = const_cast<Bytef*>(&data[off]);
    zs.avail_in = static_cast<uInt>(size - off);
    size_t cap = 4096;
    size_t used = 0;
    uint8_t* out = static_cast<uint8_t*>(aiml::rt::mem_alloc(cap));
    int32_t rc = Z_OK;
    while (out != nullptr) {
        if (used == cap) {
            if (cap > static_cast<size_t>(INT32_MAX) / 2) { aiml::rt::mem_release(out); out = nullptr; break; }
            uint8_t* const grown = static_cast<uint8_t*>(aiml::rt::mem_resize(out, cap * 2));
            if (grown == nullptr) { aiml::rt::mem_release(out); out = nullptr; break; }
            out = grown; cap *= 2;
        }
        zs.next_out = &out[used];
        zs.avail_out = static_cast<uInt>(cap - used);
        rc = inflate(&zs, Z_NO_FLUSH);
        used = cap - zs.avail_out;
        if (rc == Z_STREAM_END) { break; }
        if (rc != Z_OK) { break; }
        if (zs.avail_in == 0 && zs.avail_out != 0) { rc = Z_DATA_ERROR; break; }  // truncated
    }
    const int64_t consumed = static_cast<int64_t>(zs.total_in);
    static_cast<void>(inflateEnd(&zs));
    if (out == nullptr || rc != Z_STREAM_END) { aiml::rt::mem_release(out); return make_hdr(nullptr, 0); }
    g_zlib_consumed = consumed;
    return adopt_hdr(out, static_cast<int64_t>(used));
}

int64_t aiml_bytes_zlib_consumed() { return g_zlib_consumed; }

// bytes.crc32(buf, off, len) → CRC-32 (zlib) of the range as an unsigned value; -1 outside.
int64_t aiml_bytes_crc32(const uint8_t* data, int32_t size, int64_t off, int64_t n) {
    if (n < 0) { n = static_cast<int64_t>(size) - off; }
    int64_t ret_val = -1;
    if (in_range(size, off, n)) {
        uLong c = crc32(0L, Z_NULL, 0);
        if (n > 0 && data != nullptr) { c = crc32(c, &data[off], static_cast<uInt>(n)); }
        ret_val = static_cast<int64_t>(c);
    }
    return ret_val;
}

// bytes.compare(a, a_off, b, b_off, len) → -1 / 0 / 1 (memcmp order); 2 when a range is outside.
int32_t aiml_bytes_compare(const uint8_t* a, int32_t alen, int64_t aoff,
                           const uint8_t* b, int32_t blen, int64_t boff, int64_t n) {
    if (!in_range(alen, aoff, n) || !in_range(blen, boff, n) || (n > 0 && (a == nullptr || b == nullptr))) { return 2; }
    const int32_t r = n > 0 ? aiml::rt::mem_compare(&a[aoff], &b[boff], static_cast<size_t>(n)) : 0;
    return r < 0 ? -1 : (r > 0 ? 1 : 0);
}

// bytes.delta_apply(base, delta) — git pack delta (pack-format.txt
// "Deltified representation"): two size varints, then copy (MSB set) and
// insert (1..127) instructions.  Empty buffer when the delta is malformed or
// does not fit the base.
void* aiml_bytes_delta_apply(const uint8_t* base, int32_t base_len, const uint8_t* delta, int32_t delta_len) {
    if (delta == nullptr || delta_len <= 0) { return make_hdr(nullptr, 0); }
    int64_t pos = 0;
    auto varint = [&](int64_t& out) -> bool {
        out = 0; int32_t shift = 0;
        while (pos < delta_len) {
            uint8_t c = delta[pos++];
            out |= static_cast<int64_t>(c & 0x7f) << shift;
            if (!((c & 0x80) != 0)) { return true; }
            shift += 7;
            if (shift > 56) { return false; }
        }
        return false;
    };
    int64_t src_size = 0;
    int64_t dst_size = 0;
    bool sizes_read = varint(src_size);
    if (sizes_read) { sizes_read = varint(dst_size); }
    if (!sizes_read) { return make_hdr(nullptr, 0); }
    if (src_size != base_len || dst_size < 0 || dst_size > INT32_MAX) { return make_hdr(nullptr, 0); }
    uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(dst_size != 0 ? static_cast<size_t>(dst_size) : 1));
    if (out == nullptr) { return make_hdr(nullptr, 0); }
    // Applies the instructions to out; false on a malformed delta.
    const auto apply = [&]() -> bool {
        int64_t w = 0;
        while (pos < delta_len) {
            const uint8_t op = delta[pos++];
            if ((op & 0x80) != 0) {
                int64_t cp_off = 0;
                int64_t cp_len = 0;
                for (int32_t i = 0; i < 4; ++i) {
                    if ((op & (1 << i)) != 0) { if (pos >= delta_len) { return false; } cp_off |= static_cast<int64_t>(delta[pos]) << (8 * i); ++pos; }
                }
                for (int32_t i = 0; i < 3; ++i) {
                    if ((op & (0x10 << i)) != 0) { if (pos >= delta_len) { return false; } cp_len |= static_cast<int64_t>(delta[pos]) << (8 * i); ++pos; }
                }
                if (cp_len == 0) { cp_len = 0x10000; }
                if (base == nullptr || cp_off < 0 || cp_off + cp_len > base_len || w + cp_len > dst_size) { return false; }
                aiml::rt::mem_copy(&out[w], &base[cp_off], static_cast<size_t>(cp_len));
                w += cp_len;
            } else if (op != 0) {
                if (pos + op > delta_len || w + op > dst_size) { return false; }
                aiml::rt::mem_copy(&out[w], &delta[pos], op);
                pos += op; w += op;
            } else {
                return false;  // opcode 0 is reserved
            }
        }
        return w == dst_size;
    };
    if (apply()) { return adopt_hdr(out, dst_size); }
    aiml::rt::mem_release(out);
    return make_hdr(nullptr, 0);
}

}  // extern "C"

// ---------------------------------------------------------------------------
// fsmeta.* — file metadata a byte-level snapshot of a filesystem needs
// (layer tooling: ownership, mode bits, device nodes, xattrs, mtimes).
// Nothing follows symlinks: every call acts on the link itself.

extern "C" {

// fsmeta.stat(path, field) → i64 from lstat; -1 when the path is missing.
//   0 st_mode (type + permission bits)  1 uid  2 gid  3 rdev major  4 rdev minor
//   5 mtime s  6 mtime ns  7 size  8 nlink  9 inode  10 device
int64_t aiml_fsmeta_stat(const char* p, int32_t field) {
    if (p == nullptr) { return -1; }
    struct stat st;
    if (lstat(p, &st) != 0) { return -1; }
    switch (field) {
        case 0: return static_cast<int64_t>(st.st_mode);
        case 1: return static_cast<int64_t>(st.st_uid);
        case 2: return static_cast<int64_t>(st.st_gid);
        case 3: return static_cast<int64_t>(major(st.st_rdev));
        case 4: return static_cast<int64_t>(minor(st.st_rdev));
        case 5: return static_cast<int64_t>(st.st_mtim.tv_sec);
        case 6: return static_cast<int64_t>(st.st_mtim.tv_nsec);
        case 7: return static_cast<int64_t>(st.st_size);
        case 8: return static_cast<int64_t>(st.st_nlink);
        case 9: return static_cast<int64_t>(st.st_ino);
        case 10: return static_cast<int64_t>(st.st_dev);
        default: return -1;
    }
}

// fsmeta.chmod(path, mode) → 0 / -1 (permission bits incl. setuid/setgid/sticky;
// a symlink has none — 0 without touching it).
int32_t aiml_fsmeta_chmod(const char* p, int64_t mode) {
    int32_t ret_val{};
    if (p == nullptr) {
        ret_val = -1;
    } else {
        struct stat st;
        if (lstat(p, &st) != 0) {
            ret_val = -1;
        } else {
            if (S_ISLNK(st.st_mode)) {
                ret_val = 0;
            } else {
                ret_val = chmod(p, static_cast<mode_t>(mode & 0xFFF)) == 0 ? 0 : -1;
            }
        }
    }
    return ret_val;
}

// fsmeta.chown(path, uid, gid) → 0 / -1 (lchown; -1 keeps that id).
int32_t aiml_fsmeta_chown(const char* p, int64_t uid, int64_t gid) {
    int32_t ret_val = -1;
    if (p != nullptr) {
        ret_val = lchown(p, static_cast<uid_t>(uid), static_cast<gid_t>(gid)) == 0 ? 0 : -1;
    }
    return ret_val;
}

// fsmeta.mknod(path, mode, major, minor) → 0 / -1; mode carries the type
// (S_IFCHR 0020000, S_IFBLK 0060000, S_IFIFO 0010000, S_IFSOCK 0140000).
int32_t aiml_fsmeta_mknod(const char* p, int64_t mode, int64_t maj, int64_t min) {
    int32_t ret_val = -1;
    if (p != nullptr) {
        ret_val = mknod(p, static_cast<mode_t>(mode), makedev(static_cast<unsigned>(maj), static_cast<unsigned>(min))) == 0 ? 0 : -1;
    }
    return ret_val;
}

// fsmeta.set_mtime(path, sec, nsec) → 0 / -1 (atime set to the same).
int32_t aiml_fsmeta_set_mtime(const char* p, int64_t sec, int64_t nsec) {
    int32_t ret_val = -1;
    if (p != nullptr) {
        struct timespec ts[2];
        ts[1].tv_sec = static_cast<time_t>(sec); ts[0].tv_sec = ts[1].tv_sec;
        ts[1].tv_nsec = static_cast<long>(nsec); ts[0].tv_nsec = ts[1].tv_nsec;
        ret_val = utimensat(AT_FDCWD, p, ts, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : -1;
    }
    return ret_val;
}

// fsmeta.xattrs(path) → string: the attribute names, sorted, one per line
// ("" for none or when the filesystem has no xattrs).
char* aiml_fsmeta_xattrs(const char* p) {
    char* ret_val{};
    if (p == nullptr) {
        ret_val = managed_str("", 0);
    } else {
        ssize_t n = llistxattr(p, nullptr, 0);
        if (n <= 0) {
            ret_val = managed_str("", 0);
        } else {
            std::vector<char> raw(static_cast<size_t>(n) + 1, 0);
            n = llistxattr(p, raw.data(), raw.size());
            if (n <= 0) {
                ret_val = managed_str("", 0);
            } else {
                std::vector<std::string> names;
                for (ssize_t i = 0; i < n;) {
                    std::string nm(&raw.data()[i]);
                    i += static_cast<ssize_t>(nm.size()) + 1;
                    if (!nm.empty()) { names.push_back(nm); }
                }
                for (size_t a = 1; a < names.size(); ++a) {
                    for (size_t b = a; b > 0 && names[b] < names[b - 1]; --b) { names[b].swap(names[b - 1]); }
                }
                std::string out;
                for (size_t k = 0; k < names.size(); ++k) { if (k != 0) { out += '\n'; } out += names[k]; }
                ret_val = managed_str(out.data(), out.size());
            }
        }
    }
    return ret_val;
}

// fsmeta.xattr_get(path, name) → buffer<u8> (empty when missing).
void* aiml_fsmeta_xattr_get(const char* p, const char* name) {
    void* ret_val{};
    if (p == nullptr || name == nullptr) {
        ret_val = make_hdr(nullptr, 0);
    } else {
        ssize_t n = lgetxattr(p, name, nullptr, 0);
        if (n <= 0) {
            ret_val = make_hdr(nullptr, 0);
        } else {
            std::vector<uint8_t> raw(static_cast<size_t>(n));
            n = lgetxattr(p, name, raw.data(), raw.size());
            if (n <= 0) {
                ret_val = make_hdr(nullptr, 0);
            } else {
                ret_val = make_hdr(raw.data(), n);
            }
        }
    }
    return ret_val;
}

// fsmeta.xattr_set(path, name, value) → 0 / -1.
int32_t aiml_fsmeta_xattr_set(const char* p, const char* name, const uint8_t* data, int32_t len) {
    int32_t ret_val = -1;
    if (p != nullptr && name != nullptr && !(len < 0)) {
        ret_val = lsetxattr(p, name, data != nullptr ? data : reinterpret_cast<const uint8_t*>(""), static_cast<size_t>(len), 0) == 0 ? 0 : -1;
    }
    return ret_val;
}

}  // extern "C"

// ---------------------------------------------------------------------------
// File streaming (spec/68 addendum, 2026-10-28): what a tool that writes and
// reads large archives needs without holding a file in memory — the OCI layer
// code of ufo (layers of many GB).  All return -1 on any error.

extern "C" {

// bytes.append_file(path, buf) → bytes written: append binary data (NULs included).
int64_t aiml_bytes_append_file(const char* path, const uint8_t* data, int32_t len) {
    int64_t ret_val = -1;
    if (path != nullptr && !(len < 0)) {
        FILE* const f = aiml::rt::file_open(path, "ab");
        if (f != nullptr) {
            const size_t w = len > 0 ? aiml::rt::file_write(data, 1, static_cast<size_t>(len), f) : 0;
            int32_t bad = aiml::rt::file_error(f);
            if (aiml::rt::file_close(f) != 0) { bad = 1; }
            ret_val = (bad != 0 || w != static_cast<size_t>(len)) ? -1 : static_cast<int64_t>(w);
        }
    }
    return ret_val;
}

// bytes.file_slice(path, off, len) → buffer<u8>: len bytes from off (shorter at EOF).
void* aiml_bytes_file_slice(const char* path, int64_t off, int64_t len) {
    void* ret_val{};
    if (path == nullptr || off < 0 || len < 0 || len > INT32_MAX) {
        ret_val = make_hdr(nullptr, 0);
    } else {
        FILE* const f = aiml::rt::file_open(path, "rb");
        if (f == nullptr) {
            ret_val = make_hdr(nullptr, 0);
        } else {
            if (fseeko(f, static_cast<off_t>(off), SEEK_SET) != 0) {
                static_cast<void>(aiml::rt::file_close(f));
                ret_val = make_hdr(nullptr, 0);
            } else {
                uint8_t* const out = static_cast<uint8_t*>(aiml::rt::mem_alloc(len != 0 ? static_cast<size_t>(len) : 1));
                if (out == nullptr) {
                    static_cast<void>(aiml::rt::file_close(f));
                    ret_val = make_hdr(nullptr, 0);
                } else {
                    const size_t got = len != 0 ? aiml::rt::file_read(out, 1, static_cast<size_t>(len), f) : 0;
                    static_cast<void>(aiml::rt::file_close(f));
                    ret_val = adopt_hdr(out, static_cast<int64_t>(got));
                }
            }
        }
    }
    return ret_val;
}

// bytes.copy_range(src, off, len, dst) → bytes appended to dst (len = -1: to EOF).
int64_t aiml_bytes_copy_range(const char* src, int64_t off, int64_t len, const char* dst) {
    if (src == nullptr || dst == nullptr || off < 0) { return -1; }
    FILE* const in = aiml::rt::file_open(src, "rb");
    if (in == nullptr) { return -1; }
    if (fseeko(in, static_cast<off_t>(off), SEEK_SET) != 0) { static_cast<void>(aiml::rt::file_close(in)); return -1; }
    FILE* const out = aiml::rt::file_open(dst, "ab");
    if (out == nullptr) { static_cast<void>(aiml::rt::file_close(in)); return -1; }
    static thread_local std::vector<uint8_t> chunk(1U << 16);
    int64_t done = 0;
    bool bad = false;
    while (len < 0 || done < len) {
        size_t want = chunk.size();
        if (len >= 0 && static_cast<int64_t>(want) > len - done) { want = static_cast<size_t>(len - done); }
        const size_t got = aiml::rt::file_read(chunk.data(), 1, want, in);
        if (got == 0) {
            const bool read_error = aiml::rt::file_error(in) != 0;
            if (read_error || len >= 0) { bad = (len >= 0 && done < len) || read_error; }
            break;
        }
        if (aiml::rt::file_write(chunk.data(), 1, got, out) != got) { bad = true; break; }
        done += static_cast<int64_t>(got);
    }
    static_cast<void>(aiml::rt::file_close(in));
    if (aiml::rt::file_close(out) != 0) { bad = true; }
    return bad ? -1 : done;
}

// bytes.gzip_file(src, dst, level) → compressed size.  Deterministic like
// `gzip -n`: no name, mtime 0, OS byte 3 (Unix) — same input, same bytes.
int64_t aiml_bytes_gzip_file(const char* src, const char* dst, int32_t level) {
    if (src == nullptr || dst == nullptr) { return -1; }
    FILE* const in = aiml::rt::file_open(src, "rb");
    if (in == nullptr) { return -1; }
    FILE* const out = aiml::rt::file_open(dst, "wb");
    if (out == nullptr) { static_cast<void>(aiml::rt::file_close(in)); return -1; }
    z_stream zs{};
    if (level < 0 || level > 9) { level = 6; }
    if (deflateInit2(&zs, level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) { static_cast<void>(aiml::rt::file_close(in)); static_cast<void>(aiml::rt::file_close(out)); return -1; }
    gz_header hdr{};
    hdr.os = 3;   // Unix, independent of the host
    if (deflateSetHeader(&zs, &hdr) != Z_OK) {
        static_cast<void>(deflateEnd(&zs)); static_cast<void>(aiml::rt::file_close(in)); static_cast<void>(aiml::rt::file_close(out)); return -1;
    }
    std::vector<uint8_t> ibuf(1U << 16);
    std::vector<uint8_t> obuf(1U << 16);
    int64_t total = 0;
    bool bad = false;
    int32_t flush = Z_NO_FLUSH;
    do {
        const size_t got = aiml::rt::file_read(ibuf.data(), 1, ibuf.size(), in);
        if (aiml::rt::file_error(in) != 0) { bad = true; break; }
        flush = aiml::rt::file_at_end(in) != 0 ? Z_FINISH : Z_NO_FLUSH;
        zs.next_in = ibuf.data();
        zs.avail_in = static_cast<uInt>(got);
        do {
            zs.next_out = obuf.data();
            zs.avail_out = static_cast<uInt>(obuf.size());
            if (deflate(&zs, flush) == Z_STREAM_ERROR) { bad = true; break; }
            const size_t have = obuf.size() - zs.avail_out;
            if (have != 0) {
                if (aiml::rt::file_write(obuf.data(), 1, have, out) != have) { bad = true; break; }
            }
            total += static_cast<int64_t>(have);
        } while (zs.avail_out == 0);
    } while (!bad && flush != Z_FINISH);
    static_cast<void>(deflateEnd(&zs));
    static_cast<void>(aiml::rt::file_close(in));
    if (aiml::rt::file_close(out) != 0) { bad = true; }
    return bad ? -1 : total;
}

// bytes.gunzip_file(src, dst) → uncompressed size (concatenated members too).
int64_t aiml_bytes_gunzip_file(const char* src, const char* dst) {
    if (src == nullptr || dst == nullptr) { return -1; }
    FILE* const in = aiml::rt::file_open(src, "rb");
    if (in == nullptr) { return -1; }
    FILE* const out = aiml::rt::file_open(dst, "wb");
    if (out == nullptr) { static_cast<void>(aiml::rt::file_close(in)); return -1; }
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 32) != Z_OK) { static_cast<void>(aiml::rt::file_close(in)); static_cast<void>(aiml::rt::file_close(out)); return -1; }
    std::vector<uint8_t> ibuf(1U << 16);
    std::vector<uint8_t> obuf(1U << 16);
    int64_t total = 0;
    bool bad = false;
    bool done = false;
    while (!done && !bad) {
        const size_t got = aiml::rt::file_read(ibuf.data(), 1, ibuf.size(), in);
        if (aiml::rt::file_error(in) != 0) { bad = true; break; }
        if (got == 0) { bad = true; break; }   // ended inside a stream
        zs.next_in = ibuf.data();
        zs.avail_in = static_cast<uInt>(got);
        while (zs.avail_in > 0 && !bad) {
            zs.next_out = obuf.data();
            zs.avail_out = static_cast<uInt>(obuf.size());
            const int32_t rc = inflate(&zs, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END) { bad = true; break; }
            const size_t have = obuf.size() - zs.avail_out;
            if (have != 0) {
                if (aiml::rt::file_write(obuf.data(), 1, have, out) != have) { bad = true; break; }
            }
            total += static_cast<int64_t>(have);
            if (rc == Z_STREAM_END) {
                if (zs.avail_in == 0) {
                    const int32_t c = aiml::rt::file_get_char(in);
                    if (c == EOF) { done = true; break; }
                    static_cast<void>(aiml::rt::file_unget_char(c, in));
                }
                if (inflateReset(&zs) != Z_OK) { bad = true; break; }   // another member follows
            }
        }
    }
    static_cast<void>(inflateEnd(&zs));
    static_cast<void>(aiml::rt::file_close(in));
    if (aiml::rt::file_close(out) != 0) { bad = true; }
    return bad ? -1 : total;
}

}  // extern "C"
