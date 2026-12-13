#include "hash_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "sha256.h"         // aiml_sha256_hex — shared portable sha256 (native + WASM)
#include "math_runtime.h"   // aiml_math_random_hex decl (C linkage); impl here (OpenSSL)
#include <array>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>   // CRYPTO_memcmp (constant-time)
#include "string_runtime.h"   // aiml_str_alloc: refcounted result (no leak)
#include <cstddef>
#include <string.h>
#include <stdint.h>
#include "checked_alloc.h"

/* ── Helpers ────────────────────────────────────────────────────────────── */

namespace {
static char* to_hex(const uint8_t* bytes, size_t len) {
    // spec/61 §4: hash builtins (sha512/sha3/blake2/md5/ripemd160/keccak256/hmac/hex_buf) feed the
    // `hash.*` surface whose results are managed strings — a caller may store one in a model field,
    // where the owner's teardown (fre → aiml_str_decref) reads the rc header at (s-8). A raw malloc
    // buffer has no header → that read is 8 bytes before the allocation (Invalid read → heap
    // corruption / crash), exactly like the sha256 hex() bug (sha256.cpp). Allocate with the rc
    // header, matching to_hex_rc / aiml_sha256_hex.
    char* const s = aiml_str_alloc(len * 2);
    char* ret_val = nullptr;
    if (s != nullptr) {
        static const char* const hex = "0123456789abcdef";
        for (size_t i = 0; i < len; i++) {
            s[i*2]   = hex[bytes[i] >> 4];
            s[i*2+1] = hex[bytes[i] & 0xF];
        }
        s[len * 2] = '\0';
        ret_val = s;
    }
    return ret_val;
}

static AimlHashBuffer* make_hash_buffer(const uint8_t* bytes, int32_t len) {
    AimlHashBuffer* const buf = static_cast<AimlHashBuffer*>(aiml_xmalloc(sizeof(AimlHashBuffer)));
    uint8_t* const data = static_cast<uint8_t*>(aiml_xmalloc(len));
    aiml::rt::mem_copy(data, bytes, len);
    buf->size      = len;
    buf->capacity  = len;
    buf->read_idx  = 0;
    buf->write_idx = len;
    buf->data      = data;
    return buf;
}

/* Run OpenSSL EVP digest on a null-terminated string → hex string */
/* Digest of `len` bytes into `digest`; the length, or 0 when OpenSSL fails
 * (no context memory, a digest the provider does not offer). */
static uint32_t evp_digest(const EVP_MD* md, const void* data, size_t len, uint8_t* digest) {
    EVP_MD_CTX* const ctx = EVP_MD_CTX_new();
    uint32_t ret_val = 0;
    if (ctx != nullptr) {
        uint32_t dlen = 0;
        bool ok = EVP_DigestInit_ex(ctx, md, nullptr) == 1;
        if (ok && len != 0) { ok = EVP_DigestUpdate(ctx, data, len) == 1; }
        if (ok) { ok = EVP_DigestFinal_ex(ctx, digest, &dlen) == 1; }
        EVP_MD_CTX_free(ctx);
        ret_val = ok ? dlen : 0;
    }
    return ret_val;
}

static char* evp_hex(const EVP_MD* md, const char* s) {
    std::array<uint8_t, EVP_MAX_MD_SIZE> digest{};
    const uint32_t dlen = evp_digest(md, s, aiml::rt::str_length(s), digest.data());
    return to_hex(digest.data(), dlen);
}

/* Run OpenSSL EVP digest → raw AimlHashBuffer */
static void* evp_raw(const EVP_MD* md, const char* s) {
    std::array<uint8_t, EVP_MAX_MD_SIZE> digest{};
    const uint32_t dlen = evp_digest(md, s, aiml::rt::str_length(s), digest.data());
    return make_hash_buffer(digest.data(), static_cast<int32_t>(dlen));
}

/* HMAC helper → hex string */
static char* hmac_hex(const EVP_MD* md, const char* key, const char* msg) {
    std::array<uint8_t, EVP_MAX_MD_SIZE> digest{};
    uint32_t dlen = 0;
    // Same convention as evp_digest: on failure the digest is empty.
    if (HMAC(md,
             static_cast<const void*>(key), static_cast<int>(aiml::rt::str_length(key)),
             reinterpret_cast<const unsigned char*>(msg), static_cast<int>(aiml::rt::str_length(msg)),
             digest.data(), &dlen) == nullptr) { dlen = 0; }
    return to_hex(digest.data(), dlen);
}

/* HMAC helper → raw buffer */
static void* hmac_raw(const EVP_MD* md, const char* key, const char* msg) {
    std::array<uint8_t, EVP_MAX_MD_SIZE> digest{};
    uint32_t dlen = 0;
    // Same convention as evp_digest: on failure the digest is empty.
    if (HMAC(md,
             static_cast<const void*>(key), static_cast<int>(aiml::rt::str_length(key)),
             reinterpret_cast<const unsigned char*>(msg), static_cast<int>(aiml::rt::str_length(msg)),
             digest.data(), &dlen) == nullptr) { dlen = 0; }
    return make_hash_buffer(digest.data(), static_cast<int32_t>(dlen));
}

/* ── CRC32 (handrolled — no zlib dependency) ─────────────────────────── */

static std::array<uint32_t, 256> s_crc32_table;
static int32_t      s_crc32_initialized = 0;

static void crc32_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int32_t j = 0; j < 8; j++) {
            c = (c >> 1) ^ ((c & 1U) != 0 ? 0xEDB88320U : 0U);
        }
        s_crc32_table[i] = c;
    }
    s_crc32_initialized = 1;
}
}  // namespace

int32_t aiml_hash_crc32(const char* s) {
    if (s_crc32_initialized == 0) { crc32_init(); }
    uint32_t crc = 0xFFFFFFFFU;
    while (*s != 0) {
        crc = (crc >> 8) ^ s_crc32_table[(crc ^ static_cast<uint8_t>(*s)) & 0xFF];
        ++s;
    }
    return static_cast<int32_t>((crc ^ 0xFFFFFFFFU));
}

/* ── RIPEMD-160 (handrolled — avoids OpenSSL 3.x legacy-provider issues) ─ */

namespace {
inline uint32_t rol32(uint32_t x, int32_t n) { return (x << n) | (x >> (32 - n)); }
}  // namespace

namespace {

static inline uint32_t rmd_f(int32_t r, uint32_t x, uint32_t y, uint32_t z) {
    uint32_t ret_val{};
    if (r < 16) {
        ret_val = x ^ y ^ z;
    } else {
        if (r < 32) {
            ret_val = (x & y) | (~x & z);
        } else {
            if (r < 48) {
                ret_val = (x | ~y) ^ z;
            } else {
                if (r < 64) {
                    ret_val = (x & z) | (y & ~z);
                } else {
                    ret_val = x ^ (y | ~z);
                }
            }
        }
    }
    return ret_val;
}
static inline uint32_t rmd_fr(int32_t r, uint32_t x, uint32_t y, uint32_t z) {
    uint32_t ret_val{};
    if (r < 16) {
        ret_val = x ^ (y | ~z);
    } else {
        if (r < 32) {
            ret_val = (x & z) | (y & ~z);
        } else {
            if (r < 48) {
                ret_val = (x | ~y) ^ z;
            } else {
                if (r < 64) {
                    ret_val = (x & y) | (~x & z);
                } else {
                    ret_val = x ^ y ^ z;
                }
            }
        }
    }
    return ret_val;
}

static void rmd160_compress(uint32_t* h, const uint32_t* w) {
    /* Message selection (RL, RR), rotation amounts (SL, SR) and round constants (KL, KR), left and right parallel lines */
    static const std::array<int32_t, 80> kRmdRL = {
        0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,
        7,4,13,1,10,6,15,3,12,0,9,5,2,14,11,8,
        3,10,14,4,9,15,8,1,2,7,0,6,13,11,5,12,
        1,9,11,10,0,8,12,4,13,3,7,15,14,5,6,2,
        4,0,5,9,7,12,2,10,14,1,3,8,11,6,15,13
    };
    static const std::array<int32_t, 80> kRmdRR = {
        5,14,7,0,9,2,11,4,13,6,15,8,1,10,3,12,
        6,11,3,7,0,13,5,10,14,15,8,12,4,9,1,2,
        15,5,1,3,7,14,6,9,11,8,12,2,10,0,4,13,
        8,6,4,1,3,11,15,0,5,12,2,13,9,7,10,14,
        12,15,10,4,1,5,8,7,6,2,13,14,0,3,9,11
    };
    static const std::array<int32_t, 80> kRmdSL = {
        11,14,15,12,5,8,7,9,11,13,14,15,6,7,9,8,
        7,6,8,13,11,9,7,15,7,12,15,9,11,7,13,12,
        11,13,6,7,14,9,13,15,14,8,13,6,5,12,7,5,
        11,12,14,15,14,15,9,8,9,14,5,6,8,6,5,12,
        9,15,5,11,6,8,13,12,5,12,13,14,11,8,5,6
    };
    static const std::array<int32_t, 80> kRmdSR = {
        8,9,9,11,13,15,15,5,7,7,8,11,14,14,12,6,
        9,13,15,7,12,8,9,11,7,7,12,7,6,15,13,11,
        9,7,15,11,8,6,6,14,12,13,5,14,13,13,7,5,
        15,5,8,11,14,14,6,14,6,9,12,9,12,5,15,8,
        8,5,12,9,12,5,14,6,8,13,6,5,15,13,11,11
    };
    static const std::array<uint32_t, 5> kRmdKL = {0x00000000U,0x5A827999U,0x6ED9EBA1U,0x8F1BBCDCU,0xA953FD4EU};
    static const std::array<uint32_t, 5> kRmdKR = {0x50A28BE6U,0x5C4DD124U,0x6D703EF3U,0x7A6D76E9U,0x00000000U};
    uint32_t al=h[0];
    uint32_t bl=h[1];
    uint32_t cl=h[2];
    uint32_t dl=h[3];
    uint32_t el=h[4];
    uint32_t ar=h[0];
    uint32_t br=h[1];
    uint32_t cr=h[2];
    uint32_t dr=h[3];
    uint32_t er=h[4];
    for (int32_t i = 0; i < 80; i++) {
        const int32_t r = i / 16;
        const uint32_t tl = rol32(al + rmd_f(i, bl, cl, dl) + w[kRmdRL[i]] + kRmdKL[r], kRmdSL[i]) + el;
        al = el; el = dl; dl = rol32(cl, 10); cl = bl; bl = tl;
        const uint32_t tr = rol32(ar + rmd_fr(i, br, cr, dr) + w[kRmdRR[i]] + kRmdKR[r], kRmdSR[i]) + er;
        ar = er; er = dr; dr = rol32(cr, 10); cr = br; br = tr;
    }
    const uint32_t t = h[1] + cl + dr;
    h[1] = h[2] + dl + er;
    h[2] = h[3] + el + ar;
    h[3] = h[4] + al + br;
    h[4] = h[0] + bl + cr;
    h[0] = t;
}

static void rmd160_hash(const uint8_t* data, size_t len, uint8_t out[20]) {
    std::array<uint32_t, 5> h = {0x67452301U,0xEFCDAB89U,0x98BADCFEU,0x10325476U,0xC3D2E1F0U};
    /* MD-padding: same as MD4/MD5 */
    const size_t padlen = ((len + 8) / 64 + 1) * 64;
    uint8_t* const buf = static_cast<uint8_t*>(aiml_xcalloc(padlen, 1));
    aiml::rt::mem_copy(buf, data, len);
    buf[len] = 0x80;
    uint64_t bits = static_cast<uint64_t>(len) * 8;
    aiml::rt::mem_copy(buf + padlen - 8, &bits, 8); /* little-endian on LE host */
    for (size_t i = 0; i < padlen; i += 64) {
        std::array<uint32_t, 16> w{};
        aiml::rt::mem_copy(w.data(), &buf[i], 64);
        rmd160_compress(h.data(), w.data());
    }
    aiml::rt::mem_release(buf);
    aiml::rt::mem_copy(out, h.data(), 20);
}
}  // namespace

char* aiml_hash_ripemd160(const char* s) {
    std::array<uint8_t, 20> digest{};
    rmd160_hash(reinterpret_cast<const uint8_t*>(s), aiml::rt::str_length(s), digest.data());
    return to_hex(digest.data(), 20);
}

void* aiml_hash_ripemd160_raw(const char* s) {
    std::array<uint8_t, 20> digest{};
    rmd160_hash(reinterpret_cast<const uint8_t*>(s), aiml::rt::str_length(s), digest.data());
    return make_hash_buffer(digest.data(), 20);
}

/* ── Keccak-256 (handrolled — Ethereum-compatible, NOT NIST SHA-3) ────── */
/* Uses the "tiny_keccak" cycle-based ρ+π approach; RC / rotc / piln verified
 * against the Keccak Team reference implementation.                         */

namespace {
inline uint64_t rol64(uint64_t x, int32_t n) { return (x << n) | (x >> (64 - n)); }
}  // namespace

namespace {
static void keccak_f1600(uint64_t st[25]) {
    /* piln / rotc cycle: starting from lane[1], traces the 24 non-trivial π destinations */
    static const std::array<int32_t, 24> kKeccakPiln = {10,7,11,17,18,3,5,16,8,21,24,4,15,23,19,13,12,2,20,14,22,9,6,1};
    static const std::array<int32_t, 24> kKeccakRotc = {1,3,6,10,15,21,28,36,45,55,2,14,27,41,56,8,25,43,62,18,39,61,20,44};
    static const std::array<uint64_t, 24> kKeccakRC = {
        0x0000000000000001ULL,0x0000000000008082ULL,0x800000000000808AULL,0x8000000080008000ULL,
        0x000000000000808BULL,0x0000000080000001ULL,0x8000000080008081ULL,0x8000000000008009ULL,
        0x000000000000008AULL,0x0000000000000088ULL,0x0000000080008009ULL,0x000000008000000AULL,
        0x000000008000808BULL,0x800000000000008BULL,0x8000000000008089ULL,0x8000000000008003ULL,
        0x8000000000008002ULL,0x8000000000000080ULL,0x000000000000800AULL,0x800000008000000AULL,
        0x8000000080008081ULL,0x8000000000008080ULL,0x0000000080000001ULL,0x8000000080008008ULL
    };
    int32_t i{};
    int32_t j{};
    int32_t r{};
    uint64_t t{};
    std::array<uint64_t, 5> bc{};
    for (r = 0; r < 24; r++) {
        /* θ */
        for (i = 0; i < 5; i++) {
            bc[i] = st[i] ^ st[i+5] ^ st[i+10] ^ st[i+15] ^ st[i+20];
        }
        for (i = 0; i < 5; i++) {
            t = bc[(i+4)%5] ^ rol64(bc[(i+1)%5], 1);
            for (j = 0; j < 25; j += 5) { st[j+i] ^= t; }
        }
        /* ρ + π (cycle-based) */
        t = st[1];
        for (i = 0; i < 24; i++) {
            j = kKeccakPiln[i];
            bc[0] = st[j];
            st[j] = rol64(t, kKeccakRotc[i]);
            t = bc[0];
        }
        /* χ */
        for (j = 0; j < 25; j += 5) {
            for (i = 0; i < 5; i++) { bc[i] = st[j+i]; }
            for (i = 0; i < 5; i++) { st[j+i] ^= (~bc[(i+1)%5]) & bc[(i+2)%5]; }
        }
        /* ι */
        st[0] ^= kKeccakRC[r];
    }
}

static void keccak256_hash(const uint8_t* data, size_t len, uint8_t out[32]) {
    const size_t rate = 136; /* 1088 bits */
    std::array<uint64_t, 25> A{};
    aiml::rt::mem_fill(A.data(), 0, sizeof(A));
    /* Absorb */
    size_t off = 0;
    while (off + rate <= len) {
        for (size_t i = 0; i < rate/8; i++) {
            uint64_t w{}; aiml::rt::mem_copy(&w, &data[off + i*8], 8);
            A[i] ^= w;
        }
        keccak_f1600(A.data());
        off += rate;
    }
    /* Pad (Keccak: 0x01, NOT 0x06 as in SHA-3) */
    std::array<uint8_t, 136> last{};
    const size_t rem = len - off;
    aiml::rt::mem_fill(last.data(), 0, rate);
    aiml::rt::mem_copy(last.data(), &data[off], rem);
    last[rem] ^= 0x01;
    last[rate - 1] ^= 0x80;
    for (size_t i = 0; i < rate/8; i++) {
        uint64_t w{}; aiml::rt::mem_copy(&w, &last[i*8], 8);
        A[i] ^= w;
    }
    keccak_f1600(A.data());
    aiml::rt::mem_copy(out, A.data(), 32);
}
}  // namespace

char* aiml_hash_keccak256(const char* s) {
    std::array<uint8_t, 32> digest{};
    keccak256_hash(reinterpret_cast<const uint8_t*>(s), aiml::rt::str_length(s), digest.data());
    return to_hex(digest.data(), 32);
}

void* aiml_hash_keccak256_raw(const char* s) {
    std::array<uint8_t, 32> digest{};
    keccak256_hash(reinterpret_cast<const uint8_t*>(s), aiml::rt::str_length(s), digest.data());
    return make_hash_buffer(digest.data(), 32);
}

/* ── OpenSSL-backed functions ────────────────────────────────────────── */

// SHA-256 (string + buffer) lives in sha256.cpp — one portable impl shared with
// the WASM client, since OpenSSL is native-only.  `aiml_hash_sha256` and the
// sha256 case of `aiml_hash_hex_buf` route there; the rest stay on OpenSSL.
char* aiml_hash_sha512    (const char* s) { return evp_hex(EVP_sha512(),    s); }
char* aiml_hash_sha3_256  (const char* s) { return evp_hex(EVP_sha3_256(),  s); }
char* aiml_hash_blake2b   (const char* s) { return evp_hex(EVP_blake2b512(), s); }
char* aiml_hash_blake2s   (const char* s) { return evp_hex(EVP_blake2s256(), s); }
char* aiml_hash_md5       (const char* s) { return evp_hex(EVP_md5(),        s); }
char* aiml_hash_sha1      (const char* s) { return evp_hex(EVP_sha1(),       s); }

// Length-aware hex digest over RAW bytes (binary-safe — no strlen).  Used when a
// hash function is handed a buffer<u8> instead of a string, so the same
// hash.<algo> surface works on binary data (e.g. content-addressing WebP bytes).
char* aiml_hash_hex_buf(const char* algo, const void* data, int32_t len) {
    // sha256 (also the default) → shared portable impl, identical to the WASM client.
    char* ret_val{};
    if (algo == nullptr || aiml::rt::str_compare(algo, "sha256") == 0) {
        ret_val = aiml_sha256_hex(data, len);
    } else {
        const EVP_MD* md = EVP_sha256();
        if      (aiml::rt::str_compare(algo, "sha512")   == 0) { md = EVP_sha512(); }
        else if (aiml::rt::str_compare(algo, "sha3_256") == 0) { md = EVP_sha3_256(); }
        else if (aiml::rt::str_compare(algo, "blake2b")  == 0) { md = EVP_blake2b512(); }
        else if (aiml::rt::str_compare(algo, "blake2s")  == 0) { md = EVP_blake2s256(); }
        else if (aiml::rt::str_compare(algo, "md5")      == 0) { md = EVP_md5(); }
        else if (aiml::rt::str_compare(algo, "sha1")     == 0) { md = EVP_sha1(); } else {
            // No other case.
        }
        std::array<uint8_t, EVP_MAX_MD_SIZE> digest{};
        const size_t n = (data != nullptr && len > 0) ? static_cast<size_t>(len) : 0;
        const uint32_t dlen = evp_digest(md, data, n, digest.data());
        ret_val = to_hex(digest.data(), dlen);
    }
    return ret_val;
}

char* aiml_hash_hmac_sha256(const char* key, const char* msg) { return hmac_hex(EVP_sha256(), key, msg); }
char* aiml_hash_hmac_sha512(const char* key, const char* msg) { return hmac_hex(EVP_sha512(), key, msg); }

/* ── Password hashing (slow) + secure random ──────────────────────────────────
 * These return REFCOUNTED strings (aiml_str_alloc) so the AIML runtime frees them
 * via decref — unlike to_hex()/malloc, which leaks for non-refcounted returns. */

// Refcounted lowercase-hex of `len` bytes.
namespace {
static char* to_hex_rc(const uint8_t* bytes, size_t len) {
    char* const s = aiml_str_alloc(len * 2);          // payload len*2 (+ NUL, refcount=1)
    char* ret_val = nullptr;
    if (s != nullptr) {
        static const char* const hx = "0123456789abcdef";
        for (size_t i = 0; i < len; i++) {
            s[i*2]   = hx[bytes[i] >> 4];
            s[i*2+1] = hx[bytes[i] & 0xF];
        }
        s[len * 2] = '\0';
        ret_val = s;
    }
    return ret_val;
}
}  // namespace

// PBKDF2-HMAC-SHA256(password, salt, iterations) → 32-byte key, hex (64 chars).
// A deliberately slow password hash; pair with a per-user random salt (hash.random_hex).
char* aiml_hash_pbkdf2(const char* password, const char* salt, int32_t iterations) {
    if (password == nullptr) { password = ""; }
    if (salt == nullptr)     { salt     = ""; }
    if (iterations < 1) { iterations = 100000; }    // sane floor if caller passes 0
    std::array<uint8_t, 32> out{};
    const int32_t ok = PKCS5_PBKDF2_HMAC(password, static_cast<int>(aiml::rt::str_length(password)),
                               reinterpret_cast<const unsigned char*>(salt), static_cast<int>(aiml::rt::str_length(salt)),
                               iterations, EVP_sha256(), static_cast<int>(sizeof(out)), out.data());
    char* ret_val{};
    if (ok != 1) {
        ret_val = aiml_str_alloc(0);
    } else {
        ret_val = to_hex_rc(out.data(), sizeof(out));
    }
    return ret_val;
}

// hash.const_time_eq(a, b) — constant-time string comparison for secrets (tokens,
// session ids, HMAC tags). Returns 1 if equal, 0 otherwise. Uses CRYPTO_memcmp so
// the compare time does not leak how many leading bytes matched (defeats timing
// attacks that a short-circuiting strcmp/== would enable). Differing lengths → 0
// (length itself is not secret for fixed-size tokens).
int32_t aiml_hash_const_time_eq(const char* a, const char* b) {
    int32_t ret_val{};
    if (a == nullptr || b == nullptr) {
        ret_val = (a == b) ? 1 : 0;
    } else {
        const size_t la = aiml::rt::str_length(a);
        const size_t lb = aiml::rt::str_length(b);
        if (la != lb) {
            ret_val = 0;
        } else {
            ret_val = CRYPTO_memcmp(a, b, la) == 0 ? 1 : 0;
        }
    }
    return ret_val;
}

// math.random_hex(nbytes) — CSPRNG (OpenSSL RAND_bytes) → hex (2*nbytes chars).
// Exposed under the `math` namespace but implemented here because the WASM
// runtime compiles math_runtime.cpp without OpenSSL. For salts/tokens/session-ids.
char* aiml_math_random_hex(int32_t nbytes) {
    if (nbytes < 1)    { nbytes = 16; }
    if (nbytes > 1024) { nbytes = 1024; }           // clamp: for salts/nonces/tokens
    uint8_t* const buf = static_cast<uint8_t*>(aiml::rt::mem_alloc(static_cast<size_t>(nbytes)));
    char* ret_val{};
    if (buf == nullptr) {
        ret_val = aiml_str_alloc(0);
    } else {
        if (RAND_bytes(buf, nbytes) != 1) {
            aiml::rt::mem_release(buf);
            ret_val = aiml_str_alloc(0);
        } else {
            char* const hex = to_hex_rc(buf, static_cast<size_t>(nbytes));
            aiml::rt::mem_release(buf);
            ret_val = hex;
        }
    }
    return ret_val;
}

void* aiml_hash_sha256_raw    (const char* s) { return evp_raw(EVP_sha256(),    s); }
void* aiml_hash_sha512_raw    (const char* s) { return evp_raw(EVP_sha512(),    s); }
void* aiml_hash_sha3_256_raw  (const char* s) { return evp_raw(EVP_sha3_256(),  s); }
void* aiml_hash_blake2b_raw   (const char* s) { return evp_raw(EVP_blake2b512(), s); }
void* aiml_hash_hmac_sha256_raw(const char* key, const char* msg) { return hmac_raw(EVP_sha256(), key, msg); }
