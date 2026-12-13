// x509 — short-lived client certificates (spec/67 §4a).
//
// A small issuing toolkit over OpenSSL, enough for a service that hands out
// client certificates for mutual TLS and for a client that asks for one:
//
//   x509.new_key()                         P-256 private key, PKCS#8 PEM
//   x509.csr(key_pem, cn)                  certificate signing request, PEM
//   x509.new_ca(cn, days)                  self-signed issuing CA  → map
//   x509.sign_csr(csr, ca_cert, ca_key,
//                 cn, uri, ttl_secs)       a client certificate    → map
//   x509.info(cert_pem)                    what a certificate says → map
//
// The HTTPS server uses aiml_x509_info_map for req.peer_cert() (spec/32_2 §3.11).
//
// Memory contract (identity_runtime.h): strings are aiml-managed, maps are memV3
// map<string:string> handles.  A map always carries "ok" ("1"/"0"); on "0" it
// carries "error" and nothing else.
#include <array>
#include "identity_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdint>
#include <cstddef>
#include <ctime>
#include <string>
#include <utility>
#include <vector>


namespace {

struct Result {
    std::vector<std::pair<std::string, std::string>> kv;
    void put(const std::string& k, const std::string& v) {
        for (auto& e : kv) { if (e.first == k) { e.second = v; return; } }
        kv.emplace_back(k, v);
    }
};

// memV3 map<string:string> handle (same representation as saml_runtime.cpp).
struct MapRaw { int32_t size; int32_t capacity; int8_t* occupied; char** keys; char** values; };

void* to_handle(const Result& r) {
    void* const handle = aiml_map_handle_new();
    void* ret_val{};
    if (handle == nullptr) {
        ret_val = handle;
    } else {
        MapRaw* const m = static_cast<MapRaw*>(handle);
        const int32_t n = static_cast<int32_t>(r.kv.size());
        if (n == 0) {
            ret_val = handle;
        } else {
            m->keys = static_cast<char**>(aiml::rt::mem_alloc_zeroed(static_cast<size_t>(n), sizeof(char*)));
            m->values = static_cast<char**>(aiml::rt::mem_alloc_zeroed(static_cast<size_t>(n), sizeof(char*)));
            m->occupied = nullptr;
            m->capacity = n;
            if (m->keys == nullptr || m->values == nullptr) {
                m->size = 0;
                ret_val = handle;
            } else {
                for (int32_t i = 0; i < n; ++i) {
                    m->keys[i] = aiml_str_dup(r.kv[static_cast<size_t>(i)].first.c_str());
                    m->values[i] = aiml_str_dup(r.kv[static_cast<size_t>(i)].second.c_str());
                }
                m->size = n;
                ret_val = handle;
            }
        }
    }
    return ret_val;
}

void* fail(const char* why) {
    Result r;
    r.put("ok", "0");
    r.put("error", why);
    return to_handle(r);
}

std::string bio_text(BIO* b) {
    char* data = nullptr;
    const intptr_t n = BIO_get_mem_data(b, &data);
    return (n > 0 && data != nullptr) ? std::string(data, static_cast<size_t>(n)) : std::string();
}

BIO* mem_in(const char* s) {
    return BIO_new_mem_buf(s, -1);
}

EVP_PKEY* read_key(const char* pem) {
    EVP_PKEY* ret_val = nullptr;
    if (pem != nullptr && !(*pem == 0)) {
        BIO* const b = mem_in(pem);
        if (b != nullptr) {
            EVP_PKEY* const k = PEM_read_bio_PrivateKey(b, nullptr, nullptr, nullptr);
            static_cast<void>(BIO_free(b));
            ret_val = k;
        }
    }
    return ret_val;
}

X509* read_cert(const char* pem) {
    X509* ret_val = nullptr;
    if (pem != nullptr && !(*pem == 0)) {
        BIO* const b = mem_in(pem);
        if (b != nullptr) {
            X509* const c = PEM_read_bio_X509(b, nullptr, nullptr, nullptr);
            static_cast<void>(BIO_free(b));
            ret_val = c;
        }
    }
    return ret_val;
}

std::string cert_pem(const X509* c) {
    BIO* const b = BIO_new(BIO_s_mem());
    std::string ret_val{};
    if (b == nullptr) {
        ret_val = std::string();
    } else {
        std::string out;
        if (PEM_write_bio_X509(b, c) == 1) { out = bio_text(b); }
        static_cast<void>(BIO_free(b));
        ret_val = std::move(out);
    }
    return ret_val;
}

std::string key_pem(const EVP_PKEY* k) {
    BIO* const b = BIO_new(BIO_s_mem());
    std::string ret_val{};
    if (b == nullptr) {
        ret_val = std::string();
    } else {
        std::string out;
        if (PEM_write_bio_PrivateKey(b, k, nullptr, nullptr, 0, nullptr, nullptr) == 1) { out = bio_text(b); }
        static_cast<void>(BIO_free(b));
        ret_val = std::move(out);
    }
    return ret_val;
}

EVP_PKEY* new_p256() {
    return EVP_EC_gen("P-256");
}

// A CN or URI that goes into a certificate: printable ASCII, no control
// characters, bounded.  The issuer decides these, but a caller that passes
// request data through must not be able to smuggle structure into them.
bool safe_text(const char* s, size_t max_len) {
    bool ret_val{};
    bool ret_found = false;
    if (s == nullptr) {
        ret_val = false;
    } else {
        const size_t n = aiml::rt::str_length(s);
        if (n > max_len) {
            ret_val = false;
        } else {
            for (size_t i = 0; i < n; ++i) {
                const unsigned char ch = static_cast<unsigned char>(s[i]);
                if (ch < 0x21U || ch > 0x7eU || ch == static_cast<unsigned char>(',')) { ret_val = false; ret_found = true; break; }
            }
            if (!ret_found) {
                ret_val = true;
            }
        }
    }
    return ret_val;
}

// 16 random bytes, top bit cleared so the INTEGER stays positive.
bool random_serial(X509* c, std::string* hex_out) {
    std::array<unsigned char, 16> raw = {};
    bool ret_val{};
    if (RAND_bytes(raw.data(), static_cast<int>(sizeof(raw))) != 1) {
        ret_val = false;
    } else {
        raw[0] = static_cast<unsigned char>(raw[0] & 0x7fU);
        if (raw[0] == 0U) { raw[0] = 0x01U; }
        BIGNUM* const bn = BN_bin2bn(raw.data(), static_cast<int>(sizeof(raw)), nullptr);
        if (bn == nullptr) {
            ret_val = false;
        } else {
            ASN1_INTEGER* const ai = BN_to_ASN1_INTEGER(bn, nullptr);
            char* const hex = BN_bn2hex(bn);
            BN_free(bn);
            if (ai == nullptr || hex == nullptr) {
                ASN1_INTEGER_free(ai);
                OPENSSL_free(hex);
                ret_val = false;
            } else {
                const int32_t ok = X509_set_serialNumber(c, ai);
                ASN1_INTEGER_free(ai);
                std::string h(hex);
                OPENSSL_free(hex);
                for (auto& ch : h) { if (ch >= 'A' && ch <= 'F') { ch = static_cast<char>(ch - 'A' + 'a'); } }
                *hex_out = h;
                ret_val = ok == 1;
            }
        }
    }
    return ret_val;
}

std::string serial_hex(const X509* c) {
    const ASN1_INTEGER* const ai = X509_get0_serialNumber(c);
    BIGNUM* const bn = ASN1_INTEGER_to_BN(ai, nullptr);
    std::string ret_val{};
    if (bn == nullptr) {
        ret_val = std::string();
    } else {
        char* const hex = BN_bn2hex(bn);
        BN_free(bn);
        if (hex == nullptr) {
            ret_val = std::string();
        } else {
            std::string h(hex);
            OPENSSL_free(hex);
            for (auto& ch : h) { if (ch >= 'A' && ch <= 'F') { ch = static_cast<char>(ch - 'A' + 'a'); } }
            ret_val = std::move(h);
        }
    }
    return ret_val;
}

int64_t asn1_time_unix(const ASN1_TIME* t) {
    struct tm tmv = {};
    int64_t ret_val = 0;
    if (t != nullptr) {
        if (ASN1_TIME_to_tm(t, &tmv) == 1) {
            ret_val = static_cast<int64_t>(timegm(&tmv));
        }
    }
    return ret_val;
}

bool add_ext(X509* c, X509* issuer, int32_t nid, const char* value) {
    X509V3_CTX v3;
    X509V3_set_ctx_nodb(&v3);
    X509V3_set_ctx(&v3, issuer, c, nullptr, nullptr, 0);
    X509_EXTENSION* const ext = X509V3_EXT_conf_nid(nullptr, &v3, nid, value);
    bool ret_val = false;
    if (ext != nullptr) {
        const int32_t ok = X509_add_ext(c, ext, -1);
        X509_EXTENSION_free(ext);
        ret_val = ok == 1;
    }
    return ret_val;
}

bool set_cn(X509_NAME* name, const char* cn) {
    return X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                      reinterpret_cast<const unsigned char*>(cn), -1, -1, 0) == 1;
}

std::string name_cn(const X509_NAME* name) {
    std::array<char, 256> buf = {};
    const int32_t n = X509_NAME_get_text_by_NID(name, NID_commonName, buf.data(), static_cast<int>(sizeof(buf)));
    return n > 0 ? std::string(buf.data(), static_cast<size_t>(n)) : std::string();
}

std::string uris_of(const X509* c) {
    std::string out;
    GENERAL_NAMES* const names = static_cast<GENERAL_NAMES*>(
        X509_get_ext_d2i(c, NID_subject_alt_name, nullptr, nullptr));
    std::string ret_val{};
    if (names == nullptr) {
        ret_val = std::move(out);
    } else {
        const int32_t n = sk_GENERAL_NAME_num(names);
        for (int32_t i = 0; i < n; ++i) {
            const GENERAL_NAME* const g = sk_GENERAL_NAME_value(names, i);
            if (g == nullptr || g->type != GEN_URI) { continue; }
            const ASN1_IA5STRING* const s = g->d.uniformResourceIdentifier;
            if (s == nullptr) { continue; }
            if (!out.empty()) { out += "\n"; }
            out.append(reinterpret_cast<const char*>(ASN1_STRING_get0_data(s)),
                       static_cast<size_t>(ASN1_STRING_length(s)));
        }
        GENERAL_NAMES_free(names);
        ret_val = std::move(out);
    }
    return ret_val;
}

std::string sha256_hex(const X509* c) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> md = {};
    uint32_t len = 0;
    std::string ret_val{};
    if (X509_digest(c, EVP_sha256(), md.data(), &len) != 1) {
        ret_val = std::string();
    } else {
        static const char* const hexd = "0123456789abcdef";
        std::string out;
        for (uint32_t i = 0; i < len; ++i) {
            out += hexd[(md[i] >> 4U) & 0xfU];
            out += hexd[md[i] & 0xfU];
        }
        ret_val = std::move(out);
    }
    return ret_val;
}

void put_info(Result* r, const X509* c) {
    r->put("ok", "1");
    r->put("cn", name_cn(X509_get_subject_name(c)));
    r->put("issuer_cn", name_cn(X509_get_issuer_name(c)));
    r->put("serial", serial_hex(c));
    r->put("not_before", std::to_string(asn1_time_unix(X509_get0_notBefore(c))));
    r->put("not_after", std::to_string(asn1_time_unix(X509_get0_notAfter(c))));
    r->put("uris", uris_of(c));
    r->put("sha256", sha256_hex(c));
    r->put("is_ca", X509_check_ca(const_cast<X509*>(c)) != 0 ? "1" : "0");
}

} // namespace

extern "C" char* aiml_x509_new_key(void) {
    EVP_PKEY* const k = new_p256();
    if (k == nullptr) { return aiml_str_dup(""); }
    const std::string pem = key_pem(k);
    EVP_PKEY_free(k);
    return aiml_str_dup(pem.c_str());
}

extern "C" char* aiml_x509_csr(const char* key, const char* cn) {
    if (!safe_text(cn, 64U) || cn[0] == 0) { return aiml_str_dup(""); }
    EVP_PKEY* const k = read_key(key);
    if (k == nullptr) { return aiml_str_dup(""); }
    std::string out;
    X509_REQ* const req = X509_REQ_new();
    // Each step runs only while the ones before it succeeded.
    bool ok = req != nullptr;
    if (ok) { ok = X509_REQ_set_version(req, 0) == 1; }
    if (ok) { ok = set_cn(X509_REQ_get_subject_name(req), cn); }
    if (ok) { ok = X509_REQ_set_pubkey(req, k) == 1; }
    if (ok) { ok = X509_REQ_sign(req, k, EVP_sha256()) > 0; }
    if (ok) {
        BIO* const b = BIO_new(BIO_s_mem());
        if (b != nullptr) {
            if (PEM_write_bio_X509_REQ(b, req) == 1) { out = bio_text(b); }
            static_cast<void>(BIO_free(b));
        }
    }
    X509_REQ_free(req);
    EVP_PKEY_free(k);
    return aiml_str_dup(out.c_str());
}

extern "C" void* aiml_x509_new_ca(const char* cn, int32_t days) {
    if (!safe_text(cn, 64U) || cn[0] == 0) { return fail("bad common name"); }
    if (days < 1 || days > 3650) { return fail("days must be 1..3650"); }
    EVP_PKEY* const k = new_p256();
    if (k == nullptr) { return fail("key generation failed"); }
    X509* const c = X509_new();
    std::string serial;
    // Each step runs only while the ones before it succeeded.
    bool ok = c != nullptr;
    if (ok) { ok = X509_set_version(c, 2) == 1; }
    if (ok) { ok = random_serial(c, &serial); }
    if (ok) { ok = set_cn(X509_get_subject_name(c), cn); }
    if (ok) { ok = X509_set_issuer_name(c, X509_get_subject_name(c)) == 1; }
    if (ok) { ok = X509_gmtime_adj(X509_getm_notBefore(c), -60) != nullptr; }
    if (ok) { ok = X509_gmtime_adj(X509_getm_notAfter(c), static_cast<long>(days) * 86400L) != nullptr; }
    if (ok) { ok = X509_set_pubkey(c, k) == 1; }
    if (ok) { ok = add_ext(c, c, NID_basic_constraints, "critical,CA:TRUE,pathlen:0"); }
    if (ok) { ok = add_ext(c, c, NID_key_usage, "critical,keyCertSign,cRLSign"); }
    if (ok) { ok = add_ext(c, c, NID_subject_key_identifier, "hash"); }
    if (ok) { ok = X509_sign(c, k, EVP_sha256()) > 0; }
    Result r;
    if (ok) {
        put_info(&r, c);
        r.put("cert", cert_pem(c));
        r.put("key", key_pem(k));
    }
    X509_free(c);
    EVP_PKEY_free(k);
    return ok ? to_handle(r) : fail("cannot build the CA certificate");
}

extern "C" void* aiml_x509_sign_csr(const char* csr, const char* ca_cert, const char* ca_key,
                                    const char* cn, const char* uri, int64_t ttl_secs) {
    if (!safe_text(cn, 64U) || cn[0] == 0) { return fail("bad common name"); }
    if (uri == nullptr || !safe_text(uri, 512U)) { return fail("bad uri"); }
    if (ttl_secs < 1 || ttl_secs > 31L * 86400L) { return fail("ttl must be 1 s .. 31 days"); }
    if (csr == nullptr || *csr == 0) { return fail("no csr"); }

    BIO* const b = mem_in(csr);
    X509_REQ* const req = b != nullptr ? PEM_read_bio_X509_REQ(b, nullptr, nullptr, nullptr) : nullptr;
    static_cast<void>(BIO_free(b));
    if (req == nullptr) { return fail("csr is not a PEM certificate request"); }
    EVP_PKEY* const pub = X509_REQ_get_pubkey(req);
    // Proof of possession: the request is signed with the key it carries.
    bool verified = false;
    if (pub != nullptr) { verified = X509_REQ_verify(req, pub) == 1; }
    if (!verified) {
        EVP_PKEY_free(pub); X509_REQ_free(req);
        return fail("csr signature does not verify");
    }
    X509_REQ_free(req);
    const int32_t bits = EVP_PKEY_get_bits(pub);
    const int32_t id = EVP_PKEY_get_base_id(pub);
    if (!((id == EVP_PKEY_EC && bits >= 256) || (id == EVP_PKEY_RSA && bits >= 2048) || id == EVP_PKEY_ED25519)) {
        EVP_PKEY_free(pub);
        return fail("csr key too weak (want EC >= 256, RSA >= 2048 or Ed25519)");
    }

    X509* const ca = read_cert(ca_cert);
    EVP_PKEY* const cak = read_key(ca_key);
    bool matching = false;
    if (ca != nullptr && cak != nullptr) { matching = X509_check_private_key(ca, cak) == 1; }
    if (!matching) {
        X509_free(ca); EVP_PKEY_free(cak); EVP_PKEY_free(pub);
        return fail("CA certificate and key unusable or do not match");
    }

    // Never past the CA: a certificate that outlives its issuer does not verify.
    const int64_t now = static_cast<int64_t>(time(nullptr));
    const int64_t ca_end = asn1_time_unix(X509_get0_notAfter(ca));
    int64_t ttl = ttl_secs;
    if (ca_end > 0 && now + ttl > ca_end) { ttl = ca_end - now; }
    if (ttl < 1) {
        X509_free(ca); EVP_PKEY_free(cak); EVP_PKEY_free(pub);
        return fail("CA has expired");
    }

    X509* const c = X509_new();
    std::string serial;
    // Each step runs only while the ones before it succeeded.
    bool ok = c != nullptr;
    if (ok) { ok = X509_set_version(c, 2) == 1; }
    if (ok) { ok = random_serial(c, &serial); }
    if (ok) { ok = set_cn(X509_get_subject_name(c), cn); }
    if (ok) { ok = X509_set_issuer_name(c, X509_get_subject_name(ca)) == 1; }
    // 60 s back: a client clock a little ahead of ours must still accept it.
    if (ok) { ok = X509_gmtime_adj(X509_getm_notBefore(c), -60) != nullptr; }
    if (ok) { ok = X509_gmtime_adj(X509_getm_notAfter(c), static_cast<long>(ttl)) != nullptr; }
    if (ok) { ok = X509_set_pubkey(c, pub) == 1; }
    if (ok) { ok = add_ext(c, ca, NID_basic_constraints, "critical,CA:FALSE"); }
    if (ok) { ok = add_ext(c, ca, NID_key_usage, "critical,digitalSignature"); }
    if (ok) { ok = add_ext(c, ca, NID_ext_key_usage, "clientAuth"); }
    if (ok) { ok = add_ext(c, ca, NID_authority_key_identifier, "keyid:always"); }
    if (ok && uri[0] != 0) {
        const std::string san = std::string("URI:") + uri;
        ok = add_ext(c, ca, NID_subject_alt_name, san.c_str());
    }
    if (ok) { ok = X509_sign(c, cak, EVP_sha256()) > 0; }

    Result r;
    if (ok) {
        put_info(&r, c);
        r.put("cert", cert_pem(c));
    }
    X509_free(c);
    X509_free(ca);
    EVP_PKEY_free(cak);
    EVP_PKEY_free(pub);
    return ok ? to_handle(r) : fail("cannot build the certificate");
}

extern "C" void* aiml_x509_info(const char* pem) {
    X509* const c = read_cert(pem);
    if (c == nullptr) { return fail("not a PEM certificate"); }
    Result r;
    put_info(&r, c);
    X509_free(c);
    return to_handle(r);
}

// For the HTTPS server: the verified peer certificate of a connection as the
// map of x509.info plus "pem", or an empty map when there is none.
extern "C" void* aiml_x509_peer_map(const char* pem) {
    if (pem == nullptr || *pem == 0) { return to_handle(Result()); }
    X509* const c = read_cert(pem);
    if (c == nullptr) { return to_handle(Result()); }
    Result r;
    put_info(&r, c);
    r.put("pem", pem);
    X509_free(c);
    return to_handle(r);
}

// PEM of an X509* (for the HTTPS server, which holds the peer cert as X509*).
extern "C" char* aiml_x509_pem_of(void* x509) {
    if (x509 == nullptr) { return nullptr; }
    const std::string pem = cert_pem(static_cast<X509*>(x509));
    return pem.empty() ? nullptr : aiml::rt::str_duplicate(pem.c_str());
}
