// sha256.cpp — portable SHA-256 shared by native + WASM (see sha256.h).
//
// Compiled on both targets.  Owns `aiml_sha256_hex` (the workhorse) and
// `aiml_hash_sha256` (string form of hash.sha256).  The native OpenSSL file
// (hash_runtime.cpp) delegates its sha256 case here instead of defining its own,
// and the WASM glue (hash_wasm_runtime.cpp) does the same — one algorithm, no
// duplication, guaranteed-identical digests across web / native / ./media.

#include "sha256.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "hash_runtime.h"     // aiml_hash_sha256 (defined here, declared with the other hash entry points)
#include "string_runtime.h"   // aiml_str_alloc: refcounted result (rc-header, no Invalid-read/leak)
#include <array>
#include <cstddef>
#include <cstdio>   // aiml_sha256_file: block-wise reading

namespace {

using Block  = std::array<uint8_t, 64>;
using Digest = std::array<uint8_t, 32>;
struct Ctx { std::array<uint32_t, 8> state; uint64_t bitlen; Block data; uint32_t datalen; };

inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

void transform(Ctx* c, const Block& d) {
    static const std::array<uint32_t, 64> K = {
        0x428a2f98,0x71374491,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25b,0x59f111f1,0x923f82a4U,0xab1c5ed5U,
        0xd807aa98U,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
        0xe49b69c1U,0xefbe4786U,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92eU,0x92722c85U,
        0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
    };
    std::array<uint32_t, 64> m{};
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t j = i * 4;
        m[i] = (static_cast<uint32_t>(d[j]) << 24) | (static_cast<uint32_t>(d[j+1]) << 16) | (static_cast<uint32_t>(d[j+2]) << 8) | d[j+3];
    }
    for (uint32_t i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(m[i-15],7) ^ rotr(m[i-15],18) ^ (m[i-15] >> 3);
        const uint32_t s1 = rotr(m[i-2],17) ^ rotr(m[i-2],19) ^ (m[i-2] >> 10);
        m[i] = m[i-16] + s0 + m[i-7] + s1;
    }
    uint32_t a=c->state[0];
    uint32_t b=c->state[1];
    uint32_t cc=c->state[2];
    uint32_t dd=c->state[3];
    uint32_t e=c->state[4];
    uint32_t f=c->state[5];
    uint32_t g=c->state[6];
    uint32_t h=c->state[7];
    for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr(e,6) ^ rotr(e,11) ^ rotr(e,25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = h + S1 + ch + K[i] + m[i];
        const uint32_t S0 = rotr(a,2) ^ rotr(a,13) ^ rotr(a,22);
        const uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        const uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=dd+t1; dd=cc; cc=b; b=a; a=t1+t2;
    }
    c->state[0]+=a; c->state[1]+=b; c->state[2]+=cc; c->state[3]+=dd;
    c->state[4]+=e; c->state[5]+=f; c->state[6]+=g; c->state[7]+=h;
}

void init(Ctx* c) {
    c->datalen = 0; c->bitlen = 0;
    c->state[0]=0x6a09e667; c->state[1]=0xbb67ae85U; c->state[2]=0x3c6ef372; c->state[3]=0xa54ff53aU;
    c->state[4]=0x510e527f; c->state[5]=0x9b05688cU; c->state[6]=0x1f83d9ab; c->state[7]=0x5be0cd19;
}

void update(Ctx* c, const uint8_t* d, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        c->data[c->datalen] = d[i]; ++c->datalen;
        if (c->datalen == 64) { transform(c, c->data); c->bitlen += 512; c->datalen = 0; }
    }
}

void final(Ctx* c, Digest& hash) {
    uint32_t i = c->datalen;
    if (c->datalen < 56) { c->data[i] = 0x80; ++i; while (i < 56) { c->data[i] = 0x00; ++i; } }
    else { c->data[i] = 0x80; ++i; while (i < 64) { c->data[i] = 0x00; ++i; } transform(c, c->data); aiml::rt::mem_fill(c->data.data(), 0, 56); }
    c->bitlen += static_cast<uint64_t>(c->datalen) * 8;
    for (int32_t k = 7; k >= 0; --k) { c->data[56 + (7 - k)] = static_cast<uint8_t>((c->bitlen >> (k * 8))); }
    transform(c, c->data);
    for (i = 0; i < 4; ++i) {
        for (uint32_t j = 0; j < 8; ++j) {
            hash[i + j*4] = static_cast<uint8_t>((c->state[j] >> (24 - i*8)));
        }
    }
}

char* hex(const uint8_t* bytes, size_t len) {
    // spec/61: return a REFCOUNTED string (aiml_str_alloc → rc-header at ptr-8, NUL-terminated) —
    // aiml_sha256_hex/aiml_hash_sha256 feed the `hash.sha256` surface + card_art_uploader, whose
    // callers use aiml_str_incref/decref. A raw malloc buffer had no header, so those read/free 8
    // bytes before the allocation (Invalid read) and never released it (leak: auth legacy verify +
    // artwork upload, leak_probes/round3 §1). aiml_str_alloc allocates payload len*2 (+ NUL, rc=1).
    char* const s = aiml_str_alloc(len * 2);
    char* ret_val = nullptr;
    if (s != nullptr) {
        static const char* const hx = "0123456789abcdef";
        for (size_t i = 0; i < len; ++i) { s[i*2] = hx[bytes[i] >> 4]; s[i*2+1] = hx[bytes[i] & 0xF]; }
        s[len * 2] = '\0';
        ret_val = s;
    }
    return ret_val;
}

} // namespace

extern "C" {

char* aiml_sha256_hex(const void* data, int32_t len) {
    Ctx c; init(&c);
    if (data != nullptr && len > 0) { update(&c, static_cast<const uint8_t*>(data), static_cast<size_t>(len)); }
    Digest digest{};
    final(&c, digest);
    return hex(digest.data(), digest.size());
}

// String form of hash.sha256 (used by the REG_HASH1B "sha256" surface for a
// string arg).  Lives here so native + WASM share one implementation.
char* aiml_hash_sha256(const char* s) {
    return aiml_sha256_hex(s, s != nullptr ? static_cast<int32_t>(aiml::rt::str_length(s)) : 0);
}

// Content-address of a FILE, read in 1 MiB blocks: memory use is independent of
// the file size, so a multi-hundred-MB artifact can be hashed without holding it
// (hash.sha256(buffer) would need the whole content in RAM — see spec/33_1 and
// cosmos doc/spec/92 §92.4, which needs this for its CAS blob ids).
//
// Returns the 64-char lowercase hex digest, or an EMPTY string when the file
// cannot be opened or read — never null, so AIML callers never see a null
// string.  "" is unambiguous: an empty FILE hashes to e3b0c442….
char* aiml_sha256_file(const char* path) {
    char* ret_val{};
    if (path == nullptr || *path == 0) {
        ret_val = hex(nullptr, 0);
    } else {
        FILE* const fobj = aiml::rt::file_open(path, "rbe");       // e: close-on-exec, like io.open
        if (fobj == nullptr) {
            ret_val = hex(nullptr, 0);
        } else {
            const size_t chunk = 1U << 20;         // 1 MiB
            uint8_t* const buf = static_cast<uint8_t*>(aiml::rt::mem_alloc(chunk));
            if (buf == nullptr) {
                static_cast<void>(aiml::rt::file_close(fobj));
                ret_val = hex(nullptr, 0);
            } else {
                Ctx c; init(&c);
                size_t got{};
                for (got = aiml::rt::file_read(buf, 1, chunk, fobj); got > 0; got = aiml::rt::file_read(buf, 1, chunk, fobj)) { update(&c, buf, got); }
                const bool failed = aiml::rt::file_error(fobj) != 0;
                aiml::rt::mem_release(buf);
                static_cast<void>(aiml::rt::file_close(fobj));
                if (failed) {
                    ret_val = hex(nullptr, 0);
                } else {
                    Digest digest{};
                    final(&c, digest);
                    ret_val = hex(digest.data(), digest.size());
                }
            }
        }
    }
    return ret_val;
}

} // extern "C"
