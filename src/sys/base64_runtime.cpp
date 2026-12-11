// base64 (spec/67_identity.md §2) — RFC 4648 standard and URL-safe alphabets.
//
// Encoding takes a string or (via the compiler) a buffer<u8> pointer+length, so
// one entry point covers text and binary (style guideline §1).  Decoding is
// strict about the alphabet and lenient about padding and whitespace (line
// breaks are common in PEM bodies and SAML POST values).
#include "string_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "identity_runtime.h"

#include <cstdlib>
#include <cstring>
#include <string>


namespace {

struct BufHeader { int32_t size; int32_t cap; int32_t rIdx; int32_t wIdx; char* data; };

int32_t sextet(unsigned char c, bool url) {
    const int32_t code = static_cast<int32_t>(c);
    if (c >= 'A' && c <= 'Z') { return code - static_cast<int32_t>('A'); }
    if (c >= 'a' && c <= 'z') { return code - static_cast<int32_t>('a') + 26; }
    if (c >= '0' && c <= '9') { return code - static_cast<int32_t>('0') + 52; }
    if (!url && c == '+') { return 62; }
    if (!url && c == '/') { return 63; }
    if (url && c == '-') { return 62; }
    if (url && c == '_') { return 63; }
    return -1;
}

std::string encode(const unsigned char* p, size_t n, bool url) {
    static const char kStd[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const char kUrl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char* const tbl = url ? kUrl : kStd;
    std::string out;
    out.reserve(((n + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 2 < n; i += 3) {
        const uint32_t v = (static_cast<uint32_t>(p[i]) << 16) | (static_cast<uint32_t>(p[i + 1]) << 8) | p[i + 2];
        out += tbl[(v >> 18) & 63]; out += tbl[(v >> 12) & 63];
        out += tbl[(v >> 6) & 63];  out += tbl[v & 63];
    }
    if (i < n) {
        uint32_t v = static_cast<uint32_t>(p[i]) << 16;
        if (i + 1 < n) { v |= static_cast<uint32_t>(p[i + 1]) << 8; }
        out += tbl[(v >> 18) & 63]; out += tbl[(v >> 12) & 63];
        if (i + 1 < n) { out += tbl[(v >> 6) & 63]; }
        else if (!url) { out += '='; } else {
            // No other case.
        }
        if (!url) { out += '='; }
    }
    return out;
}

// Returns false on any character outside the alphabet, misplaced padding or an
// impossible length (a single trailing sextet carries no whole byte).
bool decode(const char* s, bool url, std::string& out) {
    out.clear();
    if (s == nullptr) { return false; }
    uint32_t acc = 0;
    int32_t bits = 0;
    int32_t groupLen = 0;
    bool padding = false;
    size_t pads = 0;
    for (const char* c = s; *c != 0; ++c) {
        const unsigned char ch = static_cast<unsigned char>(*c);
        if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t') { continue; }
        if (ch == '=') { padding = true; ++pads; continue; }
        if (padding) { return false; }                 // data after padding
        const int32_t v = sextet(ch, url);
        if (v < 0) { return false; }
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        groupLen = (groupLen + 1) % 4;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((acc >> bits) & 0xFF);
        }
    }
    if (groupLen == 1) { return false; }
    if (pads > 2) { return false; }
    if (pads != 0 && (groupLen + pads) % 4 != 0) { return false; }
    return true;
}

char* managed(const std::string& s) {
    char* const d = aiml_str_alloc(s.size());
    if (d != nullptr && !s.empty()) { aiml::rt::mem_copy(d, s.data(), s.size()); }
    return d;
}

}  // namespace

extern "C" char* aiml_b64_encode(const void* data, int32_t len, int32_t url) {
    if (data == nullptr || len <= 0) { return aiml_str_alloc(0); }
    return managed(encode(static_cast<const unsigned char*>(data), static_cast<size_t>(len), url != 0));
}

extern "C" char* aiml_b64_encode_str(const char* s, int32_t url) {
    if (s == nullptr) { return aiml_str_alloc(0); }
    return managed(encode(reinterpret_cast<const unsigned char*>(s), aiml::rt::str_length(s), url != 0));
}

extern "C" void* aiml_b64_decode_buf(const char* s, int32_t url) {
    std::string bytes;
    if (!decode(s, url != 0, bytes)) { bytes.clear(); }
    BufHeader* const b = static_cast<BufHeader*>(aiml::rt::mem_alloc_zeroed(1, sizeof(BufHeader)));
    if (b == nullptr) { return nullptr; }
    b->data = static_cast<char*>(aiml::rt::mem_alloc(bytes.size() + 1));
    if (b->data == nullptr) { aiml::rt::mem_release(b); return nullptr; }
    if (!bytes.empty()) { aiml::rt::mem_copy(b->data, bytes.data(), bytes.size()); }
    b->data[bytes.size()] = '\0';
    b->wIdx = static_cast<int32_t>(bytes.size()); b->cap = b->wIdx; b->size = b->cap;
    return b;
}

extern "C" char* aiml_b64_decode_str(const char* s, int32_t url) {
    std::string bytes;
    if (!decode(s, url != 0, bytes)) { return nullptr; }
    return aiml_str_dup(bytes.c_str());
}
