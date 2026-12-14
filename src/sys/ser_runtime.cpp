#include <array>
#include "zim_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ser_runtime.h"
#include "gl_runtime.h"       // aiml_gl_*_release / _delete (resource handles)
#include "process_runtime.h"  // aiml_process_release
#include "string_runtime.h"
#include "model_runtime.h"   // AIML v2: aiml_model_alloc / dec_hits_zero / free_shell (AIML_TD_MODEL)
#include "tensor_runtime.h"  // round4 §3: aiml_tensor_clone / aiml_tensor_free (AIML_TD_TENSOR)
#include <cstring>
#include <chrono>
#include <cerrno>
#include <unistd.h>
#include <cstdlib>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <unordered_set>
#include <pthread.h>
#include "checked_alloc.h"
#include "hashmap_runtime.h"
#include <unordered_map>

// spec/61 Class 5: mirror of ChanImpl's __aiml_chan_struct (chan_impl.cpp) — keep in lockstep.
namespace {
struct AimlChanBlock {
    char    mutex[40]; char cond_put[48]; char cond_get[48];
    int64_t capacity;
    int64_t size;
    int64_t head;
    int64_t tail;
    void*   buffer;
    char    cond_taken[48];
    int64_t rc;
};
}  // namespace

extern "C" void aiml_chan_retain(void* ch) {
    if (ch != nullptr) { __atomic_fetch_add(&static_cast<AimlChanBlock*>(ch)->rc, 1, __ATOMIC_RELAXED); }
}
extern "C" void aiml_chan_release(void* ch) {
    if (ch == nullptr) { return; }
    auto* const c = static_cast<AimlChanBlock*>(ch);
    if (__atomic_fetch_sub(&c->rc, 1, __ATOMIC_ACQ_REL) != 1) { return; }
    static_cast<void>(pthread_mutex_destroy(reinterpret_cast<pthread_mutex_t*>(c->mutex)));
    static_cast<void>(pthread_cond_destroy(reinterpret_cast<pthread_cond_t*>(c->cond_put)));
    static_cast<void>(pthread_cond_destroy(reinterpret_cast<pthread_cond_t*>(c->cond_get)));
    static_cast<void>(pthread_cond_destroy(reinterpret_cast<pthread_cond_t*>(c->cond_taken)));
    aiml::rt::mem_release(c->buffer);
    aiml::rt::mem_release(c);
}
// spec/61 Class 4: thread_handle {i64 tid, i8 joined, i8 detached} — an unjoined thread is detached.
namespace {
struct AimlThreadHandle { int64_t tid; int8_t joined; int8_t detached; };
}  // namespace
extern "C" void aiml_thread_handle_drop(void* h) {
    if (h == nullptr) { return; }
    auto* const t = static_cast<AimlThreadHandle*>(h);
    if (t->joined == 0 && t->detached == 0) { static_cast<void>(pthread_detach(static_cast<pthread_t>(t->tid))); }
    aiml::rt::mem_release(t);
}

// spec/29 §5.4.1: `chan`/`hashmap` are IN-PROCESS handles — the wire form is the
// pointer itself.  A stored blob outlives its process, so after the
// pointer there is a stamp of this process; on decoding it is COMPARED before
// the pointer is touched at all.  Without this a reader accesses an address
// that a long-finished process wrote (measured in datacreatures:
// SIGSEGV when reading a months-old KV store).
namespace {
static uint64_t aiml_proc_stamp() {
    static const uint64_t stamp = [] {
        uint64_t mix = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(aiml::rt::last_error_address()));                 // ASLR
        mix ^= static_cast<uint64_t>(getpid()) * 0x9E3779B97F4A7C15ULL;          // Prozess
        mix ^= static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        return mix != 0 ? mix : 0x5BAD5EEDULL;                           // never 0
    }();
    return stamp;
}

// Thread-local decode-error flag — set when a structural error (absurd count etc.) is detected.
// Reset at the start of aiml_ser_decode; checked at the end to return an error code.
static thread_local bool g_dec_error = false;
// spec/44_5 (AP1): decode limits for untrusted (network) blobs.  SIZE_MAX / 64 = unlimited for
// trusted local data; aiml_ser_decode_sized arms a finite allocation budget.
static thread_local size_t g_dec_budget = SIZE_MAX;
static thread_local int32_t    g_dec_nest   = 0;
static bool dec_budget(size_t n) {
    bool ret_val{};
    if (n > g_dec_budget) {
        g_dec_error = true;
        ret_val = false;
    } else {
        g_dec_budget -= n;
        ret_val = true;
    }
    return ret_val;
}

// spec/61 §5.1 (memV3): cycle guard for the free walker. A recursive UNIQUE ptr<T> graph can form a
// runtime CYCLE — e.g. Owner owns ptr<Child> and Child holds a ptr<Owner> back-ref to that same
// Owner (test_recursive_ptr_ser). The static descriptor cuts the cycle to an AIML_TD_PTR_REF, but
// `fre` followed it unconditionally → Owner→Child→Owner→… infinite recursion (stack overflow) and a
// double-free. ser_runtime.h documents the free walk as MEMOIZED; this set is that memoisation: each
// unique heap box (PTR_STRUCT / PTR_REF param2==0) is freed at most once per top-level free tree. A
// finite null-terminated chain (linked list) is unaffected — every node is a distinct address. It is
// NOT used for refcount models/shared (those terminate via the refcount) or inline value fields.
static thread_local std::unordered_set<const void*>* g_fre_seen = nullptr;

/* ── Debug logging (AIML_DEBUG=1 env var) ─────────────────────────────────── */
static int32_t g_aiml_ser_debug = (getenv("AIML_DEBUG") != nullptr) ? 1 : 0;
}  // namespace
// Depth-limited: only log STRUCT field traces up to depth 3 to avoid noise.
namespace {
static thread_local int32_t g_ser_depth = 0;

// ── Schema-Format-Guard ──────────────────────────────────────────────────────
// Every non-empty encoded blob carries an 8-byte header AFTER the 4-byte length
// prefix: [MAGIC(4)][schema_fp(4)].  On decode we verify both; a mismatch means
// the blob was written by an incompatible struct layout (stale KV data that
// predates a model change) — we then REFUSE to decode (leaving the caller's
// zero-initialised destination untouched → null strings/empty lists, safe) and
// log a clear, defined diagnostic instead of walking garbage → SIGSEGV.
// The fingerprint hashes the flat AimlTypeNode array (kind/param1/param2/offset/
// elem_size + count), so it changes whenever a field is added/reordered/resized.
// Cost: 8 bytes/value + one compare per decode; fp is O(n_nodes), computed per
// call but n_nodes is tiny (struct field count).  Set AIML_SER_NOGUARD=1 to
// bypass the check (emergency read of legacy data).
static const uint32_t AIML_SER_MAGIC = 0xA1F5C0DEU;
// spec/44_5: typed-RPC payload header [RPC_MAGIC][rpc_fp] — structural, layout-independent type check.
static const uint32_t AIML_RPC_MAGIC = 0xA1F5C0DFU;
static thread_local bool g_ser_rpc = false;
}  // namespace
extern "C" int32_t aiml_ser_set_rpc(int32_t on) {
    const int32_t prev = g_ser_rpc ? 1 : 0;
    g_ser_rpc = (on != 0);
    return prev;
}
namespace {
static int32_t g_ser_noguard = (getenv("AIML_SER_NOGUARD") != nullptr) ? 1 : 0;

// The guard is OPT-IN per operation via this thread-local flag — enabled ONLY by
// the persistent-KV layer (db_runtime), where stale on-disk data written by an
// incompatible struct layout is the real hazard.  It is left OFF for other
// serializer users (e.g. WS/mirror live messages), where two peers compiled with
// different import sets legitimately produce different node arrays and must still
// interoperate without a fingerprint check.
static thread_local bool g_ser_guard = false;
}  // namespace
// Returns the PREVIOUS value so callers can save/restore (nesting-safe RAII).
extern "C" int32_t aiml_ser_set_guard(int32_t on) {
    const int32_t prev = g_ser_guard ? 1 : 0;
    g_ser_guard = (on != 0);
    return prev;
}

// STRUCTURAL hash: follow the child indices and hash the STRUCTURE reached
// (kind/offset/elem_size/field-count), NOT the raw param1/param2 index VALUES —
// those are positions in the flat node array and depend on the compilation
// context (import set, type count), so hashing them would make the same logical
// struct fingerprint differently across processes/builds → false mismatches.
namespace {
static void aiml_ser_fp_walk(const AimlTypeNode* nodes, int32_t n,
                             int32_t idx, uint32_t& h, int32_t depth) {
    if (idx < 0 || idx >= n || depth > 64) { h = (h ^ 0xDEADBEEFU) * 16777619U; return; }
    const AimlTypeNode& nd = nodes[idx];
    h = (h ^ static_cast<uint32_t>(nd.kind))      * 16777619U;
    h = (h ^ static_cast<uint32_t>(nd.offset))    * 16777619U;
    h = (h ^ static_cast<uint32_t>(nd.elem_size)) * 16777619U;
    switch (nd.kind) {
        case AIML_TD_STRUCT: {
            const int32_t nf = nd.param1;
            const int32_t first = nd.param2;
            h = (h ^ static_cast<uint32_t>(nf)) * 16777619U;
            for (int32_t i = 0; i < nf; i++) { aiml_ser_fp_walk(nodes, n, first + i, h, depth + 1); }
            break;
        }
        case AIML_TD_LIST:
        case AIML_TD_BUFFER:
        case AIML_TD_PTR_STRUCT:
        case AIML_TD_MODEL:
        case AIML_TD_LIST_PTR:
        case AIML_TD_MAP_PTR:
        case AIML_TD_BUFFER_PTR:
            aiml_ser_fp_walk(nodes, n, nd.param1, h, depth + 1);
            break;
        case AIML_TD_MAP:
            aiml_ser_fp_walk(nodes, n, nd.param1, h, depth + 1);
            aiml_ser_fp_walk(nodes, n, nd.param2, h, depth + 1);
            break;
        case AIML_TD_PTR_REF:
            h = (h ^ static_cast<uint32_t>(nd.param1)) * 16777619U;   // recursive type-id (registry ref)
            break;
        case AIML_TD_RAWBYTES:
            h = (h ^ static_cast<uint32_t>(nd.param1)) * 16777619U;   // byte count
            break;
        default: break;                                  // primitives: kind already mixed in
    }
}
// spec/44_5: RPC fingerprint — kinds + nesting only (no offset/elem_size/registry ids), so a 32-bit
// WASM peer and a 64-bit native peer compute the same value for the same model.
static void aiml_ser_rpc_fp_walk(const AimlTypeNode* nodes, int32_t n, int32_t idx, uint32_t& h, int32_t depth) {
    if (idx < 0 || idx >= n || depth > 64) { h = (h ^ 0xDEADBEEFU) * 16777619U; return; }
    const AimlTypeNode& nd = nodes[idx];
    h = (h ^ static_cast<uint32_t>(nd.kind)) * 16777619U;
    switch (nd.kind) {
        case AIML_TD_STRUCT:
            h = (h ^ static_cast<uint32_t>(nd.param1)) * 16777619U;
            for (int32_t i = 0; i < nd.param1; i++) { aiml_ser_rpc_fp_walk(nodes, n, nd.param2 + i, h, depth + 1); }
            break;
        case AIML_TD_LIST: case AIML_TD_BUFFER: case AIML_TD_PTR_STRUCT: case AIML_TD_MODEL:
        case AIML_TD_LIST_PTR: case AIML_TD_MAP_PTR: case AIML_TD_BUFFER_PTR:
            aiml_ser_rpc_fp_walk(nodes, n, nd.param1, h, depth + 1);
            break;
        case AIML_TD_MAP:
            aiml_ser_rpc_fp_walk(nodes, n, nd.param1, h, depth + 1);
            aiml_ser_rpc_fp_walk(nodes, n, nd.param2, h, depth + 1);
            break;
        case AIML_TD_RAWBYTES:
            h = (h ^ static_cast<uint32_t>(nd.param1)) * 16777619U;   // wire byte count
            break;
        default: break;
    }
}
static uint32_t aiml_ser_rpc_fp(const AimlTypeNode* nodes, int32_t n_nodes) {
    uint32_t h = 2166136261U;
    aiml_ser_rpc_fp_walk(nodes, n_nodes, 0, h, 0);
    return h;
}
static uint32_t aiml_ser_schema_fp(const AimlTypeNode* nodes, int32_t n_nodes) {
    uint32_t h = 2166136261U;               // FNV-1a offset basis
    aiml_ser_fp_walk(nodes, n_nodes, 0, h, 0);   // root node is always index 0
    return h;
}
}  // namespace

// spec/31 §6.10: the same value, handed out.  The KV registry needs
// it to check a second open against the first.
extern "C" uint32_t aiml_ser_schema_fingerprint(const AimlTypeNode* nodes, int32_t n_nodes) {
    if (nodes == nullptr || n_nodes <= 0) { return 0U; }
    return aiml_ser_schema_fp(nodes, n_nodes);
}

// ── Internal struct mirrors ────────────────────────────────────────────────────
// These MUST match the LLVM-generated layouts exactly.
// Verified from list_impl.cpp, map_impl.cpp, compress_runtime.h, code_runtime.cpp.

// GenericList: { i32 size, i32 capacity, void* data }
// x86-64: offsets 0, 4, 8 — sizeof = 16
namespace {
struct SerList {
    int32_t size;
    int32_t capacity;
    void*   data;
};
}  // namespace
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(SerList) == 16, "SerList size mismatch — check list_impl.cpp");
#else
static_assert(sizeof(SerList) == 12, "SerList size mismatch (32-bit) — check list_impl.cpp");
#endif

// GenericMap: { i32 size, i32 capacity, i8* occupied, void* keys, void* values }
// x86-64: offsets 0, 4, 8, 16, 24 — sizeof = 32
namespace {
struct SerMap {
    int32_t  size;
    int32_t  capacity;
    int8_t*  occupied;
    void*    keys;
    void*    values;
};
}  // namespace
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(SerMap) == 32, "SerMap size mismatch — check map_impl.cpp");
#else
static_assert(sizeof(SerMap) == 20, "SerMap size mismatch (32-bit) — check map_impl.cpp");
#endif

// AimlBuffer: { i32 size, i32 cap, i32 read_idx, i32 write_idx, void* data }
// x86-64: offsets 0, 4, 8, 12, 16 (pointer 8-aligned at 16) — sizeof = 24
namespace {
struct SerBuffer {
    int32_t  size;
    int32_t  capacity;
    int32_t  read_idx;
    int32_t  write_idx;
    void*    data;
};
}  // namespace
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(SerBuffer) == 24, "SerBuffer size mismatch — check compress_runtime.h");
#else
static_assert(sizeof(SerBuffer) == 20, "SerBuffer size mismatch (32-bit) — check compress_runtime.h");
#endif

// ── Write helpers (little-endian) ─────────────────────────────────────────────

namespace {
static void w_u8(std::vector<uint8_t>& b, uint8_t v) {
    b.push_back(v);
}

static void w_i32(std::vector<uint8_t>& b, int32_t v) {
    uint32_t u{};
    aiml::rt::mem_copy(&u, &v, 4);
    b.push_back(static_cast<uint8_t>(( u        & 0xFF)));
    b.push_back(static_cast<uint8_t>(((u >>  8) & 0xFF)));
    b.push_back(static_cast<uint8_t>(((u >> 16) & 0xFF)));
    b.push_back(static_cast<uint8_t>(((u >> 24) & 0xFF)));
}

static void w_raw(std::vector<uint8_t>& b, const void* data, size_t n) {
    const uint8_t* const p = static_cast<const uint8_t*>(data);
    b.insert(b.end(), p, &p[n]);
}

// ── Read helpers (little-endian) ──────────────────────────────────────────────

static int32_t r_i32(const uint8_t* blob, int32_t& pos, int32_t end) {
    if (end - pos < 4) { g_dec_error = true; return 0; }  // truncated length/count prefix (F1), overflow-safe
    uint32_t u = static_cast<uint32_t>(blob[pos])
              | (static_cast<uint32_t>(blob[pos+1]) <<  8)
              | (static_cast<uint32_t>(blob[pos+2]) << 16)
              | (static_cast<uint32_t>(blob[pos+3]) << 24);
    pos += 4;
    int32_t v{}; aiml::rt::mem_copy(&v, &u, 4); return v;
}

// ── Key stride helper ─────────────────────────────────────────────────────────
// Returns the byte stride per entry in map->keys for a given key type node.
static int32_t key_stride(int32_t key_idx, const AimlTypeNode* ns, int32_t nn) {
    if (key_idx < 0 || key_idx >= nn) { return static_cast<int>(sizeof(char*)); }
    switch (static_cast<AimlTDKind>(ns[key_idx].kind)) {
    case AIML_TD_I8:       return 1;
    case AIML_TD_I16:      return 2;
    case AIML_TD_I32:      return 4;
    case AIML_TD_I64:      return 8;
    case AIML_TD_RAWBYTES: return ns[key_idx].param1;  // enum/opaque types (e.g. i32 enum = 4)
    default:               return static_cast<int>(sizeof(char*));
    }
}

// ── spec/61 §5.1 runtime type-descriptor registry (AIML_TD_PTR_REF, recursive ptr<T>) ─────────
struct AimlTypeReg { const AimlTypeNode* nodes; int32_t n; int32_t size; };
static std::vector<AimlTypeReg> g_type_registry;
}  // namespace
extern "C" void aiml_ser_register_type(int32_t id, const AimlTypeNode* nodes, int32_t n, int32_t size) {
    if (id < 0) { return; }
    if (static_cast<size_t>(id) >= g_type_registry.size()) { g_type_registry.resize(static_cast<size_t>(id) + 1, AimlTypeReg{nullptr, 0, 0}); }
    g_type_registry[static_cast<size_t>(id)] = AimlTypeReg{ nodes, n, size };
}
namespace {
static const AimlTypeReg* aiml_ser_lookup_type(int32_t id) {
    const AimlTypeReg* ret_val = nullptr;
    if (!(id < 0) && !(static_cast<size_t>(id) >= g_type_registry.size()) && !(g_type_registry[static_cast<size_t>(id)].nodes == nullptr)) {
        ret_val = &g_type_registry[static_cast<size_t>(id)];
    }
    return ret_val;
}
}  // namespace

// ── Forward declarations ──────────────────────────────────────────────────────

static void enc(std::vector<uint8_t>& buf,
                int32_t idx, const AimlTypeNode* ns, int32_t nn,
                const uint8_t* data);

namespace {
static void dec(const uint8_t* blob, int32_t& pos, int32_t end,
                int32_t idx, const AimlTypeNode* ns, int32_t nn,
                uint8_t* out);

static void fre(int32_t idx, const AimlTypeNode* ns, int32_t nn, uint8_t* data);
}  // namespace

// Diagnostic guard (opt-in via AIML_SER_FRE_GUARD=1): the recursive free (fre) AND encode (enc) walk
// a value model by its descriptor. If the model's state is corrupt (a garbage container size or a
// near-null handle pointer — the endphase-crash signature: SIGSEGV @0x28 in fre / (nil) in enc, map
// keys=0x21 values=0x1, list len>16M), the walk dereferences wild memory and crashes. When enabled,
// this validates each container size / handle pointer before use, logs the offending node
// (idx/kind/offset + value) so the corrupt field is named, and SKIPS it (free: skip; encode: emit
// empty) so the server keeps running instead of segfaulting. Off by default → no behaviour change.
// See memory endphase-crash-nested-free.
namespace {
static bool ser_fre_guard() {
    static int32_t on = -1;
    if (on < 0) { const char* const e = getenv("AIML_SER_FRE_GUARD"); on = (e != nullptr && *e != 0 && *e != '0') ? 1 : 0; }
    return on;
}
static inline bool ser_size_bad(intptr_t sz)  { return sz < 0 || sz > (1L << 24); }        // >16M elems = impossible
static inline bool ser_ptr_bad(const void* p) { return p != nullptr && reinterpret_cast<uintptr_t>(p) < 0x1000; } // near-null garbage
}  // namespace

// ── Encode (recursive) ────────────────────────────────────────────────────────

static void enc(std::vector<uint8_t>& buf,
                int32_t idx, const AimlTypeNode* ns, int32_t nn,
                const uint8_t* data) {
    if (idx < 0 || idx >= nn) { return; }
    const AimlTypeNode& n = ns[idx];

    switch (static_cast<AimlTDKind>(n.kind)) {

    // round4 §1/§3: CLONE-only leaf kinds — a live resource / weak edge is not wire-serialisable.
    // Skip explicitly (rather than silently) so the blob layout is well-defined; dec mirrors this.
    case AIML_TD_TENSOR:
    case AIML_TD_WEAK_REF:
    case AIML_TD_THREAD:
    case AIML_TD_GLTEX:
    case AIML_TD_GLCUBE:
    case AIML_TD_GLQUERY:
    case AIML_TD_GLBUFFER:
    case AIML_TD_GLVAO:
    case AIML_TD_PROCESS:
    case AIML_TD_ZIM:
    case AIML_TD_IFACE:
        break;
    // in-process only (chan models are not wire-serialisable): the pointer, retained by dec
    case AIML_TD_CHAN:
    case AIML_TD_HASHMAP: {
        w_raw(buf, data, sizeof(void*));
        uint64_t stamp = aiml_proc_stamp();      // §5.4.1: Herkunft mitschreiben
        w_raw(buf, &stamp, sizeof(stamp));
        break;
    }

    case AIML_TD_I8:
        w_u8(buf, *data);
        break;

    case AIML_TD_I16:
        w_raw(buf, data, 2);
        break;

    case AIML_TD_I32:
        w_raw(buf, data, 4);
        break;

    case AIML_TD_I64:
        w_raw(buf, data, 8);
        break;

    case AIML_TD_STRING: {
        const char* str = nullptr;
        aiml::rt::mem_copy(&str, data, sizeof(char*));
        const int32_t len = str != nullptr ? static_cast<int32_t>(aiml::rt::str_length(str)) : 0;
        w_i32(buf, len);
        if (len > 0) { w_raw(buf, str, static_cast<size_t>(len)); }
        break;
    }

    case AIML_TD_STRUCT: {
        // fields are laid out at [param2 .. param2+param1) in ns[]
        const int32_t nf = n.param1;
        const int32_t fi = n.param2;
        for (int32_t i = 0; i < nf; i++) {
            const AimlTypeNode& f = ns[fi + i];
            enc(buf, fi + i, ns, nn, &data[f.offset]);
        }
        break;
    }

    case AIML_TD_LIST: {
        // data points directly to the inline SerList struct
        const SerList* const list = reinterpret_cast<const SerList*>(data);
        if (ser_fre_guard() && (ser_size_bad(list->size) || ser_ptr_bad(list->data))) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt LIST (encode) node idx=%d offset=%d size=%ld data=%p — emitting empty\n",
                    idx, n.offset, static_cast<long>(list->size), static_cast<void*>(list->data));
            w_i32(buf, 0);
            break;
        }
        const int32_t count = (list->size > 0) ? list->size : 0;
        w_i32(buf, count);
        if (count > 0 && list->data != nullptr) {
            const int32_t esz = n.elem_size;
            uint8_t* const base = static_cast<uint8_t*>(list->data);
            for (int32_t i = 0; i < count; i++) {
                enc(buf, n.param1, ns, nn, &base[i * esz]);
            }
        }
        break;
    }

    case AIML_TD_MAP: {
        // data points directly to the inline SerMap struct
        // Dense format: write count, then for each entry 0..count-1: key then value.
        // map->keys is a dense array (no holes), indexed 0..size-1.
        const SerMap* const map = reinterpret_cast<const SerMap*>(data);
        if (ser_fre_guard() && (ser_size_bad(map->size) || ser_ptr_bad(map->keys) || ser_ptr_bad(map->values))) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt MAP (encode) node idx=%d offset=%d size=%ld keys=%p values=%p — emitting empty\n",
                    idx, n.offset, static_cast<long>(map->size), static_cast<void*>(map->keys), static_cast<void*>(map->values));
            w_i32(buf, 0);
            break;
        }
        const int32_t count = (map->size > 0) ? map->size : 0;
        w_i32(buf, count);
        if (count > 0 && map->keys != nullptr && map->values != nullptr) {
            const int32_t ksz = key_stride(n.param1, ns, nn);
            const int32_t vsz = n.elem_size;
            for (int32_t i = 0; i < count; i++) {
                enc(buf, n.param1, ns, nn, &static_cast<const uint8_t*>(map->keys)[i * ksz]);
                enc(buf, n.param2, ns, nn, &static_cast<const uint8_t*>(map->values)[i * vsz]);
            }
        }
        break;
    }

    case AIML_TD_BUFFER: {
        // data points directly to the inline SerBuffer struct
        const SerBuffer* const b = reinterpret_cast<const SerBuffer*>(data);
        if (ser_fre_guard() && (ser_size_bad(b->size) || ser_ptr_bad(b->data))) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt BUFFER (encode) node idx=%d offset=%d size=%ld data=%p — emitting empty\n",
                    idx, n.offset, static_cast<long>(b->size), static_cast<void*>(b->data));
            w_i32(buf, 0);
            break;
        }
        const int32_t sz = (b->size > 0) ? b->size : 0;
        w_i32(buf, sz);
        if (sz > 0 && b->data != nullptr) {
            const int32_t esz = n.elem_size > 0 ? n.elem_size : 1;
            w_raw(buf, b->data, static_cast<size_t>(sz) * esz);
        }
        break;
    }

    case AIML_TD_RAWBYTES:
        w_raw(buf, data, static_cast<size_t>(n.param1));
        break;

    case AIML_TD_PTR_STRUCT:
    case AIML_TD_MODEL: {
        // `data` points at the pointer slot in the parent.  Follow it; if
        // null, write a 0 marker; else write 1 + the inner struct bytes.
        // (MODEL shares the wire format with PTR_STRUCT — only alloc/free differ on decode.)
        const void* obj = nullptr;
        aiml::rt::mem_copy(&obj, data, sizeof(void*));
        if (obj == nullptr) {
            w_u8(buf, 0);
        } else {
            w_u8(buf, 1);
            enc(buf, n.param1, ns, nn, static_cast<const uint8_t*>(obj));
        }
        break;
    }

    case AIML_TD_LIST_PTR:
    case AIML_TD_MAP_PTR:
    case AIML_TD_BUFFER_PTR: {
        // spec/61 §5 Option B (memV3): the slot holds a POINTER to a list/map/buffer handle.
        // Follow it; 0 marker = null, else 1 + the inner container payload.
        const void* obj = nullptr;
        aiml::rt::mem_copy(&obj, data, sizeof(void*));
        if (obj == nullptr) { w_u8(buf, 0); }
        else { w_u8(buf, 1); enc(buf, n.param1, ns, nn, static_cast<const uint8_t*>(obj)); }
        break;
    }

    case AIML_TD_PTR_REF: {
        // spec/61 §5.1 (memV3): recursive ptr<T> — follow via the type registry.
        const void* obj = nullptr; aiml::rt::mem_copy(&obj, data, sizeof(void*));
        if (obj == nullptr) { w_u8(buf, 0); }
        else {
            w_u8(buf, 1);
            const AimlTypeReg* const r = aiml_ser_lookup_type(n.param1);
            if (r != nullptr) { enc(buf, 0, r->nodes, r->n, static_cast<const uint8_t*>(obj)); }
        }
        break;
    }

    // spec/78 §6: a ptr<Union> box.  Wire format: 0 marker = null; else 1 + i32 tag + the active
    // variant's payload (encoded via its struct subtree).  Mirror of the free/decode tag dispatch.
    case AIML_TD_UNION: {
        const void* box = nullptr; aiml::rt::mem_copy(&box, data, sizeof(void*));
        if (box == nullptr) { w_u8(buf, 0); }
        else {
            w_u8(buf, 1);
            int32_t tag = 0; aiml::rt::mem_copy(&tag, box, sizeof(int32_t));
            w_i32(buf, tag);
            const void* payload = nullptr;
            aiml::rt::mem_copy(&payload, &static_cast<const uint8_t*>(box)[sizeof(void*)], sizeof(void*));
            const int32_t ncases = n.param1;
            const int32_t first  = n.param2;
            for (int32_t i = 0; i < ncases; i++) {
                const int32_t ci = first + i;
                if (ci < 0 || ci >= nn) { break; }
                const AimlTypeNode& c = ns[ci];
                if (c.kind == AIML_TD_UNION_CASE && c.param1 == tag) {
                    if (payload != nullptr) { enc(buf, c.param2, ns, nn, static_cast<const uint8_t*>(payload)); }
                    break;
                }
            }
        }
        break;
    }
    case AIML_TD_UNION_CASE: break;   // metadata only
    }
}

// ── Decode (recursive) ────────────────────────────────────────────────────────

namespace {
static void dec_node(const uint8_t* blob, int32_t& pos, int32_t end,
                     int32_t idx, const AimlTypeNode* ns, int32_t nn, uint8_t* out);
// Depth-guarded entry (AP1): a hostile blob cannot drive unbounded recursion.
static void dec(const uint8_t* blob, int32_t& pos, int32_t end,
                int32_t idx, const AimlTypeNode* ns, int32_t nn,
                uint8_t* out) {
    static const int32_t    kDecMaxNest   = 64;
    if (++g_dec_nest > kDecMaxNest) { g_dec_error = true; --g_dec_nest; return; }
    dec_node(blob, pos, end, idx, ns, nn, out);
    --g_dec_nest;
}

static void dec_node(const uint8_t* blob, int32_t& pos, int32_t end,
                     int32_t idx, const AimlTypeNode* ns, int32_t nn, uint8_t* out) {
    if (idx < 0 || idx >= nn) { return; }
    const AimlTypeNode& n = ns[idx];

    switch (static_cast<AimlTDKind>(n.kind)) {

    // round4 §1/§3: CLONE-only leaf kinds — enc wrote no bytes for them, so dec consumes none and
    // leaves the (zero-initialised) slot null. A tensor/weak field does not survive a wire round-trip.
    case AIML_TD_TENSOR:
    case AIML_TD_WEAK_REF:
    case AIML_TD_THREAD:
    case AIML_TD_GLTEX:
    case AIML_TD_GLCUBE:
    case AIML_TD_GLQUERY:
    case AIML_TD_GLBUFFER:
    case AIML_TD_GLVAO:
    case AIML_TD_PROCESS:
    case AIML_TD_ZIM:
    case AIML_TD_IFACE:
        break;
    case AIML_TD_CHAN:
    case AIML_TD_HASHMAP: {
        // §5.4.1: read pointer AND stamp, compare, and only then adopt.
        void* handle = nullptr;
        if (end - pos >= static_cast<int>((sizeof(void*) + sizeof(uint64_t)))) {
            uint64_t stamp = 0;
            aiml::rt::mem_copy(&handle, &blob[pos], sizeof(handle)); pos += sizeof(handle);
            aiml::rt::mem_copy(&stamp, &blob[pos], sizeof(stamp));   pos += sizeof(stamp);
            if (stamp != aiml_proc_stamp()) {
                aiml::rt::err_print("[ser-ERROR] handle from another process (idx=%d off=%d) — decoded as null\n",
                        idx, n.offset);
                g_dec_error = true;
                handle = nullptr;                        // do NOT touch
            } else if (handle != nullptr) {
                if (n.kind == AIML_TD_CHAN) { aiml_chan_retain(handle); }
                else                        { aiml_hashmap_retain(handle); }
            } else {
                // No other case.
            }
        } else { g_dec_error = true; }
        aiml::rt::mem_copy(out, &handle, sizeof(handle));
        break;
    }

    // Truncated scalar = corrupt blob → flag it (F1); a valid blob always has all
    // field bytes present, so pos+N>end is never a legitimate decode.
    case AIML_TD_I8:
        if (end - pos >= 1) { *out = blob[pos]; ++pos; } else { g_dec_error = true; }
        break;

    case AIML_TD_I16:
        if (end - pos >= 2) { aiml::rt::mem_copy(out, &blob[pos], 2); pos += 2; } else { g_dec_error = true; }
        break;

    case AIML_TD_I32:
        if (end - pos >= 4) { aiml::rt::mem_copy(out, &blob[pos], 4); pos += 4; } else { g_dec_error = true; }
        break;

    case AIML_TD_I64:
        if (end - pos >= 8) { aiml::rt::mem_copy(out, &blob[pos], 8); pos += 8; } else { g_dec_error = true; }
        break;

    case AIML_TD_STRING: {
        const int32_t len = r_i32(blob, pos, end);
        char* str = nullptr;
        // Overflow-safe bound (P0.1): NEVER compute pos+len — `len` is blob-controlled
        // and pos+len can signed-overflow, defeating the check → giant aiml_str_alloc /
        // OOB memcpy.  pos<=end holds by construction, so compare against remaining
        // bytes (end-pos, always >=0).
        const bool fits = len > 0 && len <= end - pos;
        if (fits ? dec_budget(static_cast<size_t>(len)) : false) {
            // Refcounted alloc — when aiml_ser_free_decoded later releases
            // this slot, it uses aiml_str_decref; if the user has aliased
            // the pointer to a local variable (incref'd), the string survives.
            str = aiml_str_alloc(len);
            aiml::rt::mem_copy(str, &blob[pos], static_cast<size_t>(len));
            pos += len;
        } else {
            // len==0 is a VALID empty string (no error).  len<0 or a length that runs
            // past the remaining bytes is corruption/truncation → flag it (F1).
            // (A truncated length prefix is already flagged inside r_i32.)
            if (len != 0) { g_dec_error = true; }
            str = aiml_str_alloc(0);
        }
        aiml::rt::mem_copy(out, &str, sizeof(char*));
        break;
    }

    case AIML_TD_STRUCT: {
        const int32_t nf = n.param1;
        const int32_t fi = n.param2;
        if (g_aiml_ser_debug != 0 && g_ser_depth <= 1) {
            aiml::rt::err_print("[ser-DBG] STRUCT idx=%d nf=%d off=%d sz=%d pos=%d depth=%d\n",
                    idx, nf, n.offset, n.elem_size, pos, g_ser_depth);
        }
        g_ser_depth++;
        for (int32_t i = 0; i < nf; i++) {
            const AimlTypeNode& f = ns[fi + i];
            const int32_t pos_before = pos;
            dec(blob, pos, end, fi + i, ns, nn, &out[f.offset]);
            if (g_aiml_ser_debug != 0 && g_ser_depth <= 1) {
                aiml::rt::err_print("[ser-DBG] d%d field[%d] kind=%d off=%d esz=%d pos=%d->%d bytes=%d\n",
                        g_ser_depth, i, f.kind, f.offset, f.elem_size, pos_before, pos, pos - pos_before);
            }
        }
        g_ser_depth--;
        break;
    }

    case AIML_TD_LIST: {
        int32_t count = r_i32(blob, pos, end);
        const int32_t esz = n.elem_size;
        // Every element occupies >= 1 wire byte → a count above the remaining bytes is a lie (AP1:
        // a small frame must not drive a huge allocation). That structural bound plus the decode
        // budget are the real guards; there is no arbitrary element cap, so a legitimately large
        // list survives a deep-copy / decode instead of being silently emptied.
        const bool bad_count = count < 0 || count > end - pos;
        if (bad_count ? true : !dec_budget(static_cast<size_t>((count > 0 ? count : 4)) * static_cast<size_t>((esz > 0 ? esz : 1)))) {
            if (count < 0 || count > end - pos) {
                aiml::rt::err_print("[ser-ERROR] absurd LIST count=%d idx=%d off=%d esz=%d pos=%d end=%d — aborting decode\n",
                        count, idx, n.offset, esz, pos - 4, end);
            }
            g_dec_error = true;
            pos = end;  // skip remaining blob data; subsequent fields all read as 0
            count = 0;
        }
        // out points directly to the inline SerList struct
        SerList* const list = reinterpret_cast<SerList*>(out);
        list->size     = count;
        list->capacity = count > 0 ? count : 4;
        const size_t alloc = static_cast<size_t>((list->capacity)) * esz;
        list->data = aiml::rt::mem_alloc(alloc > 0 ? alloc : 1);
        aiml::rt::mem_fill(list->data, 0, alloc > 0 ? alloc : 1);
        uint8_t* const base = static_cast<uint8_t*>(list->data);
        for (int32_t i = 0; i < count; i++) {
            // Abort on a prior decode error so a corrupt count/element can't drive
            // further allocations; already-decoded elements stay freeable (P0.2).
            if (g_dec_error) { break; }
            dec(blob, pos, end, n.param1, ns, nn, &base[i * esz]);
        }
        break;
    }

    case AIML_TD_MAP: {
        // Dense format: read count, then decode each key+value into slots 0..count-1.
        int32_t count = r_i32(blob, pos, end);
        // As for LIST: the "count <= remaining bytes" structural bound is the guard; no arbitrary cap.
        if (count < 0 || count > end - pos) {
            aiml::rt::err_print("[ser-ERROR] absurd MAP count=%d idx=%d off=%d pos=%d end=%d — aborting decode\n",
                    count, idx, n.offset, pos - 4, end);
            g_dec_error = true;
            pos = end;
            count = 0;
        }
        // out points directly to the inline SerMap struct
        SerMap* const map   = reinterpret_cast<SerMap*>(out);
        int32_t cap       = count > 0 ? count : 4;
        const int32_t ksz       = key_stride(n.param1, ns, nn);
        const int32_t vsz       = n.elem_size;
        if (!dec_budget(static_cast<size_t>(cap) * static_cast<size_t>((1 + (ksz > 0 ? ksz : 1) + (vsz > 0 ? vsz : 1))))) { count = 0; cap = 4; pos = end; }
        map->size     = count;
        map->capacity = cap;
        map->occupied = static_cast<int8_t*>(aiml::rt::mem_alloc_zeroed(static_cast<size_t>(cap), 1));
        map->keys     = aiml::rt::mem_alloc_zeroed(static_cast<size_t>(cap), static_cast<size_t>(ksz) > 0 ? static_cast<size_t>(ksz) : 1);
        map->values   = aiml::rt::mem_alloc_zeroed(static_cast<size_t>(cap), static_cast<size_t>(vsz) > 0 ? static_cast<size_t>(vsz) : 1);
        for (int32_t i = 0; i < count; i++) {
            // Fewer bytes than announced entries = truncation → flag it (was a silent
            // break).  Also abort if a sub-decode already failed (P0.2).
            if (pos >= end || g_dec_error) { g_dec_error = true; break; }
            map->occupied[i] = 1;
            dec(blob, pos, end, n.param1, ns, nn, &static_cast<uint8_t*>(map->keys)[i * ksz]);
            dec(blob, pos, end, n.param2, ns, nn, &static_cast<uint8_t*>(map->values)[i * vsz]);
        }
        break;
    }

    case AIML_TD_BUFFER: {
        const int32_t sz = r_i32(blob, pos, end);
        // out points directly to the inline SerBuffer struct
        SerBuffer* const b = reinterpret_cast<SerBuffer*>(out);
        aiml::rt::mem_fill(b, 0, sizeof(SerBuffer));
        const int32_t esz = n.elem_size > 0 ? n.elem_size : 1;
        // Validate BEFORE allocating (P0.2): non-negative size, and the payload must
        // fit in the remaining bytes.  Overflow-safe: compare via division instead of
        // computing sz*esz (which can overflow) or pos+bytes (signed overflow).
        const bool bad_size = sz < 0 || (sz > 0 && static_cast<size_t>(sz) > static_cast<size_t>((end - pos)) / static_cast<size_t>(esz));
        if (bad_size ? true : !dec_budget(static_cast<size_t>((sz > 0 ? sz : 4)) * static_cast<size_t>(esz))) {
            g_dec_error = true;
            b->size = 0; b->capacity = 4;
            b->data = aiml::rt::mem_alloc_zeroed(static_cast<size_t>(b->capacity), static_cast<size_t>(esz));
            break;
        }
        b->size     = sz;
        b->capacity = sz > 0 ? sz : 4;
        const size_t alloc = static_cast<size_t>(b->capacity) * static_cast<size_t>(esz);
        b->data = aiml::rt::mem_alloc_zeroed(1, alloc > 0 ? alloc : 1);
        if (sz > 0) {
            const size_t bytes = static_cast<size_t>(sz) * static_cast<size_t>(esz);   // no overflow: bounded above
            aiml::rt::mem_copy(b->data, &blob[pos], bytes);
            pos += static_cast<int>(bytes);
        }
        break;
    }

    case AIML_TD_RAWBYTES:
        // Overflow-safe remaining-length check; truncated fixed-bytes field = error (P0.2).
        if (n.param1 >= 0 && n.param1 <= end - pos) {
            aiml::rt::mem_copy(out, &blob[pos], static_cast<size_t>(n.param1));
            pos += n.param1;
        } else {
            g_dec_error = true;
        }
        break;

    case AIML_TD_PTR_STRUCT:
    case AIML_TD_MODEL: {
        // Read marker byte.  0 → store null pointer.  1 → allocate the inner struct, decode the
        // subtree into it, store the pointer in the slot. PTR_STRUCT calloc's a plain heap struct;
        // AIML_TD_MODEL allocates a refcounted MODL shell (header + refcount 1) so the decoded
        // reference is lifetime-managed like every other v2 model.
        uint8_t marker = 0;
        if (pos < end) { marker = blob[pos]; ++pos; }
        else { g_dec_error = true; }   // missing marker byte = truncation, not valid null (P0.2)
        void* obj = nullptr;
        if (marker != 0) {
            const size_t inner_sz = static_cast<size_t>((n.elem_size > 0 ? n.elem_size : static_cast<int32_t>(sizeof(void*))));
            if (dec_budget(inner_sz)) {
                obj = (n.kind == AIML_TD_MODEL) ? aiml_model_alloc(inner_sz) : aiml::rt::mem_alloc_zeroed(1, inner_sz);
            }
            if (obj != nullptr) {
                dec(blob, pos, end, n.param1, ns, nn, static_cast<uint8_t*>(obj));
            }
        }
        aiml::rt::mem_copy(out, &obj, sizeof(void*));
        break;
    }

    case AIML_TD_LIST_PTR:
    case AIML_TD_MAP_PTR:
    case AIML_TD_BUFFER_PTR: {
        // spec/61 §5 Option B (memV3): a container FIELD is ALWAYS a live refcounted handle, never
        // null — field access (.len/.at/push/…) unconditionally derefs it, exactly like a plain-decl
        // empty container. So allocate an (empty) handle even for the 0 marker (empty/absent list);
        // only marker != 0 decodes inner elements into its struct part. Previously the 0 marker left
        // the field null, so `deserialize` of a model with an empty container field (e.g. TestCard
        // {abilities:[]}) crashed on the first `.len` (test_serialize_struct + the whole
        // serialize/persist/db cluster). No inner bytes are consumed for the 0 marker, so the blob
        // position is unchanged.
        uint8_t marker = 0;
        if (pos < end) { marker = blob[pos]; ++pos; } else { g_dec_error = true; }
        void* obj = (n.kind == AIML_TD_MAP_PTR) ? aiml_map_handle_new()
            : (n.kind == AIML_TD_BUFFER_PTR) ? aiml_buffer_handle_new()
            : aiml_list_handle_new();
        if (obj != nullptr && marker != 0) { dec(blob, pos, end, n.param1, ns, nn, static_cast<uint8_t*>(obj)); }
        aiml::rt::mem_copy(out, &obj, sizeof(void*));
        break;
    }

    case AIML_TD_PTR_REF: {
        // spec/61 §5.1 (memV3): recursive ptr<T> — alloc via the registry and decode recursively.
        uint8_t marker = 0;
        if (pos < end) { marker = blob[pos]; ++pos; } else { g_dec_error = true; }
        void* obj = nullptr;
        if (marker != 0) {
            const AimlTypeReg* const r = aiml_ser_lookup_type(n.param1);
            if (r != nullptr) {
                const size_t sz = static_cast<size_t>((n.elem_size > 0 ? n.elem_size : r->size));
                obj = (n.param2 != 0) ? aiml_model_alloc(sz) : aiml::rt::mem_alloc_zeroed(1, sz > 0 ? sz : 1);
                if (obj != nullptr) { dec(blob, pos, end, 0, r->nodes, r->n, static_cast<uint8_t*>(obj)); }
            }
        }
        aiml::rt::mem_copy(out, &obj, sizeof(void*));
        break;
    }

    // spec/78 §6: a ptr<Union> box.  0 marker → null; else read the i32 tag, plain-allocate the
    // matching variant model (its struct subtree carries elem_size), decode into it, then build the
    // box { tag, payload }.  Plain allocation (not aiml_model_alloc) matches construction / free.
    case AIML_TD_UNION: {
        uint8_t marker = 0;
        if (pos < end) { marker = blob[pos]; ++pos; } else { g_dec_error = true; }
        void* box = nullptr;
        if (marker != 0) {
            const int32_t tag = r_i32(blob, pos, end);
            const int32_t ncases = n.param1;
            const int32_t first  = n.param2;
            void* payload = nullptr;
            for (int32_t i = 0; i < ncases; i++) {
                const int32_t ci = first + i;
                if (ci < 0 || ci >= nn) { break; }
                const AimlTypeNode& c = ns[ci];
                if (c.kind == AIML_TD_UNION_CASE && c.param1 == tag) {
                    const int32_t vidx = c.param2;
                    const size_t vsz = (vidx >= 0 && vidx < nn && ns[vidx].elem_size > 0)
                                       ? static_cast<size_t>(ns[vidx].elem_size) : sizeof(void*);
                    if (dec_budget(vsz)) { payload = aiml::rt::mem_alloc_zeroed(1, vsz); }
                    if (payload != nullptr) { dec(blob, pos, end, vidx, ns, nn, static_cast<uint8_t*>(payload)); }
                    break;
                }
            }
            if (dec_budget(2 * sizeof(void*))) { box = aiml::rt::mem_alloc_zeroed(1, 2 * sizeof(void*)); }
            if (box != nullptr) {
                aiml::rt::mem_copy(box, &tag, sizeof(int32_t));
                aiml::rt::mem_copy(&static_cast<uint8_t*>(box)[sizeof(void*)], &payload, sizeof(void*));
            } else if (payload != nullptr) {
                aiml::rt::mem_release(payload);   // box alloc failed (budget) — don't leak the variant
            }
        }
        aiml::rt::mem_copy(out, &box, sizeof(void*));
        break;
    }
    case AIML_TD_UNION_CASE: break;   // metadata only
    }
}

// ── Free decoded heap fields (recursive) ─────────────────────────────────────

static void fre(int32_t idx, const AimlTypeNode* ns, int32_t nn, uint8_t* data) {
    if (idx < 0 || idx >= nn) { return; }
    const AimlTypeNode& n = ns[idx];

    switch (static_cast<AimlTDKind>(n.kind)) {

    case AIML_TD_STRING: {
        char* str = nullptr;
        aiml::rt::mem_copy(&str, data, sizeof(char*));
        if (str != nullptr) {
            // Refcount release — only actually frees when no aliased user var
            // is still holding a reference.  Was `free(str)` until the UAF
            // repro (tests/test_mirror_close_string_uaf.aiml).
            aiml_str_decref(str);
            str = nullptr;
            aiml::rt::mem_copy(data, &str, sizeof(char*));
        }
        break;
    }

    case AIML_TD_STRUCT: {
        const int32_t nf = n.param1;
        const int32_t fi = n.param2;
        for (int32_t i = 0; i < nf; i++) {
            const AimlTypeNode& f = ns[fi + i];
            fre(fi + i, ns, nn, &data[f.offset]);
        }
        break;
    }

    case AIML_TD_LIST: {
        // data points directly to the inline SerList struct
        SerList* const list = reinterpret_cast<SerList*>(data);
        if (ser_fre_guard() && (ser_size_bad(list->size) || ser_ptr_bad(list->data))) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt LIST node idx=%d offset=%d size=%ld data=%p elem_size=%d — skipping free\n",
                    idx, n.offset, static_cast<long>(list->size), static_cast<void*>(list->data), n.elem_size);
            break;
        }
        if (list->data != nullptr && list->size > 0) {
            const int32_t esz = n.elem_size;
            uint8_t* const base = static_cast<uint8_t*>(list->data);
            for (int32_t i = 0; i < list->size; i++) {
                fre(n.param1, ns, nn, &base[i * esz]);
            }
            aiml::rt::mem_release(list->data);
            list->data = nullptr;
        } else if (list->data != nullptr) {
            aiml::rt::mem_release(list->data);
            list->data = nullptr;
        } else {
            // No other case.
        }
        // do NOT free list itself — it is inline in the parent struct
        break;
    }

    case AIML_TD_MAP: {
        // data points directly to the inline SerMap struct
        // Dense: free heap allocations for entries 0..size-1, then free arrays.
        SerMap* const map = reinterpret_cast<SerMap*>(data);
        if (ser_fre_guard() && (ser_size_bad(map->size) || ser_ptr_bad(map->keys) || ser_ptr_bad(map->values))) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt MAP node idx=%d offset=%d size=%ld keys=%p values=%p — skipping free\n",
                    idx, n.offset, static_cast<long>(map->size), static_cast<void*>(map->keys), static_cast<void*>(map->values));
            break;
        }
        if (map->size > 0 && map->keys != nullptr && map->values != nullptr) {
            const int32_t ksz = key_stride(n.param1, ns, nn);
            const int32_t vsz = n.elem_size;
            if (g_aiml_ser_debug != 0) {
                aiml::rt::err_print("[ser-DBG] MAP-FREE size=%ld ksz=%d vsz=%d valkind=%d valesz=%d valparam1=%d\n",
                        static_cast<long>(map->size), ksz, vsz, static_cast<int>(ns[n.param2].kind),
                        static_cast<int>(ns[n.param2].elem_size), static_cast<int>(ns[n.param2].param1));
            }
            for (int32_t i = 0; i < map->size; i++) {
                fre(n.param1, ns, nn, &static_cast<uint8_t*>(map->keys)[i * ksz]);
                fre(n.param2, ns, nn, &static_cast<uint8_t*>(map->values)[i * vsz]);
            }
        }
        if (map->occupied != nullptr) { aiml::rt::mem_release(map->occupied); map->occupied = nullptr; }
        if (map->keys != nullptr)     { aiml::rt::mem_release(map->keys);     map->keys     = nullptr; }
        if (map->values != nullptr)   { aiml::rt::mem_release(map->values);   map->values   = nullptr; }
        map->size = 0; map->capacity = 0;
        // do NOT free map itself — it is inline in the parent struct
        break;
    }

    case AIML_TD_BUFFER: {
        // data points directly to the inline SerBuffer struct
        SerBuffer* const b = reinterpret_cast<SerBuffer*>(data);
        if (ser_fre_guard() && (ser_size_bad(b->size) || ser_ptr_bad(b->data))) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt BUFFER node idx=%d offset=%d size=%ld data=%p — skipping free\n",
                    idx, n.offset, static_cast<long>(b->size), static_cast<void*>(b->data));
            break;
        }
        if (b->data != nullptr && b->size > 0) {
            const int32_t esz = n.elem_size > 0 ? n.elem_size : 1;
            uint8_t* const base = static_cast<uint8_t*>(b->data);
            for (int32_t i = 0; i < b->size; i++) {
                fre(n.param1, ns, nn, &base[i * esz]);
            }
            aiml::rt::mem_release(b->data);
        } else if (b->data != nullptr) {
            aiml::rt::mem_release(b->data);
        } else {
            // No other case.
        }
        // do NOT free b itself — it is inline in the parent struct
        break;
    }

    case AIML_TD_PTR_STRUCT: {
        // Free the inner struct's heap allocations + the struct allocation
        // itself.  data is the pointer slot.
        void* obj = nullptr;
        aiml::rt::mem_copy(&obj, data, sizeof(void*));
        if (ser_fre_guard() && ser_ptr_bad(obj)) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt PTR_STRUCT handle node idx=%d offset=%d obj=%p — skipping free\n",
                    idx, n.offset, obj);
            break;
        }
        if (obj != nullptr) {
            // Cycle guard: skip a box already freed on this teardown (a back-ref that closes a
            // recursive-ptr cycle) — otherwise the follow re-enters and double-frees / overflows.
            if ((g_fre_seen == nullptr) ? true : g_fre_seen->insert(obj).second) {
                fre(n.param1, ns, nn, static_cast<uint8_t*>(obj));
                aiml::rt::mem_release(obj);
            }
            obj = nullptr;
            aiml::rt::mem_copy(data, &obj, sizeof(void*));
        }
        break;
    }

    case AIML_TD_MODEL: {
        // AIML v2: a refcounted MODEL reference. Decref; only when it hits 0 do we free the inner
        // heap (fre at the struct subtree n.param1 — NOT node 0, so aiml_model_decref cannot be
        // used here) and the shell. A shared reference (refcount>1) is just decremented. The slot is
        // nulled so a second free is a null no-op.
        void* obj = nullptr;
        aiml::rt::mem_copy(&obj, data, sizeof(void*));
        if (ser_fre_guard() && ser_ptr_bad(obj)) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt MODEL handle node idx=%d offset=%d obj=%p — skipping free\n",
                    idx, n.offset, obj);
            break;
        }
        if ((obj != nullptr) ? (aiml_model_dec_hits_zero(obj) != 0) : false) {
            fre(n.param1, ns, nn, static_cast<uint8_t*>(obj));
            aiml_model_free_shell(obj);
        }
        obj = nullptr;
        aiml::rt::mem_copy(data, &obj, sizeof(void*));
        break;
    }

    case AIML_TD_LIST_PTR:
    case AIML_TD_MAP_PTR:
    case AIML_TD_BUFFER_PTR: {
        // spec/61 §5 Option B (memV3): list/map/buffer handle behind a pointer. Decref via the rc
        // header; at rc 0 free the container's arrays/elements (fre at the inner node) and block.
        void* obj = nullptr;
        aiml::rt::mem_copy(&obj, data, sizeof(void*));
        if (ser_fre_guard() && ser_ptr_bad(obj)) {
            aiml::rt::err_print("[SER_FRE_GUARD] corrupt CONTAINER_PTR handle node idx=%d offset=%d kind=%d obj=%p — skipping free\n",
                    idx, n.offset, static_cast<int>(n.kind), obj);
            break;
        }
        if (obj != nullptr) {
            int32_t* const rc = reinterpret_cast<int32_t*>((&static_cast<char*>(obj)[-8]));
            aiml_trace_fre_log("FRE_PTR", obj, *rc - 1);
            if (--(*rc) <= 0) {
                aiml_trace_fre_log("FRE_FREE", obj, *rc);
                fre(n.param1, ns, nn, static_cast<uint8_t*>(obj));   // frees arrays + per-element heap
                aiml::rt::mem_release(&static_cast<char*>(obj)[-8]);                    // free the handle block
            }
        }
        obj = nullptr;
        aiml::rt::mem_copy(data, &obj, sizeof(void*));
        break;
    }

    case AIML_TD_PTR_REF: {
        // spec/61 §5.1 (memV3): recursive ptr<T>/shared<T> — free/decref via the type registry.
        void* obj = nullptr;
        aiml::rt::mem_copy(&obj, data, sizeof(void*));
        if (obj != nullptr) {
            const AimlTypeReg* const r = aiml_ser_lookup_type(n.param1);
            if (n.param2 != 0) {                         // refcount MODEL: decref, free inner+shell at 0
                if (aiml_model_dec_hits_zero(obj) != 0) {
                    if (r != nullptr) { fre(0, r->nodes, r->n, static_cast<uint8_t*>(obj)); }
                    aiml_model_free_shell(obj);
                }
            } else {                                     // unique ptr box: free inner heap + the box
                // Cycle guard (see AIML_TD_PTR_STRUCT): a back-ref closing a recursive-ptr cycle
                // points at a box already being freed — free each unique box at most once.
                if ((g_fre_seen == nullptr) ? true : g_fre_seen->insert(obj).second) {
                    if (r != nullptr) { fre(0, r->nodes, r->n, static_cast<uint8_t*>(obj)); }
                    aiml::rt::mem_release(obj);
                }
            }
        }
        obj = nullptr;
        aiml::rt::mem_copy(data, &obj, sizeof(void*));
        break;
    }

    // round4 §1/§2/§3: CLONE-only leaf kinds. They never appear in Existing (wire/scope-drop)
    // descriptors, so fre normally never sees them — but if a clone descriptor is ever used to free a
    // partially-built clone, a weak ref must be a no-op (not owned) and a tensor a proper resource drop.
    case AIML_TD_WEAK_REF:
        break;   // weak edge — not owned, nothing to free
    case AIML_TD_TENSOR: {
        void* t = nullptr; aiml::rt::mem_copy(&t, data, sizeof(t));
        if (t != nullptr) { aiml_tensor_free(t); }
        t = nullptr; aiml::rt::mem_copy(data, &t, sizeof(t));
        break;
    }
    case AIML_TD_CHAN: {
        void* c = nullptr; aiml::rt::mem_copy(&c, data, sizeof(c));
        aiml_chan_release(c);
        c = nullptr; aiml::rt::mem_copy(data, &c, sizeof(c));
        break;
    }
    case AIML_TD_HASHMAP: {
        void* h = nullptr; aiml::rt::mem_copy(&h, data, sizeof(h));
        aiml_hashmap_release(h);
        h = nullptr; aiml::rt::mem_copy(data, &h, sizeof(h));
        break;
    }
    case AIML_TD_THREAD: {
        void* t = nullptr; aiml::rt::mem_copy(&t, data, sizeof(t));
        aiml_thread_handle_drop(t);
        t = nullptr; aiml::rt::mem_copy(data, &t, sizeof(t));
        break;
    }
    case AIML_TD_GLTEX: {
        void* t = nullptr; aiml::rt::mem_copy(&t, data, sizeof(t));
        aiml_gl_texture_release(t);
        t = nullptr; aiml::rt::mem_copy(data, &t, sizeof(t));
        break;
    }
    case AIML_TD_PROCESS: {
        void* p = nullptr; aiml::rt::mem_copy(&p, data, sizeof(p));
#ifndef __EMSCRIPTEN__   // no process runtime in wasm
        aiml_process_release(p);
#endif
        p = nullptr; aiml::rt::mem_copy(data, &p, sizeof(p));
        break;
    }
    case AIML_TD_ZIM: {
        // spec/33_2 §6.1: the handle is released at scope end too, not only by zim.close.
        void* z = nullptr; aiml::rt::mem_copy(&z, data, sizeof(z));
#ifndef __EMSCRIPTEN__   // no libzim in wasm
        aiml_zim_close(z);
#endif
        z = nullptr; aiml::rt::mem_copy(data, &z, sizeof(z));
        break;
    }
    case AIML_TD_IFACE: {
        // An owning interface box: the concrete type frees itself through the free slot
        // its vtable carries (a classgroup container runs its __dtor there).
        void* obj = nullptr; void* vtbl = nullptr;
        aiml::rt::mem_copy(&obj, data, sizeof(obj));
        aiml::rt::mem_copy(&vtbl, &data[sizeof(void*)], sizeof(vtbl));
        if (obj != nullptr && vtbl != nullptr) {
            typedef void (*FreeSlot)(void*);
            const FreeSlot fn = (static_cast<FreeSlot*>(vtbl))[n.param1];
            if (fn != nullptr) { fn(obj); }
        }
        obj = nullptr; vtbl = nullptr;
        aiml::rt::mem_copy(data, &obj, sizeof(obj));
        aiml::rt::mem_copy(&data[sizeof(void*)], &vtbl, sizeof(vtbl));
        break;
    }
    case AIML_TD_GLBUFFER:
    case AIML_TD_GLVAO: {
        void* h = nullptr; aiml::rt::mem_copy(&h, data, sizeof(h));
        if (n.kind == AIML_TD_GLBUFFER) { aiml_gl_buffer_delete(h); }
        else { aiml_gl_vao_delete(h); }
        h = nullptr; aiml::rt::mem_copy(data, &h, sizeof(h));
        break;
    }
    case AIML_TD_GLQUERY: {
        void* q = nullptr; aiml::rt::mem_copy(&q, data, sizeof(q));
        aiml_gl_timer_query_release(q);
        q = nullptr; aiml::rt::mem_copy(data, &q, sizeof(q));
        break;
    }
    case AIML_TD_GLCUBE: {
        void* c = nullptr; aiml::rt::mem_copy(&c, data, sizeof(c));
        aiml_gl_cubemap_release(c);
        c = nullptr; aiml::rt::mem_copy(data, &c, sizeof(c));
        break;
    }

    // spec/78 §6: an owning ptr<Union> box { i32 tag, i8* payload }.  Tag-dispatch the deep-free of
    // the active variant model (its own heap, recursively), then release the payload and the box.
    // The payload is a plain-allocated model (visitNewExpr / deserialize both calloc it, no MODL
    // header), so it is released like a unique ptr box, not decref'd.  Null the slot afterward.
    case AIML_TD_UNION: {
        void* box = nullptr; aiml::rt::mem_copy(&box, data, sizeof(box));
        if (box != nullptr) {
            int32_t tag = 0; aiml::rt::mem_copy(&tag, box, sizeof(int32_t));
            void* payload = nullptr;
            aiml::rt::mem_copy(&payload, &static_cast<uint8_t*>(box)[sizeof(void*)], sizeof(void*));
            const int32_t ncases = n.param1;
            const int32_t first  = n.param2;
            for (int32_t i = 0; i < ncases; i++) {
                const int32_t ci = first + i;
                if (ci < 0 || ci >= nn) { break; }
                const AimlTypeNode& cnode = ns[ci];
                if (cnode.kind == AIML_TD_UNION_CASE && cnode.param1 == tag) {
                    if (payload != nullptr) { fre(cnode.param2, ns, nn, static_cast<uint8_t*>(payload)); }
                    break;
                }
            }
            if (payload != nullptr) { aiml::rt::mem_release(payload); }
            aiml::rt::mem_release(box);
        }
        box = nullptr; aiml::rt::mem_copy(data, &box, sizeof(box));
        break;
    }
    case AIML_TD_UNION_CASE:
        break;   // metadata only — reached via a UNION node's case table, never a field leaf

    // I8/I16/I32/I64/RAWBYTES — no heap allocations
    default:
        break;
    }
}
}  // namespace

// ── Retain (incref) — the mirror of `fre` ─────────────────────────────────────
// spec/61 §7: a value aggregate COPY (assignment / pass-by-value) is member-wise SHARE: each
// string/container/shared-model field gets an incref so the two aggregates co-own one referent with
// a balanced refcount (each side's later drop = one decref → freed exactly once). This is the
// counterpart to `fre` (which decrefs). Used by aiml_ser_retain after a struct bit-copy so a
// `store: [ref<Model>, view]` shares the source's heap instead of aliasing it unbalanced (which
// double-freed) or deep-copying it (which §7 forbids — deep independence is `clone`).
namespace {
static void ret(int32_t idx, const AimlTypeNode* ns, int32_t nn, uint8_t* data) {
    if (!(idx < 0) && !(idx >= nn)) {
        const AimlTypeNode& n = ns[idx];
        switch (static_cast<AimlTDKind>(n.kind)) {
        case AIML_TD_STRING: {
            char* str = nullptr; aiml::rt::mem_copy(&str, data, sizeof(char*));
            if (str != nullptr) { aiml_str_incref(str); }
            break;
        }
        case AIML_TD_STRUCT: {
            const int32_t nf = n.param1;
            const int32_t fi = n.param2;
            for (int32_t i = 0; i < nf; i++) { ret(fi + i, ns, nn, &data[ns[fi + i].offset]); }
            break;
        }
        case AIML_TD_LIST_PTR:   { void* o=nullptr; aiml::rt::mem_copy(&o,data,sizeof(o)); if(o != nullptr) { aiml_list_handle_incref(o); }   break; }
        case AIML_TD_MAP_PTR:    { void* o=nullptr; aiml::rt::mem_copy(&o,data,sizeof(o)); if(o != nullptr) { aiml_map_handle_incref(o); }    break; }
        case AIML_TD_BUFFER_PTR: { void* o=nullptr; aiml::rt::mem_copy(&o,data,sizeof(o)); if(o != nullptr) { aiml_buffer_handle_incref(o); } break; }
        case AIML_TD_MODEL: {   // refcounted %M* reference — co-own by one incref
            void* o=nullptr; aiml::rt::mem_copy(&o,data,sizeof(o)); if(o != nullptr) { aiml_model_incref(o); }
            break;
        }
        case AIML_TD_PTR_REF: {  // recursive: only a refcount MODEL/shared (param2!=0) is shareable
            void* o=nullptr; aiml::rt::mem_copy(&o,data,sizeof(o));
            if (o != nullptr && n.param2 != 0) { aiml_model_incref(o); }
            // param2==0 = a unique ptr<T> box: move-only, §7 forbids sharing it — no incref (a value
            // model carrying one is not copyable; this path should not be reached for a share).
            break;
        }
        case AIML_TD_CHAN: {
            void* c = nullptr; aiml::rt::mem_copy(&c, data, sizeof(c));
            aiml_chan_retain(c);
            break;
        }
        case AIML_TD_HASHMAP: {
            void* h = nullptr; aiml::rt::mem_copy(&h, data, sizeof(h));
            aiml_hashmap_retain(h);
            break;
        }
        // AIML_TD_PTR_STRUCT (unique box) / AIML_TD_TENSOR (resource) are move-only (§7) → not shared.
        // AIML_TD_LIST/MAP/BUFFER are inline value containers (do not occur as a memV3 model FIELD — those
        // are *_PTR handles); a weak ref is not owned. Nothing to retain for these.
        default:
            break;
        }
    }
}
}  // namespace

// ── Public API ────────────────────────────────────────────────────────────────

// spec/61 §7: incref every heap-owning member of a just-bit-copied aggregate (share semantics).
extern "C" void aiml_ser_retain(void* obj, const AimlTypeNode* nodes, int32_t n_nodes) {
    if (obj == nullptr || nodes == nullptr || n_nodes <= 0) { return; }
    ret(0, nodes, n_nodes, static_cast<uint8_t*>(obj));
}

extern "C" int32_t aiml_ser_encoded_size(const void*         obj,
                                          const AimlTypeNode* nodes,
                                          int32_t             n_nodes) {
    if (obj == nullptr || nodes == nullptr || n_nodes <= 0) { return 0; }
    std::vector<uint8_t> tmp;
    tmp.reserve(256);
    enc(tmp, 0, nodes, n_nodes, static_cast<const uint8_t*>(obj));
    return static_cast<int32_t>(tmp.size());
}

// ── Debug dump ───────────────────────────────────────────────────────────────
// A 4th walker (alongside enc/dec/fre): print a live struct's field values.
// String fields are magic-checked before strlen so a corrupt/garbage pointer is
// reported as **INVALID** instead of crashing the dump.  For hunting WASM decode
// corruption.  Bound to `sys.dump(model)`.
#define AIML_DUMP_STR_MAGIC 0x5354524EU   // "STRN" — matches string_runtime.cpp
namespace {
static void dump_walk(const uint8_t* data, int32_t idx, const AimlTypeNode* ns, int32_t nn, int32_t depth) {
    if (data != nullptr && !(idx < 0) && !(idx >= nn) && !(depth > 10)) {
        const AimlTypeNode& n = ns[idx];
        std::array<char, 24> ind{}; int32_t ni = depth * 2; if (ni > 22) { ni = 22; } aiml::rt::mem_fill(ind.data(), ' ', ni); ind[ni] = 0;
        switch (n.kind) {
        case AIML_TD_I8:  { int8_t  v{}; aiml::rt::mem_copy(&v, data, 1); aiml::rt::err_print("%si8=%d\n",  ind.data(), static_cast<int>(v)); break; }
        case AIML_TD_I16: { int16_t v{}; aiml::rt::mem_copy(&v, data, 2); aiml::rt::err_print("%si16=%d\n", ind.data(), static_cast<int>(v)); break; }
        case AIML_TD_I32: { int32_t v{}; aiml::rt::mem_copy(&v, data, 4); aiml::rt::err_print("%si32=%d\n", ind.data(), v); break; }
        case AIML_TD_I64: { int64_t v{}; aiml::rt::mem_copy(&v, data, 8); aiml::rt::err_print("%si64=%lld\n", ind.data(), static_cast<long long>(v)); break; }
        case AIML_TD_STRING: {
            char* str = nullptr; aiml::rt::mem_copy(&str, data, sizeof(char*));
            if (str == nullptr) { aiml::rt::err_print("%sstr=NULL\n", ind.data()); break; }
            uint32_t magic = 0; aiml::rt::mem_copy(&magic, &str[-8], 4);  // AimlStrHeader {u32 magic; u32 refcount}
            if (magic != AIML_DUMP_STR_MAGIC) {
                aiml::rt::err_print("%sstr=**INVALID** ptr=%p magic=0x%08x (not an aiml string → corrupt)\n",
                        ind.data(), static_cast<const void*>(str), magic);
            }
            else {
                const size_t l = aiml::rt::str_length(str);
                aiml::rt::err_print("%sstr len=%zu \"%.48s\"%s\n", ind.data(), l, str, l > 48 ? "..." : "");
            }
            break;
        }
        case AIML_TD_STRUCT: {
            const int32_t nf = n.param1;
            const int32_t fi = n.param2;
            aiml::rt::err_print("%sstruct nf=%d off=%d sz=%d {\n", ind.data(), nf, n.offset, n.elem_size);
            for (int32_t i = 0; i < nf; i++) {
                const AimlTypeNode& f = ns[fi + i];
                aiml::rt::err_print("%s  [%d] off=%d kind=%d: ", ind.data(), i, f.offset, f.kind);
                dump_walk(&data[f.offset], fi + i, ns, nn, depth + 1);
            }
            aiml::rt::err_print("%s}\n", ind.data());
            break;
        }
        case AIML_TD_LIST: {
            const SerList* const list = reinterpret_cast<const SerList*>(data);
            const int32_t esz = n.elem_size;
            aiml::rt::err_print("%slist count=%d esz=%d [\n", ind.data(), list->size, esz);
            const int32_t lim = (list->size < 16) ? list->size : 16;
            for (int32_t i = 0; i < lim; i++) {
                aiml::rt::err_print("%s  <%d> ", ind.data(), i);
                dump_walk(&static_cast<const uint8_t*>(list->data)[static_cast<size_t>(i) * esz], n.param1, ns, nn, depth + 1);
            }
            if (list->size > lim) { aiml::rt::err_print("%s  ...(%d more)\n", ind.data(), list->size - lim); }
            aiml::rt::err_print("%s]\n", ind.data());
            break;
        }
        case AIML_TD_MAP:    { const SerMap*    const m = reinterpret_cast<const SerMap*>(data);    aiml::rt::err_print("%smap count=%d\n", ind.data(), m->size); break; }
        case AIML_TD_BUFFER: { const SerBuffer* const b = reinterpret_cast<const SerBuffer*>(data); aiml::rt::err_print("%sbuffer size=%d\n", ind.data(), b->size); break; }
        case AIML_TD_RAWBYTES: aiml::rt::err_print("%sraw %d bytes\n", ind.data(), n.param1); break;
        case AIML_TD_PTR_STRUCT:
        case AIML_TD_MODEL: {
            const void* obj = nullptr; aiml::rt::mem_copy(&obj, data, sizeof(void*));
            if (obj == nullptr) { aiml::rt::err_print("%sptr=NULL\n", ind.data()); break; }
            aiml::rt::err_print("%s%s-> ", ind.data(), n.kind == AIML_TD_MODEL ? "model" : "ptr");
            dump_walk(static_cast<const uint8_t*>(obj), n.param1, ns, nn, depth + 1);
            break;
        }
        default: aiml::rt::err_print("%skind=%d (unhandled)\n", ind.data(), n.kind); break;
        }
    }
}
}  // namespace

extern "C" void aiml_ser_dump(const void* obj, const AimlTypeNode* nodes, int32_t n_nodes) {
    if (obj == nullptr || nodes == nullptr || n_nodes <= 0) { aiml::rt::err_print("[dump] (null obj/nodes)\n"); return; }
    aiml::rt::err_print("[dump] ===== BEGIN (n_nodes=%d) =====\n", n_nodes);
    dump_walk(static_cast<const uint8_t*>(obj), 0, nodes, n_nodes, 0);
    aiml::rt::err_print("[dump] ===== END =====\n");
}

extern "C" char* aiml_ser_encode(const void*         obj,
                                  const AimlTypeNode* nodes,
                                  int32_t             n_nodes) {
    if (obj == nullptr || nodes == nullptr || n_nodes <= 0) {
        char* const b = static_cast<char*>(aiml::rt::mem_alloc_zeroed(4, 1));  // [i32 0] = empty blob
        return b;
    }
    std::vector<uint8_t> payload;
    payload.reserve(256);
    enc(payload, 0, nodes, n_nodes, static_cast<const uint8_t*>(obj));
    const int32_t data_len = static_cast<int32_t>(payload.size());
    if (g_ser_rpc || (g_ser_guard && g_ser_noguard == 0)) {
        // Guarded (KV) blob: prepend [MAGIC(4)][schema_fp(4)] to the payload.  The
        // outer [len(4)][payload] envelope is unchanged (len includes the 8-byte
        // header) → storage/WAL layer unaffected; only guarded decode inspects it.
        const int32_t total = data_len + 8;
        uint32_t fp = g_ser_rpc ? aiml_ser_rpc_fp(nodes, n_nodes) : aiml_ser_schema_fp(nodes, n_nodes);
        char* const blob = static_cast<char*>(aiml_xmalloc(static_cast<size_t>(total) + 4));
        const uint32_t utotal = static_cast<uint32_t>(total);
        blob[0] = static_cast<char>(( utotal        & 0xFFU));
        blob[1] = static_cast<char>(((utotal >>  8) & 0xFFU));
        blob[2] = static_cast<char>(((utotal >> 16) & 0xFFU));
        blob[3] = static_cast<char>(((utotal >> 24) & 0xFFU));
        aiml::rt::mem_copy(&blob[4], g_ser_rpc ? &AIML_RPC_MAGIC : &AIML_SER_MAGIC, 4);   // [MAGIC]
        aiml::rt::mem_copy(&blob[8], &fp,             4);   // [schema_fp]
        if (data_len > 0) { aiml::rt::mem_copy(&blob[12], payload.data(), static_cast<size_t>(data_len)); }
        return blob;
    }
    // Un-guarded (WS/other): original [len(4)][payload].
    char* const blob = static_cast<char*>(aiml_xmalloc(static_cast<size_t>(data_len) + 4));
    const uint32_t ulen = static_cast<uint32_t>(data_len);
    blob[0] = static_cast<char>(( ulen        & 0xFFU));
    blob[1] = static_cast<char>(((ulen >>  8) & 0xFFU));
    blob[2] = static_cast<char>(((ulen >> 16) & 0xFFU));
    blob[3] = static_cast<char>(((ulen >> 24) & 0xFFU));
    if (data_len > 0) { aiml::rt::mem_copy(&blob[4], payload.data(), static_cast<size_t>(data_len)); }
    return blob;
}

extern "C" void aiml_ser_deep_copy(void*               dst,
                                    const void*         src,
                                    const AimlTypeNode* nodes,
                                    int32_t             n_nodes) {
    if (dst == nullptr || src == nullptr || nodes == nullptr || n_nodes <= 0) { return; }
    // Encode src → blob → decode into dst. The decode allocates fresh heap
    // for every string/list/map/buffer field, so dst becomes fully
    // independent of src's heap allocations.
    //
    // Precondition: dst must be zero-initialised (all heap pointer fields
    // NULL) — see header comment.
    char* const blob = aiml_ser_encode(src, nodes, n_nodes);
    if (blob == nullptr) { return; }
    if (aiml_ser_decode(blob, dst, nodes, n_nodes) != 0) {   // a blob encoded just now must decode
        aiml::rt::err_print("[ser] deep_copy: decoding the copy failed\n");
    }
    aiml::rt::mem_release(blob);
}

// spec/61 §4.4.5: deep-copy src into an ALREADY-INITIALISED dst (a model FIELD or a reassigned local
// that already holds heap). Unlike aiml_ser_deep_copy (whose precondition is a zero-init dst), this
// RELEASES dst's previous heap first so the overwrite does not orphan it. Order matters: encode src
// into the blob BEFORE freeing dst, so a self-copy (src == dst, or src aliasing dst's heap) is safe —
// the source bytes are captured before dst is torn down. Fixes the match-view per-poll leak
// (`set out.match = view_buf`: MatchResp.match's default-init container handles were leaked every poll)
// and any reassigned value-model field/local. A zero-init dst frees to a no-op (all-null slots).
extern "C" void aiml_ser_deep_copy_replace(void*               dst,
                                           const void*         src,
                                           const AimlTypeNode* nodes,
                                           int32_t             n_nodes) {
    if (dst == nullptr || src == nullptr || nodes == nullptr || n_nodes <= 0) { return; }
    char* const blob = aiml_ser_encode(src, nodes, n_nodes);
    if (blob == nullptr) { return; }
    aiml_ser_free_decoded(dst, nodes, n_nodes);   // release dst's PREVIOUS heap (null-safe on zero-init)
    // Decode the captured src into the now-cleared dst; a blob encoded just now must decode.
    if (aiml_ser_decode(blob, dst, nodes, n_nodes) != 0) {
        aiml::rt::err_print("[ser] deep_copy_replace: decoding the copy failed\n");
    }
    aiml::rt::mem_release(blob);
}

// ── spec/61 §5.1 / round4 §2 memoized deep-clone ──────────────────────────────
// `ownedMemo` maps a source OWNED object → its clone, so a shared sub-object reached by several
// owning edges is cloned once (DAG preserved) and a cycle terminates (the back-edge finds the
// in-progress clone). `relocated` additionally maps EVERY cloned referent address (owned objects
// AND cloned tensors) → its clone, so a weak `ref<T>` that targets an INTERNAL object can be
// redirected to that object's clone in a second phase. `weakFixups` records each weak slot to
// redirect; `finishWeakCloneRefs` runs once after the whole walk (the target may be cloned AFTER
// the weak slot is visited — a one-pass memo lookup is insufficient, round4 §2).
namespace {
struct WeakCloneFixup { uint8_t* destinationSlot; const void* originalTarget; };
struct CloneContext {
    std::unordered_map<const void*, void*> ownedMemo;   // owned src → clone (DAG/cycle memo)
    std::unordered_map<const void*, void*> relocated;   // any cloned referent src → clone (weak redirect)
    std::vector<WeakCloneFixup>            weakFixups;
};
static thread_local CloneContext* g_clone_ctx = nullptr;

static void finishWeakCloneRefs(CloneContext& context) {
    for (const auto& fixup : context.weakFixups) {
        const auto found = context.relocated.find(fixup.originalTarget);
        // Internal target → redirect to its clone; external target → keep the original pointer.
        const void* target = (found != context.relocated.end()) ? found->second : fixup.originalTarget;
        // A weak ref never increfs and is not freed through — just store the (possibly redirected) ptr.
        aiml::rt::mem_copy(fixup.destinationSlot, &target, sizeof(target));
    }
}

static void clw(int32_t idx, const AimlTypeNode* ns, int32_t nn,
                const uint8_t* src, uint8_t* dst) {
    if (idx < 0 || idx >= nn) { return; }
    const AimlTypeNode& n = ns[idx];

    switch (static_cast<AimlTDKind>(n.kind)) {

    case AIML_TD_I8:  *dst = *src; break;
    case AIML_TD_I16: aiml::rt::mem_copy(dst, src, 2); break;
    case AIML_TD_I32: aiml::rt::mem_copy(dst, src, 4); break;
    case AIML_TD_I64: aiml::rt::mem_copy(dst, src, 8); break;

    case AIML_TD_STRING: {
        // Immutable RC handle (§4): share by incref, store the same pointer.
        char* s = nullptr;
        aiml::rt::mem_copy(&s, src, sizeof(char*));
        if (s != nullptr) { aiml_str_incref(s); }
        aiml::rt::mem_copy(dst, &s, sizeof(char*));
        break;
    }

    case AIML_TD_STRUCT: {
        const int32_t nf = n.param1;
        const int32_t fi = n.param2;
        for (int32_t i = 0; i < nf; i++) {
            const AimlTypeNode& f = ns[fi + i];
            clw(fi + i, ns, nn, &src[f.offset], &dst[f.offset]);
        }
        break;
    }

    case AIML_TD_LIST: {
        const SerList* const s = reinterpret_cast<const SerList*>(src);
        SerList* const d = reinterpret_cast<SerList*>(dst);
        const int32_t esz = n.elem_size;
        const int32_t count = (s->size > 0) ? s->size : 0;
        d->size     = count;
        d->capacity = count > 0 ? count : 4;
        const size_t alloc = static_cast<size_t>(d->capacity) * static_cast<size_t>(esz);
        d->data = aiml::rt::mem_alloc(alloc > 0 ? alloc : 1);
        aiml::rt::mem_fill(d->data, 0, alloc > 0 ? alloc : 1);
        if (count > 0 && s->data != nullptr) {
            const uint8_t* const sb = static_cast<const uint8_t*>(s->data);
            uint8_t* const db = static_cast<uint8_t*>(d->data);
            for (int32_t i = 0; i < count; i++) {
                clw(n.param1, ns, nn, &sb[i * esz], &db[i * esz]);
            }
        }
        break;
    }

    case AIML_TD_MAP: {
        const SerMap* const s = reinterpret_cast<const SerMap*>(src);
        SerMap* const d = reinterpret_cast<SerMap*>(dst);
        const int32_t count = (s->size > 0) ? s->size : 0;
        const int32_t cap = count > 0 ? count : 4;
        const int32_t ksz = key_stride(n.param1, ns, nn);
        const int32_t vsz = n.elem_size;
        d->size     = count;
        d->capacity = cap;
        d->occupied = static_cast<int8_t*>(aiml::rt::mem_alloc_zeroed(static_cast<size_t>(cap), 1));
        d->keys     = aiml::rt::mem_alloc_zeroed(static_cast<size_t>(cap), static_cast<size_t>(ksz) > 0 ? static_cast<size_t>(ksz) : 1);
        d->values   = aiml::rt::mem_alloc_zeroed(static_cast<size_t>(cap), static_cast<size_t>(vsz) > 0 ? static_cast<size_t>(vsz) : 1);
        if (count > 0 && s->keys != nullptr && s->values != nullptr) {
            for (int32_t i = 0; i < count; i++) {
                d->occupied[i] = 1;
                clw(n.param1, ns, nn, &static_cast<const uint8_t*>(s->keys)[i * ksz], &static_cast<uint8_t*>(d->keys)[i * ksz]);
                clw(n.param2, ns, nn, &static_cast<const uint8_t*>(s->values)[i * vsz], &static_cast<uint8_t*>(d->values)[i * vsz]);
            }
        }
        break;
    }

    case AIML_TD_BUFFER: {
        const SerBuffer* const s = reinterpret_cast<const SerBuffer*>(src);
        SerBuffer* const d = reinterpret_cast<SerBuffer*>(dst);
        const int32_t esz = n.elem_size > 0 ? n.elem_size : 1;
        const int32_t sz = (s->size > 0) ? s->size : 0;
        d->size     = sz;
        d->capacity = sz > 0 ? sz : 4;
        d->read_idx = s->read_idx;
        d->write_idx = s->write_idx;
        const size_t alloc = static_cast<size_t>(d->capacity) * static_cast<size_t>(esz);
        d->data = aiml::rt::mem_alloc_zeroed(1, alloc > 0 ? alloc : 1);
        if (sz > 0 && s->data != nullptr) { aiml::rt::mem_copy(d->data, s->data, static_cast<size_t>(sz) * static_cast<size_t>(esz)); }
        break;
    }

    case AIML_TD_RAWBYTES:
        aiml::rt::mem_copy(dst, src, static_cast<size_t>(n.param1));
        break;

    case AIML_TD_PTR_STRUCT: {
        // Unique owner (ptr<T>): clone independently. No owning-memo (a unique owner is not shared),
        // but record the address in `relocated` so an internal weak ref to it can be redirected.
        const void* obj = nullptr;
        aiml::rt::mem_copy(&obj, src, sizeof(void*));
        void* nobj = nullptr;
        if (obj != nullptr) {
            const size_t inner_sz = static_cast<size_t>((n.elem_size > 0 ? n.elem_size : static_cast<int32_t>(sizeof(void*))));
            nobj = aiml::rt::mem_alloc_zeroed(1, inner_sz);
            if (nobj != nullptr) {
                if (g_clone_ctx != nullptr) { g_clone_ctx->relocated.emplace(obj, nobj); }  // before recursion (weak redirect)
                clw(n.param1, ns, nn, static_cast<const uint8_t*>(obj), static_cast<uint8_t*>(nobj));
            }
        }
        aiml::rt::mem_copy(dst, &nobj, sizeof(void*));
        break;
    }

    case AIML_TD_MODEL: {
        // shared<T>/refcount reference: MEMOIZE by source pointer so the DAG is
        // preserved and cycles terminate.
        const void* obj = nullptr;
        aiml::rt::mem_copy(&obj, src, sizeof(void*));
        void* nobj = nullptr;
        if (obj != nullptr) {
            auto it = g_clone_ctx->ownedMemo.find(obj);
            if (it != g_clone_ctx->ownedMemo.end()) {
                // Already cloned via another owning edge — reuse and incref.
                nobj = it->second;
                aiml_model_incref(nobj);
            } else {
                const size_t inner_sz = static_cast<size_t>((n.elem_size > 0 ? n.elem_size : static_cast<int32_t>(sizeof(void*))));
                nobj = aiml_model_alloc(inner_sz);   // refcount 1
                if (nobj != nullptr) {
                    g_clone_ctx->ownedMemo[obj] = nobj;   // record BEFORE recursing (cycle-safe)
                    g_clone_ctx->relocated.emplace(obj, nobj);   // weak-redirect target
                    clw(n.param1, ns, nn, static_cast<const uint8_t*>(obj), static_cast<uint8_t*>(nobj));
                }
            }
        }
        aiml::rt::mem_copy(dst, &nobj, sizeof(void*));
        break;
    }

    case AIML_TD_LIST_PTR:
    case AIML_TD_MAP_PTR:
    case AIML_TD_BUFFER_PTR: {
        // spec/61 §5.1 (F2): a container handle is MEMOIZED by source pointer — two owning edges to
        // the same container clone ONE shared container (DAG preserved). On a memo hit, reuse the
        // cloned handle and incref its CONTAINER refcount (not the model rc — different runtime
        // contract). New handle → record in the memo BEFORE recursing (cycle-safe).
        const void* obj = nullptr;
        aiml::rt::mem_copy(&obj, src, sizeof(void*));
        void* nobj = nullptr;
        if (obj != nullptr) {
            auto it = g_clone_ctx->ownedMemo.find(obj);
            if (it != g_clone_ctx->ownedMemo.end()) {
                nobj = it->second;
                if (n.kind == AIML_TD_MAP_PTR)         { aiml_map_handle_incref(nobj); }
                else if (n.kind == AIML_TD_BUFFER_PTR)  { aiml_buffer_handle_incref(nobj); }
                else                                    { aiml_list_handle_incref(nobj); }
            } else {
                nobj = (n.kind == AIML_TD_MAP_PTR) ? aiml_map_handle_new()
                    : (n.kind == AIML_TD_BUFFER_PTR) ? aiml_buffer_handle_new()
                    : aiml_list_handle_new();
                if (nobj != nullptr) {
                    g_clone_ctx->ownedMemo[obj] = nobj;   // record BEFORE recursing (DAG/cycle-safe)
                    g_clone_ctx->relocated.emplace(obj, nobj);   // weak-redirect target
                    clw(n.param1, ns, nn, static_cast<const uint8_t*>(obj), static_cast<uint8_t*>(nobj));
                }
            }
        }
        aiml::rt::mem_copy(dst, &nobj, sizeof(void*));
        break;
    }

    case AIML_TD_PTR_REF: {
        // spec/61 §5.1 (memV3): recursive ptr<T>/shared<T> — deep-clone via the type registry,
        // MEMOIZED by source pointer (DAG-preserving, cycle-terminating).
        const void* obj = nullptr; aiml::rt::mem_copy(&obj, src, sizeof(void*));
        void* nobj = nullptr;
        if (obj != nullptr) {
            auto it = g_clone_ctx->ownedMemo.find(obj);
            if (it != g_clone_ctx->ownedMemo.end()) {
                nobj = it->second;
                if (n.param2 != 0) { aiml_model_incref(nobj); }   // shared: extra owning edge
            } else {
                const AimlTypeReg* const r = aiml_ser_lookup_type(n.param1);
                if (r != nullptr) {
                    const size_t sz = static_cast<size_t>((n.elem_size > 0 ? n.elem_size : r->size));
                    nobj = (n.param2 != 0) ? aiml_model_alloc(sz) : aiml::rt::mem_alloc_zeroed(1, sz > 0 ? sz : 1);
                    if (nobj != nullptr) {
                        g_clone_ctx->ownedMemo[obj] = nobj;       // record BEFORE recursing (cycle-safe)
                        g_clone_ctx->relocated.emplace(obj, nobj); // weak-redirect target
                        clw(0, r->nodes, r->n, static_cast<const uint8_t*>(obj), static_cast<uint8_t*>(nobj));
                    }
                }
            }
        }
        aiml::rt::mem_copy(dst, &nobj, sizeof(void*));
        break;
    }

    // spec/78 §6: deep-clone a ptr<Union> box.  Allocate a fresh box + variant payload, recursively
    // clone the active variant's own heap (per its subtree), and set tag + payload.  The payload is
    // plain-allocated (matching construction / free), so the clone is released like the original.
    case AIML_TD_UNION: {
        const void* box = nullptr; aiml::rt::mem_copy(&box, src, sizeof(void*));
        void* nbox = nullptr;
        if (box != nullptr) {
            int32_t tag = 0; aiml::rt::mem_copy(&tag, box, sizeof(int32_t));
            const void* payload = nullptr;
            aiml::rt::mem_copy(&payload, &static_cast<const uint8_t*>(box)[sizeof(void*)], sizeof(void*));
            void* npayload = nullptr;
            const int32_t ncases = n.param1;
            const int32_t first  = n.param2;
            for (int32_t i = 0; i < ncases; i++) {
                const int32_t ci = first + i;
                if (ci < 0 || ci >= nn) { break; }
                const AimlTypeNode& c = ns[ci];
                if (c.kind == AIML_TD_UNION_CASE && c.param1 == tag) {
                    if (payload != nullptr) {
                        const int32_t vidx = c.param2;
                        const size_t vsz = (vidx >= 0 && vidx < nn && ns[vidx].elem_size > 0)
                                           ? static_cast<size_t>(ns[vidx].elem_size) : sizeof(void*);
                        npayload = aiml::rt::mem_alloc_zeroed(1, vsz);
                        if (npayload != nullptr) {
                            clw(vidx, ns, nn, static_cast<const uint8_t*>(payload), static_cast<uint8_t*>(npayload));
                        }
                    }
                    break;
                }
            }
            nbox = aiml::rt::mem_alloc_zeroed(1, 2 * sizeof(void*));
            if (nbox != nullptr) {
                aiml::rt::mem_copy(nbox, &tag, sizeof(int32_t));
                aiml::rt::mem_copy(&static_cast<uint8_t*>(nbox)[sizeof(void*)], &npayload, sizeof(void*));
            } else if (npayload != nullptr) {
                aiml::rt::mem_release(npayload);
            }
        }
        aiml::rt::mem_copy(dst, &nbox, sizeof(void*));
        break;
    }
    case AIML_TD_UNION_CASE: break;   // metadata only

    case AIML_TD_WEAK_REF: {
        // round4 §2: a `ref<T>` weak edge. Copy the pointer now; record a fixup so that if the target
        // is an INTERNAL object (cloned elsewhere in this walk) it is redirected to the clone in the
        // second phase. No incref (weak), never freed through.
        const void* target = nullptr;
        aiml::rt::mem_copy(&target, src, sizeof(target));
        aiml::rt::mem_copy(dst, &target, sizeof(target));
        if (target != nullptr && g_clone_ctx != nullptr) { g_clone_ctx->weakFixups.push_back({dst, target}); }
        break;
    }

    case AIML_TD_CHAN: {   // Class 5: a clone co-owns the channel
        void* c = nullptr; aiml::rt::mem_copy(&c, src, sizeof(c));
        aiml_chan_retain(c);
        aiml::rt::mem_copy(dst, &c, sizeof(c));
        break;
    }
    case AIML_TD_HASHMAP: {   // spec/69: a clone gets its own independent table
        void* h = nullptr; aiml::rt::mem_copy(&h, src, sizeof(h));
        void* cp = aiml_hashmap_clone(h);
        aiml::rt::mem_copy(dst, &cp, sizeof(cp));
        break;
    }
    case AIML_TD_GLTEX:      // Class 4, move-only: the clone has no texture
    case AIML_TD_GLCUBE:
    case AIML_TD_GLQUERY:
    case AIML_TD_GLBUFFER:
    case AIML_TD_GLVAO:
    case AIML_TD_PROCESS:
    case AIML_TD_ZIM:
    case AIML_TD_THREAD: {   // Class 4, move-only: the clone has no thread
        void* t = nullptr;
        aiml::rt::mem_copy(dst, &t, sizeof(t));
        break;
    }
    case AIML_TD_IFACE: {    // move-only owning interface box: the clone holds none
        void* t = nullptr;
        aiml::rt::mem_copy(dst, &t, sizeof(t));
        aiml::rt::mem_copy(&dst[sizeof(void*)], &t, sizeof(t));
        break;
    }
    case AIML_TD_TENSOR: {
        // round4 §3: an owned `tensor` handle — deep-clone via the tensor runtime (data/views/meta),
        // never a shared alias. Record the clone in `relocated` so an internal weak ref<tensor> can
        // point at the new handle.
        void* orig = nullptr; aiml::rt::mem_copy(&orig, src, sizeof(orig));
        void* cloned = orig != nullptr ? aiml_tensor_clone(orig) : nullptr;
        aiml::rt::mem_copy(dst, &cloned, sizeof(cloned));
        if (orig != nullptr && cloned != nullptr && g_clone_ctx != nullptr) { g_clone_ctx->relocated.emplace(orig, cloned); }
        break;
    }
    }
}
}  // namespace

extern "C" void aiml_clone_deep(void*               dst,
                                const void*         src,
                                const AimlTypeNode* nodes,
                                int32_t             n_nodes) {
    if (dst == nullptr || src == nullptr || nodes == nullptr || n_nodes <= 0) { return; }
    // round4 §2: RAII save/restore of the thread-local context so nested aiml_clone_deep calls (e.g.
    // a runtime path that clones while inside another clone) each get a fresh context and the outer
    // one is restored — the old bare set-to-nullptr broke reentrancy.
    CloneContext context;
    CloneContext* const prev = g_clone_ctx;
    g_clone_ctx = &context;
    clw(0, nodes, n_nodes, static_cast<const uint8_t*>(src), static_cast<uint8_t*>(dst));
    finishWeakCloneRefs(context);   // phase 2: redirect internal weak refs to their clones
    g_clone_ctx = prev;
}

// spec/44_5: 1 = payload is of this model type (or an untagged legacy blob), 0 = foreign type.
extern "C" int32_t aiml_ser_rpc_blob_matches(const char* blob, const AimlTypeNode* nodes, int32_t n_nodes) {
    if (blob == nullptr || nodes == nullptr || n_nodes <= 0) { return 0; }
    const uint8_t* const b = reinterpret_cast<const uint8_t*>(blob);
    const int32_t data_len = static_cast<int32_t>(static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8)
                               | (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24));
    if (data_len < 8) { return 1; }
    const uint32_t m = static_cast<uint32_t>(b[4]) | (static_cast<uint32_t>(b[5]) << 8) | (static_cast<uint32_t>(b[6]) << 16) | (static_cast<uint32_t>(b[7]) << 24);
    if (m != AIML_RPC_MAGIC) { return 1; }
    const uint32_t f = static_cast<uint32_t>(b[8]) | (static_cast<uint32_t>(b[9]) << 8) | (static_cast<uint32_t>(b[10]) << 16) | (static_cast<uint32_t>(b[11]) << 24);
    return f == aiml_ser_rpc_fp(nodes, n_nodes) ? 1 : 0;
}

// spec/44_5 (AP1): size-aware decode for UNTRUSTED blobs (network).  The 4-byte prefix must equal
// blob_size-4, every byte must be consumed, nesting/allocation are bounded.  An RPC-tagged blob must
// carry this model's structural fingerprint (-2 otherwise).  `out` must be zero-initialised.
extern "C" int32_t aiml_ser_decode_sized(const char* blob, size_t blob_size, void* out,
                                     const AimlTypeNode* nodes, int32_t n_nodes) {
    static const size_t kDecRpcBudget = static_cast<size_t>(64) << 20;   // total heap one RPC decode may allocate
    if (blob == nullptr || out == nullptr || nodes == nullptr || n_nodes <= 0 || blob_size < 4) { return -1; }
    const uint8_t* const b = reinterpret_cast<const uint8_t*>(blob);
    const uint32_t data_len = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) | (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
    if (data_len == 0 || data_len != blob_size - 4 || data_len > static_cast<uint32_t>(INT32_MAX)) { return -1; }
    size_t start = 4;
    size_t dlen = data_len;
    if (data_len >= 8) {
        const uint32_t m = static_cast<uint32_t>(b[4]) | (static_cast<uint32_t>(b[5]) << 8) | (static_cast<uint32_t>(b[6]) << 16) | (static_cast<uint32_t>(b[7]) << 24);
        if (m == AIML_RPC_MAGIC) {
            const uint32_t f = static_cast<uint32_t>(b[8]) | (static_cast<uint32_t>(b[9]) << 8) | (static_cast<uint32_t>(b[10]) << 16) | (static_cast<uint32_t>(b[11]) << 24);
            if (f != aiml_ser_rpc_fp(nodes, n_nodes)) { return -2; }
            start = 12; dlen = data_len - 8;
        }
    }
    g_dec_error = false;
    const size_t saved_budget = g_dec_budget;
    const int32_t saved_nest = g_dec_nest;
    g_dec_budget = kDecRpcBudget;
    g_dec_nest = 0;
    int32_t pos = 0;
    dec(&b[start], pos, static_cast<int>(dlen), 0, nodes, n_nodes, static_cast<uint8_t*>(out));
    g_dec_budget = saved_budget;
    g_dec_nest = saved_nest;
    if (g_dec_error || pos != static_cast<int>(dlen)) { return -1; }
    return 0;
}

// Transactional variant (AP1): decode into a zeroed temporary; on error free its partial heap and
// leave `out` untouched; on success release out's previous heap (release_old) and move the result
// in.  out_size = the target struct's size (compiler metadata).  release_old = 0 only for a target
// that holds no heap of its own (zeroed); initialised models always use 1.
extern "C" int32_t aiml_ser_decode_sized_tx(const char* blob, size_t blob_size, void* out, size_t out_size,
                                        const AimlTypeNode* nodes, int32_t n_nodes, int32_t release_old) {
    if (out == nullptr || out_size == 0) { return -1; }
    void* const tmp = aiml::rt::mem_alloc_zeroed(1, out_size);
    if (tmp == nullptr) { return -1; }
    const int32_t rc = aiml_ser_decode_sized(blob, blob_size, tmp, nodes, n_nodes);
    if (rc != 0) {
        aiml_ser_free_decoded(tmp, nodes, n_nodes);
        aiml::rt::mem_release(tmp);
        return rc;
    }
    if (release_old != 0) { aiml_ser_free_decoded(out, nodes, n_nodes); }
    aiml::rt::mem_copy(out, tmp, out_size);
    aiml::rt::mem_release(tmp);
    return 0;
}

extern "C" char* aiml_ser_encode_wire(const void* obj, const AimlTypeNode* nodes, int32_t n_nodes) {
    struct RestoreMode {
        RestoreMode() = default;
        RestoreMode(const RestoreMode&) = delete;
        RestoreMode& operator=(const RestoreMode&) = delete;
        RestoreMode(RestoreMode&&) = delete;
        RestoreMode& operator=(RestoreMode&&) = delete;
        int32_t previous = aiml_ser_set_rpc(1);
        ~RestoreMode() { static_cast<void>(aiml_ser_set_rpc(previous)); }
    } restore;
    return aiml_ser_encode(obj, nodes, n_nodes);
}

namespace {
static uint32_t wire_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
}  // namespace

extern "C" int32_t aiml_ser_decode_delta_tx(const char* blob, size_t len, void* out, size_t out_size,
                                        const AimlTypeNode* nodes, int32_t n_nodes) {
    if (blob == nullptr || out == nullptr || nodes == nullptr || n_nodes <= 0 || out_size == 0 || len < 12) { return -1; }
    const uint8_t* const b = reinterpret_cast<const uint8_t*>(blob);
    if (static_cast<size_t>(wire_u32(b)) != len - 4) { return -1; }
    // the general decoder accepts untagged legacy blobs — a DELTA must carry the envelope
    if (wire_u32(&b[4]) != AIML_RPC_MAGIC) { return -2; }
    if (wire_u32(&b[8]) != aiml_ser_rpc_fp(nodes, n_nodes)) { return -2; }
    return aiml_ser_decode_sized_tx(blob, len, out, out_size, nodes, n_nodes, 1);
}

extern "C" int32_t aiml_ser_wire_syncable(const AimlTypeNode* nodes, int32_t n_nodes) {
    if (nodes == nullptr || n_nodes <= 0) { return 0; }
    for (int32_t i = 0; i < n_nodes; i++) {
        if (nodes[i].kind >= AIML_TD_PTR_REF) { return 0; }
    }
    return 1;
}

// Size-aware type check (AP1): 1 = blob is a well-formed RPC blob of this type (or untagged legacy).
extern "C" int32_t aiml_ser_rpc_blob_matches_sized(const char* blob, size_t blob_size,
                                               const AimlTypeNode* nodes, int32_t n_nodes) {
    if (blob == nullptr || blob_size < 4) { return 0; }
    const uint8_t* const b = reinterpret_cast<const uint8_t*>(blob);
    const uint32_t data_len = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) | (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
    if (data_len != blob_size - 4) { return 0; }
    return aiml_ser_rpc_blob_matches(blob, nodes, n_nodes);
}

extern "C" int32_t aiml_ser_decode(const char*         blob,
                                void*               out,
                                const AimlTypeNode* nodes,
                                int32_t             n_nodes) {
    if (blob == nullptr || out == nullptr || nodes == nullptr || n_nodes <= 0) { return -1; }
    g_dec_error = false;
    // read 4-byte length prefix
    const uint8_t* const b = reinterpret_cast<const uint8_t*>(blob);
    const int32_t data_len = static_cast<int32_t>(static_cast<uint32_t>(b[0])
                               | (static_cast<uint32_t>(b[1]) <<  8)
                               | (static_cast<uint32_t>(b[2]) << 16)
                               | (static_cast<uint32_t>(b[3]) << 24));
    if (data_len <= 0) { return -1; }
    int32_t pos = 0;
    // spec/44_5: typed-RPC payload → structural type check; a foreign type leaves `out` untouched.
    if (data_len >= 8) {
        const uint32_t rmagic = static_cast<uint32_t>(b[4]) | (static_cast<uint32_t>(b[5]) << 8)
                        | (static_cast<uint32_t>(b[6]) << 16) | (static_cast<uint32_t>(b[7]) << 24);
        if (rmagic == AIML_RPC_MAGIC) {
            const uint32_t sfp = static_cast<uint32_t>(b[8]) | (static_cast<uint32_t>(b[9]) << 8)
                         | (static_cast<uint32_t>(b[10]) << 16) | (static_cast<uint32_t>(b[11]) << 24);
            if (sfp != aiml_ser_rpc_fp(nodes, n_nodes)) { return -2; }
            dec(&b[12], pos, data_len - 8, 0, nodes, n_nodes, static_cast<uint8_t*>(out));
            return g_dec_error ? -1 : 0;
        }
    }
    // Format guard: a GUARDED blob starts (after the len prefix) with
    // [MAGIC(4)][schema_fp(4)].  Verify the fingerprint so stale data written by
    // an incompatible struct layout is refused with a clear diagnostic instead of
    // being walked as garbage (→ SIGSEGV).  BACKWARD-COMPATIBLE: blobs written
    // before this feature don't start with MAGIC → decoded the legacy way, so
    // existing KV data keeps working with no migration.  New writes are guarded.
    if (g_ser_guard && g_ser_noguard == 0 && data_len >= 8) {
        const uint32_t magic = static_cast<uint32_t>(b[4]) | (static_cast<uint32_t>(b[5]) << 8)
                       | (static_cast<uint32_t>(b[6]) << 16) | (static_cast<uint32_t>(b[7]) << 24);
        if (magic == AIML_SER_MAGIC) {
            const uint32_t stored_fp = static_cast<uint32_t>(b[8])  | (static_cast<uint32_t>(b[9])  << 8)
                               | (static_cast<uint32_t>(b[10]) << 16) | (static_cast<uint32_t>(b[11]) << 24);
            const uint32_t exp_fp = aiml_ser_schema_fp(nodes, n_nodes);
            if (stored_fp != exp_fp) {
                aiml::rt::err_print("[ser-FATAL] SerializationFormatException: incompatible KV "
                        "blob (schema fp stored=0x%08x expected=0x%08x, n_nodes=%d) — data "
                        "was written by a different struct layout (stale after a model "
                        "change); wipe + reseed this KV.\n", stored_fp, exp_fp, n_nodes);
                g_dec_error = true;
                return -2;   // leave `out` zero-inited → null strings/empty lists (safe, no crash)
            }
            dec(&b[12], pos, data_len - 8, 0, nodes, n_nodes, static_cast<uint8_t*>(out));
            return g_dec_error ? -1 : 0;
        }
    }
    // Legacy / un-guarded blob (pre-feature): decode the original way.
    dec(&b[4], pos, data_len, 0, nodes, n_nodes, static_cast<uint8_t*>(out));
    return g_dec_error ? -1 : 0;
}

// spec/61 §5 (memV3): a container FIELD (list/map/buffer) is ALWAYS a live refcounted handle, never
// null — field access (.len/.at/push/…) unconditionally derefs it. After a caller zeroes a decoded
// struct (e.g. get_copy_at's decode-failure path memsets dst to 0), every *_PTR field is null and the
// next `.len` would deref null → SIGSEGV. This walker re-establishes the invariant: allocate an EMPTY
// handle for each null LIST_PTR/MAP_PTR/BUFFER_PTR field (recursing through inline STRUCTs). ptr<T>/
// model fields legitimately stay null (not "always live"), so they are left untouched.
namespace {
static void initEmptyContainers(int32_t idx, const AimlTypeNode* ns, int32_t nn, uint8_t* data) {
    if (!(idx < 0) && !(idx >= nn)) {
        const AimlTypeNode& n = ns[idx];
        switch (static_cast<AimlTDKind>(n.kind)) {
        case AIML_TD_STRUCT: {
            const int32_t nf = n.param1;
            const int32_t fi = n.param2;
            for (int32_t i = 0; i < nf; i++) {
                initEmptyContainers(fi + i, ns, nn, &data[ns[fi + i].offset]);
            }
            break;
        }
        case AIML_TD_LIST_PTR:
        case AIML_TD_MAP_PTR:
        case AIML_TD_BUFFER_PTR: {
            void* cur = nullptr;
            aiml::rt::mem_copy(&cur, data, sizeof(void*));
            if (cur == nullptr) {
                void* h = (n.kind == AIML_TD_MAP_PTR) ? aiml_map_handle_new()
                    : (n.kind == AIML_TD_BUFFER_PTR) ? aiml_buffer_handle_new()
                    : aiml_list_handle_new();
                aiml::rt::mem_copy(data, &h, sizeof(void*));
            }
            break;
        }
        default: break;   // ptr/model/scalar fields: null is a valid state, nothing to init
        }
    }
}
}  // namespace

extern "C" void aiml_ser_init_empty_containers(void*               obj,
                                               const AimlTypeNode* nodes,
                                               int32_t             n_nodes) {
    if (obj == nullptr || nodes == nullptr || n_nodes <= 0) { return; }
    initEmptyContainers(0, nodes, n_nodes, static_cast<uint8_t*>(obj));
}

extern "C" void aiml_ser_free_decoded(void*               obj,
                                       const AimlTypeNode* nodes,
                                       int32_t             n_nodes) {
    if (obj == nullptr || nodes == nullptr || n_nodes <= 0) { return; }
    // spec/61 §5.1: establish the cycle guard at the OUTERMOST free entry (this call, or the
    // aiml_model_decref that funnels here), so a recursive-ptr back-ref that points at the root box —
    // or any box freed earlier in this tree — is not followed twice. Nested calls (list elements,
    // model fields) reuse the same set; the root box is registered so a back-ref to it is a no-op.
    if (g_fre_seen != nullptr) {
        fre(0, nodes, n_nodes, static_cast<uint8_t*>(obj));
        return;
    }
    std::unordered_set<const void*> seen;
    seen.insert(obj);
    g_fre_seen = &seen;
    fre(0, nodes, n_nodes, static_cast<uint8_t*>(obj));
    g_fre_seen = nullptr;
}
