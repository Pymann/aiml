#include <array>
#include "unaligned_load.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "float_types.h"
#include "db_runtime.h"
#include "ser_layout.h"  // records of older versions of the value type (spec/31 §7)
#include "db_web.h"      // browser backing of a persistent Kv (spec/31 §6.11)
#include "string_runtime.h"
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <list>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <shared_mutex>
// Persistence (WAL + mmap)
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

// spec/61 §4: aiml-managed string dup (allocates an AimlStrHeader + rc so the string can be
// decref'd). A list<string> element MUST be aiml-managed — libc strdup has no rc header, so the
// list's teardown (aiml_str_decref) would read garbage 4 bytes before the pointer (invalid access).

// ─────────────────────────────────────────────────────────────────────────────
// .db file header (32 bytes, packed)
// ─────────────────────────────────────────────────────────────────────────────
namespace {
struct AimlDbHeader {
    std::array<char, 4> magic;    // "AIML"
    uint32_t version;     // 1
    int64_t  elem_size;
    int32_t  total;       // slots ever allocated (monotonically grows)
    int32_t  count;       // active slots
    int32_t  capacity;    // pre-allocated slots
    std::array<char, 4> pad;
};
}  // namespace
static_assert(sizeof(AimlDbHeader) == 32, "AimlDbHeader must be 32 bytes");

namespace {
static const uint8_t WAL_INSERT = 1;
static const uint8_t WAL_DELETE = 2;
}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// .kvwal file header (32 bytes, packed)
// ─────────────────────────────────────────────────────────────────────────────
// All Kv WAL files start with this header. Older format files (pre-mmap
// refactor) had no header → invalid magic → fatal error on open.
struct AimlKvWalHeader {
    std::array<char, 8> magic;       // "AIMLKVWL"
    uint32_t version;        // KV_WAL_VERSION
    uint32_t flags;          // bit 0: typed (ser_nodes != nullptr at create)
    int64_t  val_size;       // 0 for string/typed, > 0 for fixed-size
    uint64_t wal_used;       // last-known end-of-data offset (best-effort)
};
static_assert(sizeof(AimlKvWalHeader) == 32, "AimlKvWalHeader must be 32 bytes");

// ── Index dump (spec/31 §6.2.1) ─────────────────────────────────────────────
// Otherwise the index only lives in the process and is built from the WAL on every
// open.  Measured on the cai knowledge graph (18.17 million keys): 19.5 GB
// RSS and ~5 min per process start, with 713 MB of key bytes -- 434 bytes per
// key, almost all of it unordered_map overhead.  The dump puts the same
// information sorted onto the disk and is USED from there, not loaded.
namespace {
struct AimlKvIdxHeader {
    std::array<char, 8> magic;      // "AIMLKVIX"
    uint32_t version;
    uint32_t wal_version;   // version of the associated WAL
    int64_t  val_size;      // val_size of the associated WAL
    uint64_t wal_used;      // high-water mark: state of the WAL when written
    uint64_t wal_dev;       // st_dev of the WAL when written
    uint64_t wal_ino;       // st_ino of the WAL when written
    uint64_t wal_fp;        // Fingerabdruck des beschriebenen Bereichs
    uint64_t count;         // number of entries
};
}  // namespace
static_assert(sizeof(AimlKvIdxHeader) == 64, "AimlKvIdxHeader must be 64 bytes");

// 24 bytes, naturally aligned -- no pack(1), so that no unaligned
// 64-bit access arises.  Entries are sorted by key bytes,
// which is why the lookup is a binary search in the mmap without any build-up.
namespace {
struct AimlKvIdxEntry {
    uint64_t val_off;       // offset of the value in the WAL
    uint32_t key_off;       // Offset im Schluesselblock
    uint32_t val_len;
    uint32_t key_len;
    uint32_t pad;
};
}  // namespace
static_assert(sizeof(AimlKvIdxEntry) == 24, "AimlKvIdxEntry must be 24 bytes");

namespace {
static const std::array<char, 8> KV_IDX_MAGIC = {'A','I','M','L','K','V','I','X'};
static const uint32_t KV_IDX_VERSION  = 1;
// Tombstone in the overflow index: hides a dump entry.  Without it a
// deleted key would come back from the dump after a restart.
static const uint64_t KV_IDX_TOMB     = UINT64_MAX;

static const std::array<char, 8> KV_WAL_MAGIC = {'A','I','M','L','K','V','W','L'};
// Version 2 (step 4): strings in the WAL now have a null terminator
// (val_bytes = strlen+1). Makes zero-copy reads possible.
static const uint32_t KV_WAL_VERSION  = 2;
static const uint32_t KV_WAL_FLAG_TYPED = 1U << 0;
}  // namespace

// Initial sparse reserve for every Kv WAL file. The kernel only allocates
// pages that are actually written, but the `apparent size` of the file
// (what `ls -la`, file watchers, indexers and non-sparse-aware tools see)
// = the reserve chosen here.
//
// 16 MB is small enough that a test `/tmp` does not topple an IDE file watcher
// (~22 tests × 16 MB = 352 MB apparent), and large enough that small
// stores get by without mremap growth. On append overflow
// `kv_mmap_grow` doubles the reserve via `ftruncate` + `mremap(MREMAP_MAYMOVE)`.
namespace {
static constexpr size_t KV_MMAP_RESERVE_INITIAL = static_cast<size_t>(16) * 1024 * 1024;

// ─────────────────────────────────────────────────────────────────────────────
// Internal C++ structs
// ─────────────────────────────────────────────────────────────────────────────

struct AimlStore {
    std::mutex  mtx;             // per-store lock for concurrent insert/get/update/delete
    std::string type_name;
    int64_t     elem_size = 0;
    int32_t     total     = 0;   // used slots
    int32_t     count     = 0;   // active slots
    const AimlTypeNode* ser_nodes = nullptr;
    int32_t             ser_n     = 0;
    bool                typed_persistent = false;

    // ── In-Memory mode (default) ──────────────────────────────────────────────
    std::vector<uint8_t> mem_data;
    std::vector<uint8_t> mem_active;
    std::vector<std::vector<uint8_t>> decoded_slots;

    // ── Persistent mode (WAL + mmap) ─────────────────────────────────────────
    bool     persistent = false;
    int32_t      db_fd  = -1;
    int32_t      wal_fd = -1;
    void*    mmap_ptr  = nullptr;
    size_t   mmap_size = 0;
    uint8_t* data_ptr   = nullptr;   // mmap_ptr + sizeof(AimlDbHeader)
    uint8_t* active_ptr = nullptr;   // data_ptr + capacity * elem_size
    int32_t  capacity   = 0;

    // ── String-key index: field_offset → (string_value → slot_id) ────────────
    // Populated lazily on first get_by_key call for a given offset.
    std::unordered_map<int32_t, std::unordered_map<std::string, int32_t>> key_index;

    // ── Column Layout mode ────────────────────────────────────────────────────
    bool     column_layout = false;
    int32_t  n_fields = 0;
    std::vector<int32_t>           col_field_sizes;
    std::vector<int32_t>           col_field_offsets;
    std::vector<std::vector<uint8_t>> col_data;   // per-field flat arrays
    std::vector<uint8_t>           col_active;
    std::vector<uint8_t>           view_buf;      // scratch for assembled get
};

// Position+length in the mmap'd WAL — point-into-mmap instead of copy.
struct AimlKvValueLoc {
    uint64_t offset;   // byte offset in the mmap (points directly at the val bytes)
    uint32_t length;   // val_bytes
};
}  // namespace

// A layout under which records of a Kv were written (spec/31 §7).
struct AimlKvOlderLayout {
    aiml::layout::Layout layout;
    bool                 checked = false;
    bool                 usable  = false;
};

struct AimlKv {
    std::mutex  mtx;  // per-KV lock for thread-safe access
    int64_t val_size;
    bool    blob_only = false;  // true when only kv_set_blob was used (no strdup entries)
    // ── Index (step 3): source of truth for PERSISTENT KVs ────────────────────
    // key → {offset, length} in the mmap. Reads return pointers into the mmap.
    std::unordered_map<std::string, AimlKvValueLoc> index;
    // ── Storage for NON-PERSISTENT KVs (legacy heap map) ────────────────────
    // To be migrated to an anonymous mmap buffer in a later phase.
    std::unordered_map<std::string, std::vector<uint8_t>> map;
    // Typed Kv: descriptor for recursive serialization of heap fields
    const AimlTypeNode* ser_nodes = nullptr;
    int32_t             ser_n     = 0;
    // Decoded cache: key → decoded struct (live heap pointers, freed on eviction).
    // Bounded LRU (step 7): `decoded_lru` carries keys in MRU order
    // (front = MRU, back = oldest). `decoded_lru_pos` maps key → list iterator
    // for O(1) splice. Eviction on cache insert when size > MAX_DECODED_LRU.
    std::unordered_map<std::string, std::vector<uint8_t>> decoded_cache;
    std::list<std::string>                                decoded_lru;
    std::unordered_map<std::string, std::list<std::string>::iterator> decoded_lru_pos;
    // Persistence (WAL)
    bool        persistent = false;
    int32_t         wal_fd     = -1;
    std::string wal_path;
    // ── mmap backing (step 2) ───────────────────────────────────────────────
    void*       wal_mmap      = nullptr;   // base pointer (initial KV_MMAP_RESERVE_INITIAL)
    size_t      wal_mmap_size = 0;         // grow via kv_mmap_grow
    uint64_t    wal_used      = 0;         // naechster freier Offset im WAL
    // ── Insight for the operations view (cosmos doc/spec/99 F99-5) ───────────
    // Name and a WRITE COUNTER.  Deliberately a counter and not a timestamp:
    // a timestamp costs a clock access on the hot path for every write,
    // while the view compares two snapshots anyway — the
    // difference says "it is moving", the snapshot time says "how old".
    std::string store_name;
    uint64_t    writes = 0;
    // ── Schema evolution (spec/31 §7) ────────────────────────────────────────
    aiml::layout::Layout              layout;    // of the value type; no nodes = unknown
    std::vector<AimlKvOlderLayout>    older;     // the others this store has records of
    // ── Compaction on grow (spec/31 §6.3.1) ─────────────────────────────────
    // true while kv_checkpoint_locked rewrites the WAL: the rewrite appends
    // through the same kv_wal_write_* helpers and must not trigger itself.
    bool        compacting  = false;
    uint64_t    compactions = 0;   // automatic compactions since open (insight only)
    // ── Index-Dump (spec/31 §6.2.1) ────────────────────────────────────────
    bool        index_dump = false;      // option at open
    std::string idx_path;                // <name>.kvidx
    void*       idx_mmap      = nullptr; // mapped read-only
    size_t      idx_mmap_size = 0;
    const AimlKvIdxEntry* idx_entries = nullptr;
    const char*           idx_keys    = nullptr;
    uint64_t              idx_count   = 0;
};

namespace {
struct AimlVecStore {
    int32_t dims;
    std::vector<std::string> ids;
    std::unordered_map<std::string, size_t> id_slots; // mutex-protected ID -> dense slot
    std::vector<float>       embeddings;  // flat: ids.size() * dims floats (cache-friendly)
    std::vector<float>       norms;       // precomputed L2 norm per embedding
    // Persist fields
    bool        persistent = false;
    int32_t         wal_fd     = -1;
    std::string wal_path;
    std::shared_mutex mtx;
};
}  // namespace

struct AimlVecResult {
    const char* id;
    float32_t       score;
#if UINTPTR_MAX > 0xFFFFFFFFU
    std::array<char, 4> _pad;
#endif
};
// The compiler reads this as {ptr, f32}: 16 bytes with 64-bit pointers, 8 on wasm32.
static_assert(sizeof(AimlVecResult) == 2 * sizeof(void*), "AimlVecResult must be two pointers wide");
static_assert(offsetof(AimlVecResult, id)    == 0, "id at offset 0");
static_assert(offsetof(AimlVecResult, score) == sizeof(void*), "score behind the id");

namespace {
struct AimlListRaw {
    int32_t size;
    int32_t capacity;
    void**  data;
};

struct AimlTimeSeries {
    std::mutex           mtx;  // per-handle lock for thread-safe access
    int64_t              elem_size = 0;
    std::vector<uint8_t> data;        // elem_size * count bytes (flat)
    std::vector<int64_t> timestamps;  // parallel to data
    int32_t              count = 0;
    // Persistence (binary log)
    bool        persistent = false;
    int32_t         log_fd     = -1;
    std::string log_path;
};
}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Persistence helpers
// ─────────────────────────────────────────────────────────────────────────────

// Extends the mmap'd .db file to new_capacity slots.
// Saves/restores the active bitmap at its new offset.
namespace {
static bool store_mmap_extend(AimlStore* s, int32_t new_capacity) {
    if (new_capacity <= s->capacity) { return true; }
    const size_t hdr_sz = sizeof(AimlDbHeader);

    // Save active bitmap for used slots before unmapping
    std::vector<uint8_t> saved_active(new_capacity, 0);
    if (s->total > 0 && s->active_ptr != nullptr) {
        aiml::rt::mem_copy(saved_active.data(), s->active_ptr,
               std::min(static_cast<size_t>(s->total), static_cast<size_t>(new_capacity)));
    }

    // Sync and unmap
    if (s->mmap_ptr != nullptr && s->mmap_ptr != MAP_FAILED) {
        if (msync(s->mmap_ptr, s->mmap_size, MS_SYNC) != 0) { return false; }   // keep the old mapping intact
        static_cast<void>(munmap(s->mmap_ptr, s->mmap_size));
        s->mmap_ptr = nullptr;
    }

    // File layout: header | data[capacity * elem_size] | active[capacity]
    const size_t new_size = hdr_sz + static_cast<size_t>(new_capacity) * (static_cast<size_t>(s->elem_size) + 1);
    if (ftruncate(s->db_fd, static_cast<off_t>(new_size)) != 0) { return false; }

    void* const ptr = mmap(nullptr, new_size, PROT_READ | PROT_WRITE, MAP_SHARED, s->db_fd, 0);
    if (ptr == MAP_FAILED) { return false; }

    s->mmap_ptr  = ptr;
    s->mmap_size = new_size;
    s->capacity  = new_capacity;

    uint8_t* const base = static_cast<uint8_t*>(ptr);
    s->data_ptr   = &base[hdr_sz];
    s->active_ptr = &base[hdr_sz + static_cast<size_t>(new_capacity) * s->elem_size];

    // Restore active bitmap at new position (zero-init, then copy back)
    aiml::rt::mem_fill(s->active_ptr, 0, new_capacity);
    aiml::rt::mem_copy(s->active_ptr, saved_active.data(),
           std::min(static_cast<size_t>(new_capacity), saved_active.size()));

    // Update header capacity
    AimlDbHeader* const hdr = static_cast<AimlDbHeader*>(ptr);
    hdr->capacity = new_capacity;

    return true;
}
}  // namespace

// RAII: enable the serializer schema-format guard for the duration of a KV
// serialize/deserialize (persistent-storage path only), then restore the prior
// value.  Save/restore makes it nesting-safe (e.g. kv_set → store_wal_write).
// The guard makes stale on-disk blobs (written by an incompatible struct layout)
// fail with a clear diagnostic instead of decoding as garbage → SIGSEGV.
namespace { struct SerGuardOn { int32_t prev; SerGuardOn() { prev = aiml_ser_set_guard(1); } ~SerGuardOn() { static_cast<void>(aiml_ser_set_guard(prev)); } }; }

// Writes all n bytes, retrying after a signal and after a short write.
namespace {
static bool wal_write_all(int32_t fd, const void* data, size_t n) {
    const char* p = static_cast<const char*>(data);
    bool ret_val{};
    bool ret_found = false;
    while (n > 0) {
        const ssize_t w = write(fd, p, n);
        if (w < 0 && aiml::rt::last_error() == EINTR) { continue; }
        if (w <= 0) { ret_val = false; ret_found = true; break; }
        p = &p[w];
        n -= static_cast<size_t>(w);
    }
    if (!ret_found) {
        ret_val = true;
    }
    return ret_val;
}

// Appends one complete record to a log file.  A record that cannot be written
// completely (full disk, I/O error) is cut off again, so a replay never reads
// half a record and takes the bytes after it for the next one.
static bool wal_append_record(int32_t fd, const std::string& rec, const char* what) {
    const off_t start = lseek(fd, 0, SEEK_END);
    bool written = false;
    if (start >= 0) {
        if (wal_write_all(fd, rec.data(), rec.size())) { written = true; }
    }
    if (!written) {
        const int32_t err = aiml::rt::last_error();
        if (start >= 0) { static_cast<void>(ftruncate(fd, start)); }
        aiml::rt::err_print("[db] %s: cannot write the log record: %s\n", what, aiml::rt::error_text(err));
    }
    return written;
}

static void wal_put(std::string& rec, const void* data, size_t n) {
    rec.append(static_cast<const char*>(data), n);
}

static void store_wal_write(const AimlStore* s, uint8_t op, int32_t id, const void* data) {
    SerGuardOn _sg_;
    if (s->wal_fd < 0) { return; }
    char* blob = nullptr;
    uint32_t total_blob = 0;
    if (op == WAL_INSERT && data != nullptr && s->typed_persistent && s->ser_nodes != nullptr) {
        blob = aiml_ser_encode(data, s->ser_nodes, s->ser_n);
        if (blob == nullptr) { return; }
        int32_t blob_len = 0;
        aiml::rt::mem_copy(&blob_len, blob, 4);
        total_blob = static_cast<uint32_t>((4 + blob_len));
    }
    std::string rec;
    wal_put(rec, &op, 1);
    wal_put(rec, &id, 4);
    if (op == WAL_INSERT && data != nullptr) {
        if (blob != nullptr) {
            wal_put(rec, &total_blob, 4);
            wal_put(rec, blob, total_blob);
            aiml::rt::mem_release(blob);
        } else {
            wal_put(rec, data, static_cast<size_t>(s->elem_size));
        }
    }
    static_cast<void>(wal_append_record(s->wal_fd, rec, "store"));
}

static void store_typed_free_slot(AimlStore* s, int32_t idx) {
    if (s != nullptr && s->typed_persistent && !(s->ser_nodes == nullptr) && !(idx < 0)) {
        if (!(idx >= static_cast<int32_t>(s->decoded_slots.size()))) {
            auto& slot = s->decoded_slots[static_cast<size_t>(idx)];
            if (!slot.empty()) {
                aiml_ser_free_decoded(slot.data(), s->ser_nodes, s->ser_n);
                slot.clear();
            }
        }
    }
}

static bool store_typed_assign_blob(AimlStore* s, int32_t idx, const char* blob) {
    SerGuardOn _sg_;
    bool ret_val{};
    if (s == nullptr || !s->typed_persistent || s->ser_nodes == nullptr || idx < 0 || blob == nullptr) {
        ret_val = false;
    } else {
        if (static_cast<int32_t>(s->decoded_slots.size()) <= idx) { s->decoded_slots.resize(static_cast<size_t>(idx) + 1); }
        if (static_cast<int32_t>(s->mem_active.size()) <= idx) { s->mem_active.resize(static_cast<size_t>(idx) + 1, 0); }
        store_typed_free_slot(s, idx);
        auto& slot = s->decoded_slots[static_cast<size_t>(idx)];
        slot.assign(static_cast<size_t>(s->elem_size), 0);
        if (aiml_ser_decode(blob, slot.data(), s->ser_nodes, s->ser_n) != 0) {
            slot.clear();
            ret_val = false;
        } else {
            ret_val = true;
        }
    }
    return ret_val;
}

static bool store_typed_assign_value(AimlStore* s, int32_t idx, const void* elem) {
    SerGuardOn _sg_;
    bool ret_val = false;
    if (s != nullptr && elem != nullptr) {
        char* const blob = aiml_ser_encode(elem, s->ser_nodes, s->ser_n);
        if (blob != nullptr) {
            const bool ok = store_typed_assign_blob(s, idx, blob);
            aiml::rt::mem_release(blob);
            ret_val = ok;
        }
    }
    return ret_val;
}

static bool store_wal_replay(AimlStore* s) {
    if (s->wal_fd < 0) { return true; }
    static_cast<void>(lseek(s->wal_fd, 0, SEEK_SET));

    uint8_t op{};
    while (read(s->wal_fd, &op, 1) == 1) {
        int32_t id{};
        if (read(s->wal_fd, &id, 4) != 4) { break; }
        const int32_t idx = id - 1;

        if (op == WAL_INSERT) {
            if (s->typed_persistent && s->ser_nodes != nullptr) {
                uint32_t blob_bytes = 0;
                if (read(s->wal_fd, &blob_bytes, 4) != 4) { break; }
                std::vector<char> blob(blob_bytes);
                bool blob_read = true;
                if (blob_bytes > 0) { blob_read = static_cast<uint32_t>(read(s->wal_fd, blob.data(), blob_bytes)) == blob_bytes; }
                if (!blob_read) { break; }
                if (!store_typed_assign_blob(s, idx, blob.data())) { return false; }
                if (s->mem_active[static_cast<size_t>(idx)] == 0) { s->mem_active[static_cast<size_t>(idx)] = 1; s->count++; }
                if (id > s->total) { s->total = id; }
            } else {
                std::vector<uint8_t> buf(static_cast<size_t>(s->elem_size));
                if (read(s->wal_fd, buf.data(), static_cast<size_t>(s->elem_size)) != static_cast<ssize_t>(s->elem_size)) { break; }

                if (idx >= s->capacity) {
                    int32_t nc = std::max(static_cast<int32_t>(16), s->capacity > 0 ? s->capacity * 2 : 16);
                    while (nc <= idx) { nc *= 2; }
                    if (!store_mmap_extend(s, nc)) { return false; }
                }
                aiml::rt::mem_copy(&s->data_ptr[static_cast<size_t>(idx) * s->elem_size], buf.data(), static_cast<size_t>(s->elem_size));
                if (s->active_ptr[idx] == 0) { s->active_ptr[idx] = 1; s->count++; }
                if (id > s->total) { s->total = id; }
            }

        } else if (op == WAL_DELETE) {
            if (s->typed_persistent && s->ser_nodes != nullptr) {
                if (idx >= 0 && idx < static_cast<int32_t>(s->mem_active.size()) && s->mem_active[static_cast<size_t>(idx)] != 0) {
                    store_typed_free_slot(s, idx);
                    s->mem_active[static_cast<size_t>(idx)] = 0;
                    s->count--;
                }
            } else if (idx >= 0 && idx < s->capacity && s->active_ptr[idx] != 0) {
                s->active_ptr[idx] = 0;
                s->count--;
            } else {
                // No other case.
            }
        } else {
            // No other case.
        }
    }

    if (s->mmap_ptr != nullptr) {
        AimlDbHeader* const hdr = static_cast<AimlDbHeader*>(s->mmap_ptr);
        hdr->total = s->total;
        hdr->count = s->count;
    }
    return true;
}
}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// AionDB path configuration (db.set_path / AIONDB_PATH env var)
// ──────────────────────────────────────────────────────────────────────────
//
// Resolution order for the storage root:
//   1. AIONDB_PATH env var (always dominates, re-read on every open)
//   2. g_aiondb_root (set by aiml_db_set_path)
//   3. fallback "./aiondb/"
//
// Sub-path argument (`base_path` of the open functions):
//   - nullptr/empty   → use the root only
//   - absolute (/...) → as-is (backward compat for tests with /tmp/aiml_test_*)
//   - relative        → root + sub_path
namespace {
static std::mutex   g_aiondb_path_mutex;
static std::string  g_aiondb_root;  // empty == not set via aiml_db_set_path

// Helper: makes sure that the path ends with '/'.
static void path_ensure_trailing_slash(std::string& s) {
    if (!s.empty() && s.back() != '/') { s += '/'; }
}

// `mkdir -p` for the resolved store path.
//
// A single-level `mkdir` is not enough: spec/31 explicitly allows `path: "sub/dir/"`
// (example there: `runs/trajectory.kvwal`), and such a
// substructure does not exist yet on the first open.  The single-level mkdir
// then failed with ENOENT, the open path carried on, and the store stayed
// silently empty — found 2026-10-15 on cosmos' `cas_action_test` under a
// fresh AIONDB_PATH.
static void db_mkdir_p(const std::string& dir) {
    if (dir.empty()) { return; }
    std::string acc;
    acc.reserve(dir.size());
    if (dir[0] == '/') { acc = "/"; }
    size_t i = (dir[0] == '/') ? 1 : 0;
    while (i < dir.size()) {
        const size_t sl = dir.find('/', i);
        std::string part = dir.substr(i, (sl == std::string::npos ? dir.size() : sl) - i);
        if (!part.empty()) {
            if (!acc.empty() && acc.back() != '/') { acc += "/"; }
            acc += part;
            // EEXIST is fine; any other failure stops here, and the open that follows reports it.
            if ((mkdir(acc.c_str(), (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH)) != 0) && (aiml::rt::last_error() != EEXIST)) { return; }
        }
        if (sl == std::string::npos) { break; }
        i = sl + 1;
    }
}

// Resolve the AionDB directory for an open call.
// The caller gets a path with a trailing slash.
static std::string resolve_aiondb_dir(const char* sub_path) {
    // 1. Root bestimmen
    std::string root;
    const char* const env = std::getenv("AIONDB_PATH");
    if (env != nullptr && *env != 0) {
        root = env;
    } else {
        std::lock_guard<std::mutex> lock(g_aiondb_path_mutex);
        root = g_aiondb_root.empty() ? std::string("./aiondb/") : g_aiondb_root;
    }
    path_ensure_trailing_slash(root);

    // 2. Apply the sub-path
    std::string ret_val{};
    if (sub_path == nullptr || *sub_path == 0) {
        ret_val = std::move(root);
    } else {
        if (sub_path[0] == '/') {
            // Absolute Pfade haben Vorrang (backward compat).
            std::string abs = sub_path;
            path_ensure_trailing_slash(abs);
            ret_val = std::move(abs);
        } else {
            std::string combined = root + sub_path;
            path_ensure_trailing_slash(combined);
            ret_val = std::move(combined);
        }
    }
    return ret_val;
}
}  // namespace

// Sets the global AionDB root. Called by db.set_path("/path").
// The value is ignored if the AIONDB_PATH env var is set (env dominates).
extern "C" void aiml_db_set_path(const char* path) {
    std::lock_guard<std::mutex> lock(g_aiondb_path_mutex);
    if (path == nullptr || *path == 0) {
        g_aiondb_root.clear();
        return;
    }
    g_aiondb_root = path;
}

// Returns the currently resolved root (with a trailing slash).
// Single source of truth for AIML code that needs the path
// (e.g. StoreOrganisator for targeted deletion).
extern "C" const char* aiml_db_get_path(void) {
    std::string root;
    const char* const env = std::getenv("AIONDB_PATH");
    if (env != nullptr && *env != 0) {
        root = env;
    } else {
        std::lock_guard<std::mutex> lock(g_aiondb_path_mutex);
        root = g_aiondb_root.empty() ? std::string("./aiondb/") : g_aiondb_root;
    }
    path_ensure_trailing_slash(root);
    return aiml::rt::str_duplicate(root.c_str());
}

// Global registry for db.checkpoint_all — protected by g_db_mutex
// spec/61 class 6: the runtime owns these singletons for the whole process — the registries are
// never destroyed (no exit-time destructor drops the only reference to a live handle).
namespace {
static std::mutex                      g_db_mutex;
}  // namespace
namespace {
static std::vector<AimlStore*>& persistent_stores() { static std::vector<AimlStore*>& inst = *new std::vector<AimlStore*>(); return inst; }
}  // namespace
static std::vector<AimlKv*>& persistent_kvs() { static std::vector<AimlKv*>& inst = *new std::vector<AimlKv*>(); return inst; }
namespace {
static std::vector<AimlTimeSeries*>& persistent_ts() { static std::vector<AimlTimeSeries*>& inst = *new std::vector<AimlTimeSeries*>(); return inst; }
}  // namespace
namespace {
static std::vector<AimlVecStore*>& persistent_vecs() { static std::vector<AimlVecStore*>& inst = *new std::vector<AimlVecStore*>(); return inst; }

// Global name-based registries: base_path+name → open handle (singleton reuse)
static std::unordered_map<std::string, AimlStore*>& persistent_stores_by_name() { static std::unordered_map<std::string, AimlStore*>& inst = *new std::unordered_map<std::string, AimlStore*>(); return inst; }
}  // namespace
static std::unordered_map<std::string, AimlKv*>& persistent_kvs_by_name() { static std::unordered_map<std::string, AimlKv*>& inst = *new std::unordered_map<std::string, AimlKv*>(); return inst; }
namespace {
static std::unordered_map<std::string, AimlTimeSeries*>& persistent_ts_by_name() { static std::unordered_map<std::string, AimlTimeSeries*>& inst = *new std::unordered_map<std::string, AimlTimeSeries*>(); return inst; }
}  // namespace
namespace {
static std::unordered_map<std::string, AimlVecStore*>& persistent_vecs_by_name() { static std::unordered_map<std::string, AimlVecStore*>& inst = *new std::unordered_map<std::string, AimlVecStore*>(); return inst; }
}  // namespace
// In-memory (non-persistent) KV registry: name → singleton handle, shared across calls.
// Ensures db.open_kv("name", {persist: false}) returns the same instance on every call.
static std::unordered_map<std::string, AimlKv*>& non_persist_kvs_by_name() { static std::unordered_map<std::string, AimlKv*>& inst = *new std::unordered_map<std::string, AimlKv*>(); return inst; }
// spec/47 §1, spec/61 §11.10: in-memory Store/VecStore/TimeSeries are Class-6 singletons too.
namespace {
static std::unordered_map<std::string, AimlStore*>& non_persist_stores_by_name() { static std::unordered_map<std::string, AimlStore*>& inst = *new std::unordered_map<std::string, AimlStore*>(); return inst; }
static std::unordered_map<std::string, AimlVecStore*>& non_persist_vecs_by_name() { static std::unordered_map<std::string, AimlVecStore*>& inst = *new std::unordered_map<std::string, AimlVecStore*>(); return inst; }
}  // namespace
namespace {
static std::unordered_map<std::string, AimlTimeSeries*>& non_persist_ts_by_name() { static std::unordered_map<std::string, AimlTimeSeries*>& inst = *new std::unordered_map<std::string, AimlTimeSeries*>(); return inst; }
}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Column Layout helpers
// ─────────────────────────────────────────────────────────────────────────────

namespace {
static int32_t store_col_insert(AimlStore* s, const void* elem) {
    const uint8_t* const src = static_cast<const uint8_t*>(elem);
    for (int32_t i = 0; i < s->n_fields; i++) {
        const uint8_t* const fsrc = &src[s->col_field_offsets[i]];
        s->col_data[i].insert(s->col_data[i].end(), fsrc, &fsrc[s->col_field_sizes[i]]);
    }
    s->col_active.push_back(1);
    s->total++;
    s->count++;
    return s->total;
}

static void* store_col_get(AimlStore* s, int32_t idx) {
    void* ret_val = nullptr;
    if (!(idx < 0) && !(idx >= s->total)) {
        if (!(idx >= static_cast<int32_t>(s->col_active.size())) && !(s->col_active[idx] == 0)) {
            s->view_buf.resize(static_cast<size_t>(s->elem_size));
            for (int32_t i = 0; i < s->n_fields; i++) {
                aiml::rt::mem_copy(&s->view_buf.data()[s->col_field_offsets[i]],
                       &s->col_data[i].data()[static_cast<size_t>(idx) * s->col_field_sizes[i]],
                       static_cast<size_t>(s->col_field_sizes[i]));
            }
            ret_val = s->view_buf.data();
        }
    }
    return ret_val;
}

static void store_col_delete(AimlStore* s, int32_t idx) {
    if (!(idx < 0) && !(idx >= static_cast<int32_t>(s->col_active.size()))) {
        if (s->col_active[idx] != 0) { s->col_active[idx] = 0; s->count--; }
    }
}
}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Store<T> implementation
// ─────────────────────────────────────────────────────────────────────────────

#ifdef __EMSCRIPTEN__
namespace {
// Only the Kv has a browser backing (spec/31 §6.11).  The other stores work on
// Emscripten's file system in memory; whoever asks for persistence must hear that.
void db_web_not_durable(const char* kind, const char* name) {
    aiml::rt::err_print("[AionDB] ERROR: %s '%s': {persist: true} does not outlive the page in the "
                        "browser — only Kv is durable there (spec/31 §6.11)\n",
                        kind, name != nullptr ? name : "");
}
}  // namespace
#endif

extern "C" void* aiml_db_store_open(const char* name, const char* type_name, int64_t elem_size) {
    if (elem_size <= 0) { return nullptr; }
    std::string nm = name != nullptr ? name : "store";
    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = non_persist_stores_by_name().find(nm);
    if (it != non_persist_stores_by_name().end()) { return it->second; }
    AimlStore* const s = new AimlStore();
    s->type_name = type_name != nullptr ? type_name : "";
    s->elem_size = elem_size;
    non_persist_stores_by_name()[nm] = s;
    return s;
}

// In-memory store for an element type WITH heap fields (strings/containers). The ser_nodes let
// insert co-own (retain) the element's heap fields so a caller reusing/mutating the source model
// after insert (e.g. `insert(u); set:[u.name,"..."]; insert(u)`) does not free the stored record's
// strings (spec/61 §7: aggregate copy = member-wise share). Without this the in-memory memcpy shared
// the caller's string pointers → dangling after the caller's next reassignment (test_model).
extern "C" void* aiml_db_store_open_typed(const char* name, const char* type_name,
                                          int64_t elem_size,
                                          const AimlTypeNode* nodes, int32_t n_nodes) {
    if (elem_size <= 0) { return nullptr; }
    std::string nm = name != nullptr ? name : "store";
    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = non_persist_stores_by_name().find(nm);
    if (it != non_persist_stores_by_name().end()) { return it->second; }
    AimlStore* const s = new AimlStore();
    s->type_name = type_name != nullptr ? type_name : "";
    s->elem_size = elem_size;
    s->ser_nodes = nodes;   // in-memory (not persistent) → typed_persistent stays false
    s->ser_n = n_nodes;
    non_persist_stores_by_name()[nm] = s;
    return s;
}

extern "C" void* aiml_db_store_open_persist(const char* name, const char* type_name,
                                              int64_t elem_size, const char* base_path) {
#ifdef __EMSCRIPTEN__
    db_web_not_durable("Store", name);
#endif
    if (elem_size <= 0) { return nullptr; }

    std::string bp = resolve_aiondb_dir(base_path);
    std::string nm = name != nullptr ? name : "store";

    // Return existing handle if already open (same process, same name+path)
    std::string registry_key = bp + nm;
    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = persistent_stores_by_name().find(registry_key);
    if (it != persistent_stores_by_name().end()) { return it->second; }

    AimlStore* const s = new AimlStore();
    s->type_name  = type_name != nullptr ? type_name : "";
    s->elem_size  = elem_size;
    s->persistent = true;

    std::string db_path  = bp + nm + ".db";
    std::string wal_path = bp + nm + ".wal";

    db_mkdir_p(bp);  // create dir (ignore if exists)

    s->db_fd = open(db_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (s->db_fd < 0) { delete s; return nullptr; }

    const size_t hdr_sz = sizeof(AimlDbHeader);
    bool valid_existing = false;

    // A failed stat or header read must not fall through to the re-init below, which truncates the file.
    struct stat st;
    if (fstat(s->db_fd, &st) != 0) { static_cast<void>(close(s->db_fd)); delete s; return nullptr; }
    if (static_cast<size_t>(st.st_size) >= hdr_sz) {
        AimlDbHeader hdr;
        if (pread(s->db_fd, &hdr, hdr_sz, 0) != static_cast<ssize_t>(hdr_sz)) {
            static_cast<void>(close(s->db_fd)); delete s; return nullptr;
        }
        if (aiml::rt::mem_compare(hdr.magic.data(), "AIML", 4) == 0 && hdr.version == 1 &&
            hdr.elem_size == elem_size && hdr.capacity > 0) {
            s->total    = hdr.total;
            s->count    = hdr.count;
            s->capacity = hdr.capacity;
            const size_t esz = hdr_sz + static_cast<size_t>(hdr.capacity) * (static_cast<size_t>(elem_size) + 1);
            void* const ptr = mmap(nullptr, esz, PROT_READ | PROT_WRITE, MAP_SHARED, s->db_fd, 0);
            if (ptr != MAP_FAILED) {
                s->mmap_ptr  = ptr;
                s->mmap_size = esz;
                s->data_ptr   = &static_cast<uint8_t*>(ptr)[hdr_sz];
                s->active_ptr = &static_cast<uint8_t*>(ptr)[hdr_sz + static_cast<size_t>(s->capacity) * s->elem_size];
                valid_existing = true;
            }
        }
    }

    if (!valid_existing) {
        const int32_t init_cap = 16;
        const size_t init_sz = hdr_sz + static_cast<size_t>(init_cap) * (static_cast<size_t>(elem_size) + 1);
        // A file that is not init_sz long would make the mapping below fault (SIGBUS).
        bool sized = ftruncate(s->db_fd, 0) == 0;
        if (sized) { sized = ftruncate(s->db_fd, static_cast<off_t>(init_sz)) == 0; }
        if (!sized) {
            static_cast<void>(close(s->db_fd)); delete s; return nullptr;
        }
        void* const ptr = mmap(nullptr, init_sz, PROT_READ | PROT_WRITE, MAP_SHARED, s->db_fd, 0);
        if (ptr == MAP_FAILED) { static_cast<void>(close(s->db_fd)); delete s; return nullptr; }
        aiml::rt::mem_fill(ptr, 0, init_sz);
        AimlDbHeader* const h = static_cast<AimlDbHeader*>(ptr);
        aiml::rt::mem_copy(h->magic.data(), "AIML", 4);
        h->version   = 1;
        h->elem_size = elem_size;
        h->total     = 0;
        h->count     = 0;
        h->capacity  = init_cap;
        s->mmap_ptr  = ptr;
        s->mmap_size = init_sz;
        s->capacity  = init_cap;
        s->data_ptr   = &static_cast<uint8_t*>(ptr)[hdr_sz];
        s->active_ptr = &static_cast<uint8_t*>(ptr)[hdr_sz + static_cast<size_t>(init_cap) * s->elem_size];
    }

    s->wal_fd = open(wal_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (s->wal_fd >= 0) {
        struct stat ws;
        bool replayed = fstat(s->wal_fd, &ws) == 0;
        if (replayed && (ws.st_size > 0)) { replayed = store_wal_replay(s); }
        if (!replayed) {
            static_cast<void>(close(s->wal_fd));
            if ((s->mmap_ptr != nullptr) && (s->mmap_ptr != MAP_FAILED)) { static_cast<void>(munmap(s->mmap_ptr, s->mmap_size)); }
            static_cast<void>(close(s->db_fd));
            delete s;
            return nullptr;
        }
        static_cast<void>(lseek(s->wal_fd, 0, SEEK_END));
    }

    persistent_stores_by_name()[registry_key] = s;
    persistent_stores().push_back(s);
    return s;
}

extern "C" void* aiml_db_store_open_typed_persist(const char* name, const char* type_name,
                                                    int64_t elem_size, const char* base_path,
                                                    const AimlTypeNode* nodes, int32_t n_nodes) {
#ifdef __EMSCRIPTEN__
    db_web_not_durable("Store", name);
#endif
    std::string dir = resolve_aiondb_dir(base_path);
    std::string nm = name != nullptr ? name : "store";
    std::string registry_key = dir + nm;

    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = persistent_stores_by_name().find(registry_key);
    if (it != persistent_stores_by_name().end()) { return it->second; }

    db_mkdir_p(dir);
    AimlStore* const s = new AimlStore();
    s->type_name = type_name != nullptr ? type_name : "";
    s->elem_size = elem_size;
    s->persistent = true;
    s->typed_persistent = true;
    s->ser_nodes = nodes;
    s->ser_n = n_nodes;

    std::string wal_path = dir + nm + ".wal";
    s->wal_fd = open(wal_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (s->wal_fd >= 0) {
        struct stat ws;
        bool replayed = fstat(s->wal_fd, &ws) == 0;
        if (replayed && (ws.st_size > 0)) { replayed = store_wal_replay(s); }
        if (!replayed) {
            static_cast<void>(close(s->wal_fd));
            delete s;
            return nullptr;
        }
        static_cast<void>(lseek(s->wal_fd, 0, SEEK_END));
    }

    persistent_stores_by_name()[registry_key] = s;
    persistent_stores().push_back(s);
    return s;
}

extern "C" void* aiml_db_store_open_col(const char* name, const char* type_name,
                                          int32_t n_fields, const int32_t* field_sizes,
                                          int64_t elem_size) {
    if (elem_size <= 0 || n_fields <= 0 || field_sizes == nullptr) { return nullptr; }
    std::string nm = name != nullptr ? name : "store";
    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto found = non_persist_stores_by_name().find(nm);
    if (found != non_persist_stores_by_name().end()) { return found->second; }
    AimlStore* const s = new AimlStore();
    non_persist_stores_by_name()[nm] = s;
    s->type_name    = type_name != nullptr ? type_name : "";
    s->elem_size    = elem_size;
    s->column_layout = true;
    s->n_fields     = n_fields;
    s->col_data.resize(n_fields);

    int32_t offset = 0;
    for (int32_t i = 0; i < n_fields; i++) {
        s->col_field_sizes.push_back(field_sizes[i]);
        s->col_field_offsets.push_back(offset);
        offset += field_sizes[i];
    }
    s->view_buf.resize(static_cast<size_t>(elem_size), 0);
    return s;
}

extern "C" int32_t aiml_db_store_insert(void* store, const void* elem, int64_t elem_size) {
    if (store == nullptr || elem == nullptr) { return -1; }
    AimlStore* const s = static_cast<AimlStore*>(store);
    std::lock_guard<std::mutex> lock(s->mtx);
    s->key_index.clear();  // invalidate string-key index on write
    if (elem_size != s->elem_size) { return -1; }

    if (s->column_layout) { return store_col_insert(s, elem); }

    if (s->persistent) {
        if (s->typed_persistent && s->ser_nodes != nullptr) {
            const int32_t idx = s->total;
            if (!store_typed_assign_value(s, idx, elem)) { return -1; }
            store_wal_write(s, WAL_INSERT, s->total + 1, elem);
            s->mem_active[static_cast<size_t>(idx)] = 1;
            s->total++;
            s->count++;
            return s->total;
        }
        if (s->total >= s->capacity) {
            const int32_t nc = std::max(static_cast<int32_t>(16), s->capacity > 0 ? s->capacity * 2 : 16);
            if (!store_mmap_extend(s, nc)) { return -1; }
        }
        store_wal_write(s, WAL_INSERT, s->total + 1, elem);
        aiml::rt::mem_copy(&s->data_ptr[static_cast<size_t>(s->total) * s->elem_size], elem, static_cast<size_t>(s->elem_size));
        s->active_ptr[s->total] = 1;
        s->total++;
        s->count++;
        AimlDbHeader* const hdr = static_cast<AimlDbHeader*>(s->mmap_ptr);
        hdr->total = s->total;
        hdr->count = s->count;
        return s->total;
    }

    // In-memory
    s->mem_data.resize(static_cast<size_t>((s->total + 1)) * static_cast<size_t>(s->elem_size));
    s->mem_active.resize(static_cast<size_t>((s->total + 1)));
    aiml::rt::mem_copy(&s->mem_data.data()[static_cast<size_t>(s->total) * s->elem_size], elem, static_cast<size_t>(s->elem_size));
    // spec/61 §7: the memcpy shares the source's heap-field pointers (strings/containers). Retain
    // them so the store co-owns the referents — else a caller that reuses/mutates the source model
    // after insert frees strings the stored record still points at (dangling → test_model). Needs
    // the element's ser_nodes (in-memory typed store via aiml_db_store_open_typed).
    if (s->ser_nodes != nullptr) {
        aiml_ser_retain(&s->mem_data.data()[static_cast<size_t>(s->total) * s->elem_size], s->ser_nodes, s->ser_n);
    }
    s->mem_active[s->total] = 1;
    s->total++;
    s->count++;
    return s->total;
}

extern "C" int32_t aiml_db_store_update(void* store, int32_t id, const void* elem, int64_t elem_size) {
    if (store == nullptr || elem == nullptr || id < 1) { return -1; }
    AimlStore* const s = static_cast<AimlStore*>(store);
    std::lock_guard<std::mutex> lock(s->mtx);
    s->key_index.clear();  // invalidate string-key index on write
    const int32_t idx = id - 1;

    if (s->column_layout) {
        if (idx >= static_cast<int32_t>(s->col_active.size()) || s->col_active[idx] == 0) { return -1; }
        const uint8_t* const src = static_cast<const uint8_t*>(elem);
        for (int32_t i = 0; i < s->n_fields; i++) {
            aiml::rt::mem_copy(&s->col_data[i].data()[static_cast<size_t>(idx) * s->col_field_sizes[i]],
                   &src[s->col_field_offsets[i]], static_cast<size_t>(s->col_field_sizes[i]));
        }
        return 0;
    }

    if (s->persistent) {
        if (s->typed_persistent && s->ser_nodes != nullptr) {
            if (idx >= s->total || idx >= static_cast<int32_t>(s->mem_active.size()) || s->mem_active[static_cast<size_t>(idx)] == 0) { return -1; }
            if (!store_typed_assign_value(s, idx, elem)) { return -1; }
            store_wal_write(s, WAL_INSERT, id, elem);
            return 0;
        }
        if (idx >= s->total || s->active_ptr[idx] == 0) { return -1; }
        store_wal_write(s, WAL_INSERT, id, elem);  // WAL_INSERT replay is idempotent for active slots
        aiml::rt::mem_copy(&s->data_ptr[static_cast<size_t>(idx) * s->elem_size], elem, static_cast<size_t>(s->elem_size));
        return 0;
    }

    if (idx >= s->total || s->mem_active[idx] == 0) { return -1; }
    aiml::rt::mem_copy(&s->mem_data.data()[static_cast<size_t>(idx) * s->elem_size], elem, static_cast<size_t>(s->elem_size));
    return 0;
}

// Unlocked internal get — caller must hold s->mtx
namespace {
static void* store_get_unlocked(AimlStore* s, int32_t id) {
    if (id < 1) { return nullptr; }
    const int32_t idx = id - 1;
    if (s->column_layout) { return store_col_get(s, idx); }
    if (s->persistent) {
        if (s->typed_persistent && s->ser_nodes != nullptr) {
            if (idx >= s->total || idx >= static_cast<int32_t>(s->mem_active.size()) || s->mem_active[static_cast<size_t>(idx)] == 0) { return nullptr; }
            if (idx >= static_cast<int32_t>(s->decoded_slots.size())) { return nullptr; }
            auto& slot = s->decoded_slots[static_cast<size_t>(idx)];
            return slot.empty() ? nullptr : slot.data();
        }
        if (idx >= s->total || s->active_ptr[idx] == 0) { return nullptr; }
        return &s->data_ptr[static_cast<size_t>(idx) * s->elem_size];
    }
    if (idx >= s->total || s->mem_active[idx] == 0) { return nullptr; }
    return &s->mem_data.data()[static_cast<size_t>(idx) * s->elem_size];
}
}  // namespace

extern "C" void* aiml_db_store_get(void* store, int32_t id) {
    if (store == nullptr || id < 1) { return nullptr; }
    AimlStore* const s = static_cast<AimlStore*>(store);
    std::lock_guard<std::mutex> lock(s->mtx);
    return store_get_unlocked(s, id);
}

extern "C" void* aiml_db_store_get_by_key(void* store_ptr, const void* key_ptr,
                                            int32_t key_offset, int32_t key_size,
                                            int32_t is_string) {
    if (store_ptr == nullptr || key_ptr == nullptr) { return nullptr; }
    AimlStore* const s = static_cast<AimlStore*>(store_ptr);
    std::lock_guard<std::mutex> lock(s->mtx);

    if (is_string != 0) {
        // Use hash index: build lazily for this key_offset if not present
        auto& idx = s->key_index[key_offset];
        if (idx.empty()) {
            for (int32_t slot = 1; slot <= s->total; slot++) {
                void* const elem = store_get_unlocked(s, slot);
                if (elem == nullptr) { continue; }
                const char* stored = nullptr;
                aiml::rt::mem_copy(&stored, &static_cast<const uint8_t*>(elem)[key_offset], sizeof(char*));
                if (stored != nullptr) { idx[stored] = slot; }
            }
        }
        const char* const needle = static_cast<const char*>(key_ptr);
        auto it = idx.find(needle);
        if (it == idx.end()) { return nullptr; }
        return store_get_unlocked(s, it->second);
    }

    // Non-string: linear scan (rare path)
    for (int32_t slot = 1; slot <= s->total; slot++) {
        void* const elem = store_get_unlocked(s, slot);
        if (elem == nullptr) { continue; }
        if (aiml::rt::mem_compare(&static_cast<const uint8_t*>(elem)[key_offset], key_ptr, static_cast<size_t>(key_size)) == 0) {
            return elem;
        }
    }
    return nullptr;
}

namespace {
static void store_delete_impl(void* store, int32_t id) {
    if (store == nullptr || id < 1) { return; }
    AimlStore* const s = static_cast<AimlStore*>(store);
    std::lock_guard<std::mutex> lock(s->mtx);
    s->key_index.clear();  // invalidate string-key index on write
    const int32_t idx = id - 1;

    if (s->column_layout) { store_col_delete(s, idx); return; }

    if (s->persistent) {
        if (s->typed_persistent && s->ser_nodes != nullptr) {
            if (idx >= s->total || idx >= static_cast<int32_t>(s->mem_active.size())) { return; }
            if (s->mem_active[static_cast<size_t>(idx)] != 0) {
                store_wal_write(s, WAL_DELETE, id, nullptr);
                store_typed_free_slot(s, idx);
                s->mem_active[static_cast<size_t>(idx)] = 0;
                s->count--;
            }
            return;
        }
        if (idx >= s->total) { return; }
        if (s->active_ptr[idx] != 0) {
            store_wal_write(s, WAL_DELETE, id, nullptr);
            s->active_ptr[idx] = 0;
            s->count--;
            (static_cast<AimlDbHeader*>(s->mmap_ptr))->count = s->count;
        }
        return;
    }

    if (idx >= s->total) { return; }
    if (s->mem_active[idx] != 0) { s->mem_active[idx] = 0; s->count--; }
}
}  // namespace

// spec/71 §1.4: delete(id) → 1 if the row was there, else 0.
extern "C" int32_t aiml_db_store_delete(void* store, int32_t id) {
    if (store == nullptr) { return 0; }
    AimlStore* const s = static_cast<AimlStore*>(store);
    int32_t before{};
    { std::lock_guard<std::mutex> lock(s->mtx); before = s->count; }
    store_delete_impl(store, id);
    std::lock_guard<std::mutex> lock(s->mtx);
    return s->count < before ? 1 : 0;
}

extern "C" int32_t aiml_db_store_len(void* store) {
    if (store == nullptr) { return 0; }
    AimlStore* const s = static_cast<AimlStore*>(store);
    std::lock_guard<std::mutex> lock(s->mtx);
    return s->count;
}

extern "C" int32_t aiml_db_store_checkpoint(void* store) {
    if (store == nullptr) { return -1; }
    AimlStore* const s = static_cast<AimlStore*>(store);
    std::lock_guard<std::mutex> lock(s->mtx);
    if (s->typed_persistent && s->ser_nodes != nullptr) {
        if (!s->persistent || s->wal_fd < 0) { return 0; }
        bool reset = ftruncate(s->wal_fd, 0) == 0;
        if (reset) { reset = lseek(s->wal_fd, 0, SEEK_SET) == 0; }
        if (!reset) { return -1; }
        for (int32_t slot = 1; slot <= s->total; slot++) {
            const int32_t idx = slot - 1;
            if (idx >= static_cast<int32_t>(s->mem_active.size()) || s->mem_active[static_cast<size_t>(idx)] == 0) { continue; }
            if (idx >= static_cast<int32_t>(s->decoded_slots.size())) { continue; }
            auto& decoded = s->decoded_slots[static_cast<size_t>(idx)];
            if (decoded.empty()) { continue; }
            store_wal_write(s, WAL_INSERT, slot, decoded.data());
        }
        return fsync(s->wal_fd) == 0 ? 0 : -1;
    }
    if (!s->persistent || s->mmap_ptr == nullptr) { return 0; }
    AimlDbHeader* const hdr = static_cast<AimlDbHeader*>(s->mmap_ptr);
    hdr->total = s->total;
    hdr->count = s->count;
    // The log may only be emptied once the data file is on disk: after a failed
    // msync the log is still the only durable copy of the recent changes.
    if (msync(s->mmap_ptr, s->mmap_size, MS_SYNC) != 0) { return -1; }
    if (s->wal_fd >= 0) {
        bool reset = ftruncate(s->wal_fd, 0) == 0;
        if (reset) { reset = lseek(s->wal_fd, 0, SEEK_SET) == 0; }
        if (!reset) { return -1; }
    }
    return 0;
}


extern "C" int32_t aiml_db_checkpoint_all(void) {
    std::lock_guard<std::mutex> lock(g_db_mutex);
    int32_t result = 0;
    for (AimlStore*      s  : persistent_stores()) { if (aiml_db_store_checkpoint(s)  != 0) { result = -1; } }
    for (AimlKv*         kv : persistent_kvs())    { if (aiml_db_kv_checkpoint(kv)    != 0) { result = -1; } }
    for (AimlTimeSeries* ts : persistent_ts())     { if (aiml_db_ts_checkpoint(ts)    != 0) { result = -1; } }
    for (AimlVecStore*  vs : persistent_vecs())   { if (aiml_db_vec_checkpoint(vs)   != 0) { result = -1; } }
    return result;
}

// ─────────────────────────────────────────────────────────────────────────────
// Kv<K:V> implementation
// ─────────────────────────────────────────────────────────────────────────────

// spec/31 §6.10: the typing belongs to the store, not to whoever opens it.
//
// `db.open_kv` keeps a registry per (directory, name) and returns the same
// handle on a second open -- with the val_size and descriptor of the
// FIRST open.  If the second open requests a different value type, `kv.get`
// keeps decoding with the old descriptor, while the call site reads the record as
// its own declared type: `has` says 1, the record looks plausible,
// and the first string pointer that lands on non-pointer bytes dies when
// passed on (aiml_ser_encode <- aiml_ser_deep_copy).  The fingerprint that protects every
// blob cannot see this -- blob and handle match, only the
// reader does not.  Hence the guard here, at the only point that sees both types.
//
// Found on 2026-11-11 in datacreatures (an aborted repository pilot: a Kv
// as a class member read a record with a foreign layout).  AIML_DB_ALLOW_RETYPE=1
// turns this into a warning -- for tools that deliberately read a store with
// a different layout (migration, export).
namespace {
static void kv_guard_reopen(const AimlKv* kv, const std::string& nm, int64_t val_size,
                            const AimlTypeNode* nodes, int32_t n_nodes) {
    if (kv == nullptr) { return; }
    const bool want_typed = (nodes != nullptr && n_nodes > 0);
    const bool have_typed = (kv->ser_nodes != nullptr && kv->ser_n > 0);
    const uint32_t want_fp = aiml_ser_schema_fingerprint(nodes, n_nodes);
    const uint32_t have_fp = aiml_ser_schema_fingerprint(kv->ser_nodes, kv->ser_n);
    if (want_typed == have_typed && val_size == kv->val_size && want_fp == have_fp) { return; }

    const char* const env = getenv("AIML_DB_ALLOW_RETYPE");
    const bool erlaubt = env != nullptr && *env != 0 && aiml::rt::str_compare(env, "0") != 0;
    aiml::rt::err_print(
        "[AionDB] %s: KV store '%s' was first opened as %s (val_size=%lld, schema_fp=0x%08x, "
        "n_nodes=%d) and is now opened as %s (val_size=%lld, schema_fp=0x%08x, n_nodes=%d).\n"
        "[AionDB] %s: a store's value type is fixed by its FIRST open — every further open must "
        "request the same Kv<K:V> (spec/31 §6.10).  The second opener would read this store's "
        "records as a foreign layout: no compiler error, no further warning, and a crash in "
        "aiml_ser_encode as soon as the record is passed on.\n"
        "[AionDB] %s: check the store name against the declared value type at both open sites "
        "(a class member splits them: type in the class body, name in the constructor).  "
        "Set AIML_DB_ALLOW_RETYPE=1 to downgrade this to a warning.\n",
        erlaubt ? "WARN" : "FATAL", nm.c_str(),
        have_typed ? "typed" : "raw",   static_cast<long long>(kv->val_size), have_fp, kv->ser_n,
        want_typed ? "typed" : "raw",   static_cast<long long>(val_size),     want_fp, n_nodes,
        erlaubt ? "WARN" : "FATAL", erlaubt ? "WARN" : "FATAL");
    if (!erlaubt) { _exit(1); }
}
}  // namespace

extern "C" void* aiml_db_kv_open(const char* name, int64_t val_size) {
    std::string nm = name != nullptr ? name : "kv";
    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = non_persist_kvs_by_name().find(nm);
    if (it != non_persist_kvs_by_name().end()) {
        kv_guard_reopen(it->second, nm, val_size, nullptr, 0);   // spec/31 §6.10
        return it->second;
    }
    AimlKv* const kv = new AimlKv();
    kv->val_size = val_size;
    non_persist_kvs_by_name()[nm] = kv;
    return kv;
}

// ── Kv WAL helpers ────────────────────────────────────────────────────────────

namespace {
static const uint8_t KV_WAL_SET      = 1;
static const uint8_t KV_WAL_DELETE   = 2;
static const uint8_t KV_WAL_SET_BLOB = 3;  // raw binary, no strdup on replay
}  // namespace

// ── mmap backing (step 2) ───────────────────────────────────────────────────
// Offers zero-copy append into a sparse-extended WAL file. All writers
// hold kv->mtx, therefore `wal_used` is race-free.

#ifdef __EMSCRIPTEN__
// ── Browser backing (spec/31 §6.11) ─────────────────────────────────────────
// The WAL image lives in the wasm heap and has no file: IndexedDB holds the records
// (db_web.h).  wal_fd is only the "available" mark that the callers test.
static constexpr int32_t KV_WEB_FD      = 0x7FFFFFFF;
static constexpr size_t  KV_WEB_RESERVE = static_cast<size_t>(64) * 1024;

// A fresh, empty image.
static bool kv_mmap_attach(AimlKv* kv) {
    void* const p = aiml::rt::mem_alloc(KV_WEB_RESERVE);
    if (p == nullptr) {
        aiml::rt::err_print("[AionDB] FATAL: out of memory opening '%s'\n", kv->store_name.c_str());
        return false;
    }
    AimlKvWalHeader hdr = {};
    aiml::rt::mem_copy(hdr.magic.data(), KV_WAL_MAGIC.data(), 8);
    hdr.version  = KV_WAL_VERSION;
    hdr.flags    = kv->ser_nodes != nullptr ? KV_WAL_FLAG_TYPED : 0U;
    hdr.val_size = kv->val_size;
    hdr.wal_used = sizeof(hdr);
    aiml::rt::mem_copy(p, &hdr, sizeof(hdr));
    kv->wal_mmap      = p;
    kv->wal_mmap_size = KV_WEB_RESERVE;
    kv->wal_used      = sizeof(hdr);
    return true;
}

namespace {
static bool kv_mmap_grow(AimlKv* kv, size_t need_size) {
    if (kv->wal_mmap == nullptr) { return false; }
    if (need_size <= kv->wal_mmap_size) { return true; }
    size_t want = kv->wal_mmap_size + kv->wal_mmap_size / 2;
    if (want < need_size) { want = need_size; }
    void* p = aiml::rt::mem_resize(kv->wal_mmap, want);
    if (p == nullptr && want > need_size) {
        want = need_size;
        p = aiml::rt::mem_resize(kv->wal_mmap, want);
    }
    if (p == nullptr) {
        aiml::rt::err_print("[AionDB] FATAL: out of memory, '%s' needs %zu bytes\n",
                            kv->store_name.c_str(), need_size);
        return false;
    }
    kv->wal_mmap      = p;
    kv->wal_mmap_size = want;
    return true;
}

static void kv_mmap_detach(AimlKv* kv) {
    if (kv->wal_mmap != nullptr) {
        aiml::rt::mem_release(kv->wal_mmap);
        kv->wal_mmap      = nullptr;
        kv->wal_mmap_size = 0;
    }
}
#else
// Sets up the mmap backing for a freshly opened kv->wal_fd.
// The file is sparse-extended to a suitable reserve, then mapped.
// If fstat() already shows a larger file (existing, grown
// store) the existing size is kept — otherwise INITIAL.
// `wal_used` is taken over from the header (crash recovery: best effort).
// Returns true on success.
static bool kv_mmap_attach(AimlKv* kv) {
    if (kv->wal_fd < 0) { return false; }
    struct stat st;
    if (fstat(kv->wal_fd, &st) != 0) {
        aiml::rt::err_print(
            "[AionDB] FATAL: fstat failed for '%s' (errno=%d)\n",
            kv->wal_path.c_str(), aiml::rt::last_error());
        return false;
    }
    // Desired reserve: keep the existing file size (grown store) or
    // INITIAL for a fresh store. On ENOMEM we fall back in several steps,
    // so that we can still open even under virtual-memory pressure.
    const size_t target = static_cast<size_t>(st.st_size) > KV_MMAP_RESERVE_INITIAL
                    ? static_cast<size_t>(st.st_size)
                    : KV_MMAP_RESERVE_INITIAL;
    intptr_t page = sysconf(_SC_PAGESIZE);
    if (page <= 0) { page = 4096; }
    const size_t hdr_aligned = (static_cast<size_t>(sizeof(AimlKvWalHeader)) + static_cast<size_t>(page) - 1)
                         & ~(static_cast<size_t>(page) - 1);
    const std::array<size_t, 5> candidates = {
        target,
        static_cast<size_t>(4) * 1024 * 1024,
        static_cast<size_t>(1) * 1024 * 1024,
        static_cast<size_t>(256) * 1024,
        hdr_aligned,
    };
    for (size_t reserve : candidates) {
        // Too small compared with the existing file content: do not try,
        // otherwise there is SIGBUS on pages beyond the mmap end.
        if (reserve < static_cast<size_t>(st.st_size)) { continue; }
        if (static_cast<size_t>(st.st_size) < reserve) {
            if (ftruncate(kv->wal_fd, static_cast<off_t>(reserve)) != 0) {
                continue;  // try next, smaller candidate
            }
        }
        void* const p = mmap(nullptr, reserve,
                       PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_NORESERVE,
                       kv->wal_fd, 0);
        if (p != MAP_FAILED) {
            kv->wal_mmap      = p;
            kv->wal_mmap_size = reserve;
            AimlKvWalHeader hdr;
            aiml::rt::mem_copy(&hdr, p, sizeof(hdr));
            kv->wal_used = (hdr.wal_used >= sizeof(hdr)) ? hdr.wal_used : sizeof(hdr);
            return true;
        }
        // mmap failed: reset the file size and try the next candidate
        if (static_cast<size_t>(st.st_size) < reserve) {
            static_cast<void>(ftruncate(kv->wal_fd, st.st_size));
        }
    }
    aiml::rt::err_print(
        "[AionDB] FATAL: mmap failed for '%s' at all candidate sizes "
        "(target=%zu bytes; min=%zu bytes; errno=%d) — likely RLIMIT_AS or "
        "virt-fragmentation. Aborting to avoid silent data loss.\n",
        kv->wal_path.c_str(), target, hdr_aligned, aiml::rt::last_error());
    _exit(1);  // strict: no silent skip — the caller would otherwise ignore nullptr
}

// Grow via ftruncate + mremap(MREMAP_MAYMOVE).
// First tries doubling; on ENOMEM (typically due to
// virtual address space fragmentation, RLIMIT_AS or vm.max_map_count)
// degrades in several steps: 2x → +50% → +25% → +64 MB → +16 MB.
// The mapping pointer can change → write helpers re-read `kv->wal_mmap`
// after every append, index offsets are file-relative.
namespace {
static bool kv_mmap_grow(AimlKv* kv, size_t need_size) {
    if (kv->wal_mmap == nullptr) { return false; }
    const size_t cur = kv->wal_mmap_size;
    if (need_size <= cur) { return true; }

    // Candidate sizes, from the most optimistic to the most conservative step.
    const std::array<size_t, 6> candidates = {
        cur * 2,
        cur + cur / 2,
        cur + cur / 4,
        cur + static_cast<size_t>(64) * 1024 * 1024,
        cur + static_cast<size_t>(16) * 1024 * 1024,
        cur + static_cast<size_t>(4)  * 1024 * 1024,
    };
    for (size_t cand : candidates) {
        if (cand < need_size) { continue; }  // must cover at least the target
        if (cand <= cur) { continue; }       // must grow strictly
        if (ftruncate(kv->wal_fd, static_cast<off_t>(cand)) != 0) { continue; }
        void* const p = mremap(kv->wal_mmap, kv->wal_mmap_size, cand, MREMAP_MAYMOVE);
        if (p == MAP_FAILED) {
            // reset the file size, try the next smaller candidate
            static_cast<void>(ftruncate(kv->wal_fd, static_cast<off_t>(cur)));
            continue;
        }
        kv->wal_mmap      = p;
        kv->wal_mmap_size = cand;
        return true;
    }
    // Last fallback: explicit munmap → ftruncate → mmap.
    // mremap(MREMAP_MAYMOVE) briefly needs DOUBLE the virtual memory
    // (old + new range at the same time). With extreme fragmentation
    // this fails. An explicit unmap-then-mmap cycle has no
    // dual-allocation moment — the kernel can place the new range freely.
    // The data is preserved by the file backing.
    for (size_t cand : candidates) {
        if (cand < need_size) { continue; }
        if (cand <= cur) { continue; }
        const size_t old_size = kv->wal_mmap_size;
        static_cast<void>(munmap(kv->wal_mmap, old_size));
        kv->wal_mmap = nullptr;
        if (ftruncate(kv->wal_fd, static_cast<off_t>(cand)) != 0) {
            // Try to restore the old mapping
            kv->wal_mmap = mmap(nullptr, old_size, PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_NORESERVE, kv->wal_fd, 0);
            if (kv->wal_mmap == MAP_FAILED) { kv->wal_mmap = nullptr; }
            kv->wal_mmap_size = (kv->wal_mmap != nullptr ? old_size : 0);
            continue;
        }
        void* const p = mmap(nullptr, cand, PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_NORESERVE, kv->wal_fd, 0);
        if (p == MAP_FAILED) {
            static_cast<void>(ftruncate(kv->wal_fd, static_cast<off_t>(old_size)));
            kv->wal_mmap = mmap(nullptr, old_size, PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_NORESERVE, kv->wal_fd, 0);
            if (kv->wal_mmap == MAP_FAILED) { kv->wal_mmap = nullptr; }
            kv->wal_mmap_size = (kv->wal_mmap != nullptr ? old_size : 0);
            continue;
        }
        kv->wal_mmap      = p;
        kv->wal_mmap_size = cand;
        return true;
    }
    aiml::rt::err_print(
        "[AionDB] FATAL: kv_mmap_grow exhausted all strategies for '%s' "
        "(cur=%zu, need=%zu) — virt-fragmentation or RLIMIT_AS reached. "
        "Workaround: reduce n_workers or increase the AS limit.\n",
        kv->wal_path.c_str(), cur, need_size);
    return false;
}

// Writes the current wal_used value into the header and syncs only the first page.
static void kv_mmap_persist_used(const AimlKv* kv) {
    if (!(kv->wal_mmap == nullptr)) {
        AimlKvWalHeader* const hdr = static_cast<AimlKvWalHeader*>(kv->wal_mmap);
        hdr->wal_used = kv->wal_used;
        intptr_t page = sysconf(_SC_PAGESIZE);
        if (page <= 0) { page = 4096; }
        // Best effort: MS_ASYNC only schedules the write-back; munmap/fsync persist the page anyway.
        static_cast<void>(msync(kv->wal_mmap, static_cast<size_t>(page), MS_ASYNC));
    }
}

// Releases the mmap (e.g. before a compaction rewrite or on kv_clear).
static void kv_mmap_detach(AimlKv* kv) {
    if (kv->wal_mmap != nullptr) {
        static_cast<void>(munmap(kv->wal_mmap, kv->wal_mmap_size));
        kv->wal_mmap      = nullptr;
        kv->wal_mmap_size = 0;
    }
}

#endif

// Makes room for a whole record.  `val` may point INTO the mapping (a value read from
// this Kv and written under another key): a grow can move the mapping, so the pointer
// moves along.
static void kv_wal_reserve(AimlKv* kv, uint64_t rec_bytes, const void** val) {
    if (kv->wal_mmap == nullptr || kv->wal_used + rec_bytes <= kv->wal_mmap_size) { return; }
    const uintptr_t base = reinterpret_cast<uintptr_t>(kv->wal_mmap);
    const uintptr_t at   = val != nullptr ? reinterpret_cast<uintptr_t>(*val) : 0;
    const bool inside    = at >= base && at < base + kv->wal_mmap_size;
    if (!kv_mmap_grow(kv, static_cast<size_t>(kv->wal_used + rec_bytes))) { _exit(1); }
    if (inside) { *val = &static_cast<const char*>(kv->wal_mmap)[at - base]; }
}

// Reserves n bytes in the mmap and copies src into it. The caller holds kv->mtx.
// On reserve overflow: kv_mmap_grow() doubles via ftruncate+mremap.
static void kv_mmap_append(AimlKv* kv, const void* src, size_t n) {
    if (!(kv->wal_mmap == nullptr)) {
        if (kv->wal_used + n > kv->wal_mmap_size) {
            if (!kv_mmap_grow(kv, kv->wal_used + n)) {
                // kv_mmap_grow has already logged FATAL — abort
                _exit(1);
            }
        }
        aiml::rt::mem_copy(&static_cast<char*>(kv->wal_mmap)[kv->wal_used], src, n);
        kv->wal_used += n;
    }
}

// ── Compaction on grow (spec/31 §6.3.1) ─────────────────────────────────────
// The WAL is append-only: every set of an existing key leaves the old record
// behind as dead bytes.  A long-running process that keeps overwriting the same
// few keys (a game server saving its match states) therefore grew its WAL --
// file AND resident set, the WAL is mmap'd -- without bound until the next
// manual db.checkpoint, which nobody calls in a server loop.
//
// Rule: when the next record would force the mmap to grow AND at least half of
// what is in the WAL is dead, the WAL is compacted instead (the same rewrite as
// kv.checkpoint).  That is exactly the moment at which kv_mmap_grow may move the
// mapping anyway (MREMAP_MAYMOVE), so no pointer that was valid before becomes
// invalid in a new place (spec/31 §6.7 table).  The cost of a compaction is the
// live bytes, which by the rule are at most the dead bytes written since the
// last one: amortised O(1) per written byte.
static void kv_checkpoint_locked(AimlKv* kv);   // forward decl, defined with kv.checkpoint

// Bytes the live records would occupy in a freshly written WAL.
static uint64_t kv_live_record_bytes(const AimlKv* kv) {
    uint64_t live = 0;
    for (uint64_t i = 0; i < kv->idx_count; i++) {
        const AimlKvIdxEntry& e = kv->idx_entries[i];
        std::string k(&kv->idx_keys[e.key_off], e.key_len);
        if (kv->index.find(k) != kv->index.end()) { continue; }   // shadowed by the overflow
        live += 9U + e.key_len + e.val_len;
    }
    for (const auto& [k, loc] : kv->index) {
        if (loc.offset == KV_IDX_TOMB) { continue; }
        live += 9U + k.size() + loc.length;
    }
    return live;
}

// Would appending `rec_bytes` grow the mmap while at least half of the WAL is dead?
static bool kv_wal_should_compact(const AimlKv* kv, uint64_t rec_bytes) {
    bool ret_val{};
    if (!kv->persistent || kv->compacting || kv->wal_mmap == nullptr || kv->wal_fd < 0) {
        ret_val = false;
    } else {
        if (kv->wal_used + rec_bytes <= kv->wal_mmap_size) {
            ret_val = false;
        } else {
            const uint64_t live = kv_live_record_bytes(kv) + sizeof(AimlKvWalHeader);
            ret_val = (live + rec_bytes) * 2 <= kv->wal_used;
        }
    }
    return ret_val;
}

// Compacts before a record is appended.  `key` and `val` may point INTO the old
// mapping (a value read from this Kv and written back under another key): they
// are copied into `key_hold` / `val_hold` first, because the old mapping is gone
// after the rewrite.  The caller holds kv->mtx.
static void kv_wal_compact_before_append(AimlKv* kv, const char** key, const void** val,
                                         uint32_t val_bytes, std::string& key_hold,
                                         std::vector<uint8_t>& val_hold) {
    key_hold.assign(*key);
    *key = key_hold.c_str();
    if (val != nullptr && *val != nullptr && val_bytes > 0) {
        const uint8_t* const src = static_cast<const uint8_t*>(*val);
        val_hold.assign(src, &src[val_bytes]);
        *val = val_hold.data();
    }
    kv_checkpoint_locked(kv);
    kv->compactions++;
}

// Write a SET record: op(1) + key_len(4) + key + val_bytes(4) + val
static void kv_wal_write_set(AimlKv* kv, const char* key, const void* val, uint32_t val_bytes) {
    std::string key_hold;
    std::vector<uint8_t> val_hold;
    if (kv_wal_should_compact(kv, 9U + aiml::rt::str_length(key) + val_bytes)) {
        kv_wal_compact_before_append(kv, &key, &val, val_bytes, key_hold, val_hold);
    }
    uint32_t key_len = static_cast<uint32_t>(aiml::rt::str_length(key));
    kv_wal_reserve(kv, 9U + static_cast<uint64_t>(key_len) + val_bytes, &val);
#ifdef __EMSCRIPTEN__
    if (!kv->compacting) {
        aiml_db_web_put(kv->store_name.c_str(), key, key_len, val, val != nullptr ? val_bytes : 0, false);
    }
#endif
    kv_mmap_append(kv, &KV_WAL_SET, 1);
    kv_mmap_append(kv, &key_len,    4);
    kv_mmap_append(kv,  key,        key_len);
    kv_mmap_append(kv, &val_bytes,  4);
    if (val_bytes > 0 && val != nullptr) { kv_mmap_append(kv, val, val_bytes); }
}

// Write a SET_BLOB record: same format as SET but op=3 (raw binary on replay)
static void kv_wal_write_set_blob(AimlKv* kv, const char* key, const void* val, uint32_t val_bytes) {
    std::string key_hold;
    std::vector<uint8_t> val_hold;
    if (kv_wal_should_compact(kv, 9U + aiml::rt::str_length(key) + val_bytes)) {
        kv_wal_compact_before_append(kv, &key, &val, val_bytes, key_hold, val_hold);
    }
    uint32_t key_len = static_cast<uint32_t>(aiml::rt::str_length(key));
    kv_wal_reserve(kv, 9U + static_cast<uint64_t>(key_len) + val_bytes, &val);
#ifdef __EMSCRIPTEN__
    if (!kv->compacting) {
        aiml_db_web_put(kv->store_name.c_str(), key, key_len, val, val != nullptr ? val_bytes : 0, true);
    }
#endif
    kv_mmap_append(kv, &KV_WAL_SET_BLOB, 1);
    kv_mmap_append(kv, &key_len,    4);
    kv_mmap_append(kv,  key,        key_len);
    kv_mmap_append(kv, &val_bytes,  4);
    if (val_bytes > 0 && val != nullptr) { kv_mmap_append(kv, val, val_bytes); }
}

// Write a DELETE record: op(1) + key_len(4) + key
static void kv_wal_write_delete(AimlKv* kv, const char* key) {
    std::string key_hold;
    std::vector<uint8_t> val_hold;
    if (kv_wal_should_compact(kv, 5U + aiml::rt::str_length(key))) {
        kv_wal_compact_before_append(kv, &key, nullptr, 0, key_hold, val_hold);
    }
    uint32_t key_len = static_cast<uint32_t>(aiml::rt::str_length(key));
#ifdef __EMSCRIPTEN__
    if (!kv->compacting) { aiml_db_web_del(kv->store_name.c_str(), key, key_len); }
#endif
    kv_mmap_append(kv, &KV_WAL_DELETE, 1);
    kv_mmap_append(kv, &key_len,       4);
    kv_mmap_append(kv,  key,           key_len);
}

// Helper: free decoded_cache entry and remove it from cache + LRU.
static void kv_decoded_evict(AimlKv* kv, const std::string& key) {
    auto dc = kv->decoded_cache.find(key);
    if (dc != kv->decoded_cache.end()) {
        aiml_ser_free_decoded(dc->second.data(), kv->ser_nodes, kv->ser_n);
        kv->decoded_cache.erase(dc);
    }
    auto pos = kv->decoded_lru_pos.find(key);
    if (pos != kv->decoded_lru_pos.end()) {
        kv->decoded_lru.erase(pos->second);
        kv->decoded_lru_pos.erase(pos);
    }
}

// Mark key as most-recently-used. Caller has already inserted into decoded_cache.
// Splices existing list entry to front, or push_front if new.
// Returns nothing — caller must update decoded_lru_pos[key].
static void kv_decoded_touch(AimlKv* kv, const std::string& key) {
    auto pos = kv->decoded_lru_pos.find(key);
    if (pos != kv->decoded_lru_pos.end()) {
        // Existing → splice to front
        kv->decoded_lru.splice(kv->decoded_lru.begin(), kv->decoded_lru, pos->second);
    } else {
        // New → push_front, record iterator
        kv->decoded_lru.push_front(key);
        kv->decoded_lru_pos[key] = kv->decoded_lru.begin();
    }
}

// Free all decoded entries and clear LRU bookkeeping. Used by evict/clear/reload.
static void kv_decoded_clear_all(AimlKv* kv) {
    if (kv->ser_nodes != nullptr) {
        for (auto& [k, v] : kv->decoded_cache) {
            aiml_ser_free_decoded(v.data(), kv->ser_nodes, kv->ser_n);
        }
    }
    kv->decoded_cache.clear();
    kv->decoded_lru.clear();
    kv->decoded_lru_pos.clear();
}

// After inserting a fresh decoded entry, evict the oldest entries until
// the cache is within MAX_DECODED_LRU. Frees decoded heap data.
//
// spec/31 §6.7.3 rule 1: the MRU entry stays — that is the slot that the
// running `get`/`get_copy` has just created and will return.  `size() > 1`
// instead of `!empty()`: if the cache once ran over the limit without the
// LRU list knowing about it, emptying the list NEVER brings the loop under the
// bound — it then took the whole list along, the just-inserted entry last,
// and the caller got a pointer into a freed slot (cai 2026-11-04:
// SIGSEGV in enc <- aiml_ser_deep_copy, strlen on a released string).
static void kv_decoded_lru_trim(AimlKv* kv) {
    // Maximum number of typed entries decoded at the same time in the cache.
    // A bounded LRU (step 7) prevents unbounded growth of
    // `decoded_cache`. Pointers from `kv.get` become invalid when their entry
    // drops out of the cache — documented in spec/migration/aiondb_kv_mmap_refactor.md.
    static constexpr size_t MAX_DECODED_LRU = 1024;
    while (kv->decoded_cache.size() > MAX_DECODED_LRU
           && kv->decoded_lru.size() > 1) {
        const std::string old_key = kv->decoded_lru.back();
        auto dc = kv->decoded_cache.find(old_key);
        if (dc != kv->decoded_cache.end()) {
            aiml_ser_free_decoded(dc->second.data(), kv->ser_nodes, kv->ser_n);
            kv->decoded_cache.erase(dc);
        }
        kv->decoded_lru_pos.erase(old_key);
        kv->decoded_lru.pop_back();
    }
}

static void kv_wal_replay(AimlKv* kv, size_t from = 0);  // forward decl

// Write a fresh header to an empty WAL file. fd is left positioned right
// after the header. Returns true on success.
namespace {
static bool kv_wal_init_header(int32_t fd, bool typed, int64_t val_size) {
    AimlKvWalHeader hdr = {};
    aiml::rt::mem_copy(hdr.magic.data(), KV_WAL_MAGIC.data(), 8);
    hdr.version  = KV_WAL_VERSION;
    hdr.flags    = typed ? KV_WAL_FLAG_TYPED : 0U;
    hdr.val_size = val_size;
    hdr.wal_used = sizeof(hdr);
    bool ret_val = false;
    if (!(lseek(fd, 0, SEEK_SET) < 0)) {
        const ssize_t n = write(fd, &hdr, sizeof(hdr));
        if (!(n != static_cast<ssize_t>(sizeof(hdr)))) {
            ret_val = fsync(fd) == 0;
        }
    }
    return ret_val;
}

// <name>.kvwal → <name>.kvlayout (spec/31 §7).
static std::string kv_layout_path(const std::string& wal_path) {
    return wal_path.substr(0, wal_path.size() - (sizeof(".kvwal") - 1)) + ".kvlayout";
}

// Validate the header of an existing WAL file. On magic/version mismatch,
// prints a fatal message and exits — old-format files are unrecoverable.
// Returns true if the header is well-formed.
static bool kv_wal_check_header(int32_t fd, const std::string& path,
                                bool want_typed, int64_t want_val_size) {
    AimlKvWalHeader hdr;
    if (lseek(fd, 0, SEEK_SET) < 0) { return false; }
    const ssize_t n = read(fd, &hdr, sizeof(hdr));
    if (n != static_cast<ssize_t>(sizeof(hdr))) {
        aiml::rt::err_print(
            "[AionDB] FATAL: KV file '%s' too short for header (got %zd bytes).\n"
            "[AionDB] FATAL: Likely an old-format file. Delete it and re-create:\n"
            "[AionDB] FATAL:   rm '%s'\n",
            path.c_str(), n, path.c_str());
        _exit(1);
    }
    if (aiml::rt::mem_compare(hdr.magic.data(), KV_WAL_MAGIC.data(), 8) != 0) {
        aiml::rt::err_print(
            "[AionDB] FATAL: KV file '%s' has invalid magic (expected 'AIMLKVWL').\n"
            "[AionDB] FATAL: This is an old-format file. Delete it and re-create:\n"
            "[AionDB] FATAL:   rm '%s'\n",
            path.c_str(), path.c_str());
        _exit(1);
    }
    if (hdr.version != KV_WAL_VERSION) {
        aiml::rt::err_print(
            "[AionDB] FATAL: KV file '%s' has unsupported version %u (this build supports %u).\n"
            "[AionDB] FATAL:   rm '%s'\n",
            path.c_str(), hdr.version, KV_WAL_VERSION, path.c_str());
        _exit(1);
    }
    // spec/31 §6.10: the header carries typing and val_size of the CREATING
    // open.  A deviation is reported, but NOT turned into an abort:
    // an appended field (§7 schema evolution) changes val_size legitimately, and
    // on read the blob fingerprint says what to do with old records.
    // A different value type, on the other hand, is an error -- kv_guard_reopen catches it
    // as soon as the same store is opened twice in the same process.
    const bool have_typed = (hdr.flags & KV_WAL_FLAG_TYPED) != 0;
    // With a stored layout aiml_db_kv_layout says exactly what has changed (spec/31 §7).
    const bool layout_known = access(kv_layout_path(path).c_str(), F_OK) == 0;
    if (!layout_known && (have_typed != want_typed || hdr.val_size != want_val_size)) {
        aiml::rt::err_print(
            "[AionDB] WARN: KV file '%s' was created %s with val_size=%lld, now opened %s with "
            "val_size=%lld (spec/31 §6.10).  An appended field changes val_size legitimately; a "
            "different value TYPE does not -- check the declared Kv<K:V> against this store name.\n",
            path.c_str(), have_typed ? "typed" : "raw", static_cast<long long>(hdr.val_size),
            want_typed ? "typed" : "raw", static_cast<long long>(want_val_size));
    }
    return true;
}

// Open a KV WAL file and either initialize a fresh header (empty file) or
// validate an existing one. Returns fd on success, -1 if open() itself
// failed. On header-mismatch this function does not return — it _exit()s.
static int32_t kv_wal_open_with_header(const std::string& path, bool typed,
                                    int64_t val_size) {
    const int32_t fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (fd < 0) { return -1; }
    struct stat st;
    if (fstat(fd, &st) != 0) { static_cast<void>(close(fd)); return -1; }
    if (st.st_size == 0) {
        if (!kv_wal_init_header(fd, typed, val_size)) { static_cast<void>(close(fd)); return -1; }
    } else {
        // spec/31 §6.10: check the header against what is requested (loud, not fatal).
        // Does not return on magic/version mismatch; false means the header could not be read.
        if (!kv_wal_check_header(fd, path, typed, val_size)) { static_cast<void>(close(fd)); return -1; }
    }
    return fd;
}
}  // namespace

// (kv_lazy_reload removed in step 5: evict no longer clears the index, so
//  reads find offsets directly and the kernel re-faults pages on access.)

// Replay WAL records, starting right after the file header.
// Populates kv->index (offset+length) without copying values — all reads
// go through the mmap. For typed: decoded_cache is invalidated per key.
// Secondary index dumps (spec/45 "Persistence").  They live with the index code further
// down, but are called from up here -- checkpoint writes them, clear
// deletes them.  Both callers hold kv->mtx.
static void kv_sidx_write_all(AimlKv* kv);
static void kv_sidx_unlink_all(AimlKv* kv);
}  // namespace

// ── Index-Dump: Lesen (spec/31 §6.2.1) ─────────────────────────────────────

// Lexicographic like std::string: common part, then the length.  Must
// match the sort order used when writing, otherwise the binary search finds
// nothing -- and does so silently.
namespace {
static inline int32_t kv_idx_cmp(const char* a, size_t alen, const char* b, size_t blen) {
    const size_t n = alen < blen ? alen : blen;
    const int32_t c = n != 0 ? aiml::rt::mem_compare(a, b, n) : 0;
    int32_t ret_val{};
    if (c != 0) {
        ret_val = c;
    } else {
        if (alen == blen) {
            ret_val = 0;
        } else {
            ret_val = alen < blen ? -1 : 1;
        }
    }
    return ret_val;
}

// Fingerprint over EXACTLY the range the dump describes.  Appending
// lies beyond it and does not change it -- only that way does the overflow path stay
// usable.  Deterministic and integer-only, so that writing and checking yield
// the same value on every machine.
static uint64_t kv_idx_fingerprint(const uint8_t* base, size_t start, size_t end) {
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; i++) { h ^= static_cast<uint64_t>(p[i]); h *= 1099511628211ULL; }
    };
    uint64_t ret_val{};
    if (end <= start) {
        ret_val = h;
    } else {
        const size_t len = end - start;
        const uint64_t seed = static_cast<uint64_t>(len);
        mix(reinterpret_cast<const uint8_t*>(&seed), sizeof(seed));
        const size_t CH = 4096;
        if (len <= 64 * 1024) {
            mix(&base[start], len);
            ret_val = h;
        } else {
            for (uint32_t i = 0; i < 16; i++) {
                const size_t off = start + static_cast<size_t>(((static_cast<uint64_t>(i) * static_cast<uint64_t>((len - CH))) / 15ULL));
                mix(&base[off], CH);
            }
            ret_val = h;
        }
    }
    return ret_val;
}
}  // namespace

static void kv_idx_detach(AimlKv* kv) {
    if (kv->idx_mmap != nullptr) { static_cast<void>(munmap(kv->idx_mmap, kv->idx_mmap_size)); }
    kv->idx_mmap      = nullptr;
    kv->idx_mmap_size = 0;
    kv->idx_entries   = nullptr;
    kv->idx_keys      = nullptr;
    kv->idx_count     = 0;
}

// Check and map the dump.  Returns the high-water mark from which the WAL still
// has to be replayed, or 0 if there is no usable dump.  The
// dump is NEVER authoritative over the WAL: every doubt costs a full
// replay, never wrong data.
namespace {
static uint64_t kv_idx_try_load(AimlKv* kv) {
    kv_idx_detach(kv);
    if (!kv->index_dump || kv->idx_path.empty() || kv->wal_mmap == nullptr) { return 0; }
    const int32_t fd = open(kv->idx_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) { return 0; }
    struct stat st{};
    if (fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < sizeof(AimlKvIdxHeader)) { static_cast<void>(close(fd)); return 0; }
    void* m = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    static_cast<void>(close(fd));
    if (m == MAP_FAILED) { return 0; }
    const size_t msize = static_cast<size_t>(st.st_size);
    const AimlKvIdxHeader* const h = static_cast<const AimlKvIdxHeader*>(m);
    auto verwerfen = [&](void) -> uint64_t { static_cast<void>(munmap(m, msize)); return 0; };

    if (aiml::rt::mem_compare(h->magic.data(), KV_IDX_MAGIC.data(), 8) != 0)      { return verwerfen(); }
    if (h->version != KV_IDX_VERSION)                { return verwerfen(); }
    if (h->val_size != kv->val_size)                 { return verwerfen(); }
    if (h->wal_used < sizeof(AimlKvWalHeader))       { return verwerfen(); }
    if (h->wal_used > kv->wal_mmap_size)             { return verwerfen(); }

    // Read the WAL version from its header.
    const AimlKvWalHeader* const wh = static_cast<const AimlKvWalHeader*>(kv->wal_mmap);
    if (h->wal_version != wh->version)               { return verwerfen(); }

    // File identity: the checkpoint writes the WAL as a temp file and moves it
    // over with rename, so the inode changes exactly when
    // the offsets shift.
    struct stat ws{};
    if (fstat(kv->wal_fd, &ws) != 0)                 { return verwerfen(); }
    if (static_cast<uint64_t>(ws.st_dev) != h->wal_dev)           { return verwerfen(); }
    if (static_cast<uint64_t>(ws.st_ino) != h->wal_ino)           { return verwerfen(); }

    // Content: also catches `cp foreign target`, which keeps the target's inode.
    const uint64_t fp = kv_idx_fingerprint(static_cast<const uint8_t*>(kv->wal_mmap),
                                           sizeof(AimlKvWalHeader), static_cast<size_t>(h->wal_used));
    if (fp != h->wal_fp)                             { return verwerfen(); }

    // Check the layout BEFORE pointers are set: the entry array and
    // the key block must fit into the file.  Too small a count would be
    // harmless, too large a one would read beyond the end of the file.
    const uint64_t count  = h->count;
    const size_t   arr_at = sizeof(AimlKvIdxHeader);
    if (msize < arr_at) { return verwerfen(); }
    if (count > (msize - arr_at) / sizeof(AimlKvIdxEntry)) { return verwerfen(); }
    const size_t keys_at = arr_at + static_cast<size_t>(count) * sizeof(AimlKvIdxEntry);
    if (keys_at > msize) { return verwerfen(); }

    const AimlKvIdxEntry* const ents = reinterpret_cast<const AimlKvIdxEntry*>((&static_cast<const char*>(m)[arr_at]));
    const char* const keys = &static_cast<const char*>(m)[keys_at];
    const size_t keys_len = msize - keys_at;
    // Every key must lie in the block, every value in the WAL.
    for (uint64_t i = 0; i < count; i++) {
        const AimlKvIdxEntry& e = ents[i];
        if (static_cast<size_t>(e.key_off) > keys_len || static_cast<size_t>(e.key_len) > keys_len - e.key_off) { return verwerfen(); }
        if (e.val_off > h->wal_used || static_cast<uint64_t>(e.val_len) > h->wal_used - e.val_off) { return verwerfen(); }
    }

    kv->idx_mmap      = m;
    kv->idx_mmap_size = msize;
    kv->idx_entries   = ents;
    kv->idx_keys      = keys;
    kv->idx_count     = count;
    return h->wal_used;
}

// Binary search in the mapped dump -- no build-up, no allocation.
static bool kv_idx_find(const AimlKv* kv, const char* key, size_t key_len, AimlKvValueLoc* out) {
    if (kv->idx_entries == nullptr || kv->idx_count == 0) { return false; }
    uint64_t lo = 0;
    uint64_t hi = kv->idx_count;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        const AimlKvIdxEntry& e = kv->idx_entries[mid];
        const int32_t c = kv_idx_cmp(&kv->idx_keys[e.key_off], e.key_len, key, key_len);
        if (c == 0) { if (out != nullptr) { *out = AimlKvValueLoc{e.val_off, e.val_len}; } return true; }
        if (c < 0) { lo = mid + 1; } else { hi = mid; }
    }
    return false;
}

// Overflow first, then the dump.  A tombstone in the overflow hides the dump.
static bool kv_lookup(AimlKv* kv, const char* key, size_t key_len, AimlKvValueLoc* out) {
    const std::string k(key, key_len);
    auto it = kv->index.find(k);
    if (it != kv->index.end()) {
        if (it->second.offset == KV_IDX_TOMB) { return false; }
        if (out != nullptr) { *out = it->second; }
        return true;
    }
    return kv_idx_find(kv, key, key_len, out);
}
static inline bool kv_lookup(AimlKv* kv, const std::string& k, AimlKvValueLoc* out) {
    return kv_lookup(kv, k.data(), k.size(), out);
}
static inline bool kv_lookup(AimlKv* kv, const char* key, AimlKvValueLoc* out) {
    return kv_lookup(kv, key, key != nullptr ? aiml::rt::str_length(key) : 0, out);
}

// ── Index dump: writing (spec/31 §6.2.1) ───────────────────────────────────
// Only at checkpoint.  There the WAL is rewritten, all offsets
// change.  `items` carries ALL live entries; the pointers must live until
// return.  Return true = the file is in place.  false does not mean
// "data lost" but "no dump": the next start is slow, not
// wrong -- but then the caller must carry the overflow (spec/31 §6.2.1,
// "After the checkpoint the store gives up its RAM index", fallback).
static bool kv_idx_write_items(
        AimlKv* kv,
        std::vector<std::pair<std::string, AimlKvValueLoc>>& items) {
    if (!kv->index_dump || kv->idx_path.empty()) { return false; }
    if (kv->wal_fd < 0 || kv->wal_mmap == nullptr) { return false; }

    size_t key_bytes = 0;
    for (auto& it : items) { key_bytes += it.first.size(); }
    // key_off is 32 bits.  With more than 4 GiB of key bytes there is no
    // dump -- better no dump than a silent overflow.
    if (key_bytes > 0xFFFFFFFFULL) { return false; }
    // Sorted on the list itself, not on a pointer list next to it.
    std::sort(items.begin(), items.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    const std::string tmp = kv->idx_path + ".tmp";
    static_cast<void>(unlink(tmp.c_str()));
    int32_t fd = open(tmp.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (fd < 0) { return false; }

    struct stat ws{};
    if (fstat(kv->wal_fd, &ws) != 0) { static_cast<void>(close(fd)); static_cast<void>(unlink(tmp.c_str())); return false; }

    AimlKvIdxHeader h{};
    aiml::rt::mem_copy(h.magic.data(), KV_IDX_MAGIC.data(), 8);
    h.version     = KV_IDX_VERSION;
    h.wal_version = (static_cast<const AimlKvWalHeader*>(kv->wal_mmap))->version;
    h.val_size    = kv->val_size;
    h.wal_used    = kv->wal_used;
    h.wal_dev     = static_cast<uint64_t>(ws.st_dev);
    h.wal_ino     = static_cast<uint64_t>(ws.st_ino);
    h.wal_fp      = kv_idx_fingerprint(static_cast<const uint8_t*>(kv->wal_mmap),
                                       sizeof(AimlKvWalHeader), static_cast<size_t>(kv->wal_used));
    h.count       = static_cast<uint64_t>(items.size());

    bool ok = (write(fd, &h, sizeof(h)) == static_cast<ssize_t>(sizeof(h)));

    // Entries, then the key block in the same order.  Both
    // run through a 1 MiB buffer: an entry vector of its own would, with
    // millions of keys, be a third copy of the same list, and exactly these
    // copies are what §6.2.1 "After the checkpoint" is meant to save.
    std::string buf;
    buf.reserve(1U << 20);
    auto spuel = [&](bool erzwingen) {
        if (!ok) { return; }
        if (!erzwingen && buf.size() < (1U << 20)) { return; }
        if (!buf.empty()) {
            if (write(fd, buf.data(), buf.size()) != static_cast<ssize_t>(buf.size())) { ok = false; }
        }
        buf.clear();
    };
    uint32_t key_off = 0;
    for (auto& it : items) {
        if (!ok) { break; }
        AimlKvIdxEntry e{};
        e.val_off = it.second.offset;
        e.val_len = it.second.length;
        e.key_off = key_off;
        e.key_len = static_cast<uint32_t>(it.first.size());
        e.pad     = 0;
        buf.append(reinterpret_cast<const char*>(&e), sizeof(e));
        spuel(false);
        key_off += static_cast<uint32_t>(it.first.size());
    }
    spuel(true);
    for (auto& it : items) {
        if (!ok) { break; }
        buf.append(it.first);
        spuel(false);
    }
    spuel(true);
    if (ok) { ok = fsync(fd) == 0; }
    if (!ok) { static_cast<void>(close(fd)); static_cast<void>(unlink(tmp.c_str())); return false; }
    static_cast<void>(close(fd));
    // Link in atomically, as the checkpoint does with the WAL: a half-written
    // dump must never stand under the name.
    if (aiml::rt::file_rename(tmp.c_str(), kv->idx_path.c_str()) != 0) {
        static_cast<void>(unlink(tmp.c_str()));
        return false;
    }
    return true;
}


// ALL live entries: overflow (without tombstones), then the dump (without those hidden by the
// overflow).  Whoever iterates over a persistent Kv MUST use this and
// not kv->index: with a dump the overflow only holds what has been written since the
// last checkpoint -- for a freshly opened store
// therefore nothing.  Exactly this is where filling the secondary indexes first
// failed (0 instead of 682593 facts, measured 2026-11-06).
template <typename F>
static void kv_for_each_live(AimlKv* kv, F&& fn) {
    for (auto& kvp : kv->index) {
        if (kvp.second.offset == KV_IDX_TOMB) { continue; }
        fn(kvp.first, kvp.second);
    }
    for (uint64_t i = 0; i < kv->idx_count; i++) {
        const AimlKvIdxEntry& de = kv->idx_entries[i];
        std::string key(&kv->idx_keys[de.key_off], de.key_len);
        if (kv->index.find(key) != kv->index.end()) { continue; }  // Ueberlauf gewinnt
        fn(key, AimlKvValueLoc{de.val_off, de.val_len});
    }
}

// Count live entries.  Without a dump it is the size of the overflow, with
// a dump the dump's count, corrected by the entries the overflow hides
// or adds.
static int32_t kv_live_count(AimlKv* kv) {
    int32_t ret_val{};
    if (kv->idx_entries == nullptr) {
        ret_val = static_cast<int32_t>(kv->index.size());
    } else {
        int64_t n = static_cast<int64_t>(kv->idx_count);
        for (auto& kvp : kv->index) {
            const bool im_dump = kv_idx_find(kv, kvp.first.data(), kvp.first.size(), nullptr);
            if (kvp.second.offset == KV_IDX_TOMB) { if (im_dump) { n--; } }
            else if (!im_dump) { n++; } else {
                // No other case.
            }
        }
        ret_val = n < 0 ? 0 : static_cast<int32_t>(n);
    }
    return ret_val;
}

// Fallback route: build the index with read() if there is no mmap.
static void kv_wal_replay_fd(AimlKv* kv) {
    static_cast<void>(lseek(kv->wal_fd, static_cast<off_t>(sizeof(AimlKvWalHeader)), SEEK_SET));
    off_t last_good_pos = static_cast<off_t>(sizeof(AimlKvWalHeader));
    while (true) {
        uint8_t op{};
        if (read(kv->wal_fd, &op, 1) != 1) { break; }
        uint32_t key_len{};
        if (read(kv->wal_fd, &key_len, 4) != 4) { break; }
        std::string key(key_len, '\0');
        if (static_cast<uint32_t>(read(kv->wal_fd, key.data(), key_len)) != key_len) { break; }
        if (op == KV_WAL_SET || op == KV_WAL_SET_BLOB) {
            uint32_t val_bytes{};
            if (read(kv->wal_fd, &val_bytes, 4) != 4) { break; }
            const off_t value_offset = lseek(kv->wal_fd, 0, SEEK_CUR);
            if (op == KV_WAL_SET_BLOB) { kv->blob_only = true; }
            if (kv->ser_nodes != nullptr) { kv_decoded_evict(kv, key); }
            // Skip values — the index is enough; reads point directly into the mmap
            if (lseek(kv->wal_fd, val_bytes, SEEK_CUR) < 0) { break; }
            kv->index[key] = AimlKvValueLoc{ static_cast<uint64_t>(value_offset), val_bytes };
        } else if (op == KV_WAL_DELETE) {
            auto it = kv->index.find(key);
            if (it != kv->index.end()) {
                if (kv->ser_nodes != nullptr) { kv_decoded_evict(kv, key); }
                kv->index.erase(it);
            }
        } else {
            break; // unknown op
        }
        last_good_pos = lseek(kv->wal_fd, 0, SEEK_CUR);
    }
    kv->wal_used = static_cast<uint64_t>(last_good_pos);
}

// Build the index from the WAL.  The file is already mapped here -- all three
// call sites call kv_mmap_attach before --, so the build runs via the
// mmap pointer.  Until 2026-11-06 this loop read every field with its own read()
// plus lseek: five syscalls per record, with 5.8 million records of a cai subgraph
// around 29 million syscalls for 63 s of start time -- for bytes that were already in
// the address space.  Measured, that was the ENTIRE query time: `graph stats`,
// `ask` and a name lookup were at the same value.
static void kv_wal_replay(AimlKv* kv, size_t from) {
    const uint8_t* const base = static_cast<const uint8_t*>(kv->wal_mmap);
    if (base == nullptr || kv->wal_mmap_size <= sizeof(AimlKvWalHeader)) {
        kv_wal_replay_fd(kv);
        return;
    }
    const size_t n = kv->wal_mmap_size;
    // from > 0: a usable dump covers everything before it, only
    // the rest is replayed (spec/31 §6.2.1).
    size_t p        = from != 0 ? from : sizeof(AimlKvWalHeader);
    if (p < sizeof(AimlKvWalHeader) || p > n) { p = sizeof(AimlKvWalHeader); }
    size_t last_good = p;
    while (p + 5 <= n) {
        const uint8_t op = base[p];
        uint32_t key_len{};
        aiml::rt::mem_copy(&key_len, &base[p + 1], 4);
        const size_t key_at = p + 5;
        if (key_len > n - key_at) { break; }   // abgeschnitten
        if (op == KV_WAL_SET || op == KV_WAL_SET_BLOB) {
            const size_t vb_at = key_at + key_len;
            if (vb_at + 4 > n) { break; }
            uint32_t val_bytes{};
            aiml::rt::mem_copy(&val_bytes, &base[vb_at], 4);
            const size_t value_offset = vb_at + 4;
            if (val_bytes > n - value_offset) { break; }
            std::string key(&reinterpret_cast<const char*>(base)[key_at], key_len);
            if (op == KV_WAL_SET_BLOB) { kv->blob_only = true; }
            if (kv->ser_nodes != nullptr) { kv_decoded_evict(kv, key); }
            kv->index[key] = AimlKvValueLoc{ static_cast<uint64_t>(value_offset), val_bytes };
            p = value_offset + val_bytes;
        } else if (op == KV_WAL_DELETE) {
            std::string key(&reinterpret_cast<const char*>(base)[key_at], key_len);
            if (kv->idx_entries != nullptr) {
                // Dump active: the key can be in it.  Deleting in the
                // overflow would bring it back after a restart --
                // it needs a tombstone that hides the dump.
                if (kv->ser_nodes != nullptr) { kv_decoded_evict(kv, key); }
                kv->index[key] = AimlKvValueLoc{KV_IDX_TOMB, 0};
            } else {
                auto it = kv->index.find(key);
                if (it != kv->index.end()) {
                    if (kv->ser_nodes != nullptr) { kv_decoded_evict(kv, key); }
                    kv->index.erase(it);
                }
            }
            p = key_at + key_len;
        } else {
            break;  // unknown op -- also the zero range of a sparse file
        }
        last_good = p;
    }
    kv->wal_used = static_cast<uint64_t>(last_good);
}
}  // namespace

// Separate _idx entry points instead of a changed signature: getFunction in the
// compiler does NOT check signatures (the first declarer wins), and
// aiml_db_kv_open_persist is also declared in tensor_runtime.cpp.
#ifdef __EMSCRIPTEN__
namespace {
// Reads the records of kv->store_name from IndexedDB into a fresh image.  On failure
// the previous image and index stay as they were.
static bool kv_web_fill(AimlKv* kv) {
    uint8_t* const block = aiml_db_web_load(kv->store_name.c_str());
    if (block == nullptr) {
        char* const why = aiml_db_web_error();
        aiml::rt::err_print("[AionDB] ERROR: cannot read persistent KV '%s' from the browser (%s)\n",
                            kv->store_name.c_str(), why != nullptr ? why : "");
        aiml::rt::mem_release(why);
        return false;
    }
    kv_mmap_detach(kv);
    if (!kv_mmap_attach(kv)) { aiml::rt::mem_release(block); return false; }
    kv_decoded_clear_all(kv);
    kv->index.clear();
    kv->blob_only  = false;
    kv->compacting = true;      // the records come from the store: do not report them back
    uint32_t count = 0;
    aiml::rt::mem_copy(&count, block, 4);
    const uint8_t* at = &block[4];
    for (uint32_t i = 0; i < count; i++) {
        uint32_t key_len = 0;
        uint32_t val_len = 0;
        aiml::rt::mem_copy(&key_len, at, 4);
        aiml::rt::mem_copy(&val_len, &at[4], 4);
        const bool blob = at[8] != 0;
        const std::string key(reinterpret_cast<const char*>(&at[9]), key_len);
        const uint8_t* const val = &at[9U + key_len];
        if (blob) {
            kv->blob_only = true;
            kv_wal_write_set_blob(kv, key.c_str(), val, val_len);
        } else {
            kv_wal_write_set(kv, key.c_str(), val, val_len);
        }
        kv->index[key] = AimlKvValueLoc{kv->wal_used - val_len, val_len};
        at = &val[val_len];
    }
    kv->compacting = false;
    aiml::rt::mem_release(block);
    return true;
}

// Browser counterpart of the two open functions below.  Without usable IndexedDB the
// store is UNAVAILABLE as with an unreadable WAL: reads empty, writes refused.
static AimlKv* kv_web_open(const std::string& registry_key, int64_t val_size,
                           const AimlTypeNode* nodes, int32_t n_nodes) {
    auto it = persistent_kvs_by_name().find(registry_key);
    if (it != persistent_kvs_by_name().end()) {
        kv_guard_reopen(it->second, registry_key, val_size, nodes, n_nodes);   // spec/31 §6.10
        return it->second;
    }
    AimlKv* const kv = new AimlKv();
    kv->val_size   = val_size;
    kv->ser_nodes  = nodes;
    kv->ser_n      = n_nodes;
    kv->persistent = true;
    kv->store_name = registry_key;
    kv->wal_path   = registry_key;
    if (kv_web_fill(kv)) { kv->wal_fd = KV_WEB_FD; }
    persistent_kvs_by_name()[registry_key] = kv;
    persistent_kvs().push_back(kv);
    return kv;
}
}  // namespace
#endif

namespace {
static void* kv_open_persist_impl(const char* name, int64_t val_size,
                                  const char* base_path, bool index_dump) {
    std::string dir = resolve_aiondb_dir(base_path);
    std::string nm  = name != nullptr ? name : "kv";
    std::string registry_key = dir + nm;
#ifdef __EMSCRIPTEN__
    static_cast<void>(index_dump);   // no file, no dump: the index is built on open
    return kv_web_open(registry_key, val_size, nullptr, 0);
#endif

    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = persistent_kvs_by_name().find(registry_key);
    if (it != persistent_kvs_by_name().end()) {
        kv_guard_reopen(it->second, registry_key, val_size, nullptr, 0);   // spec/31 §6.10
        return it->second;
    }

    db_mkdir_p(dir);
    AimlKv* const kv    = new AimlKv();
    kv->val_size   = val_size;
    kv->persistent = true;
    kv->wal_path   = dir + nm + ".kvwal";
    kv->index_dump = index_dump;
    kv->idx_path   = index_dump ? (dir + nm + ".kvidx") : std::string();
    const int32_t fd = kv_wal_open_with_header(kv->wal_path, /*typed=*/false, val_size);
    if (fd < 0) {
        // A persistent KV whose backing WAL cannot be opened is reported LOUDLY, but we
        // MUST NOT take down the whole server (an earlier version _exit(1)'d here — that
        // turned a single side KV owned by another user, e.g. a root-owned wallets/auc
        // .kvwal, into a boot crash that killed unrelated services like login/decksets).
        // Instead: name the offending file, and return the KV in a crippled (wal_fd<0)
        // state — reads are empty, writes are refused by aiml_db_kv_set with a loud
        // diagnostic (see there).  The server keeps running; ops fixes the ownership.
        aiml::rt::err_print(
            "[AionDB] ERROR: cannot open persistent KV WAL '%s' (errno=%d) — "
            "check file ownership/permissions (owned by another user?). This KV is "
            "UNAVAILABLE (reads empty, writes refused); the server continues.\n",
            kv->wal_path.c_str(), aiml::rt::last_error());
    } else {
        kv->wal_fd = fd;
        if (!kv_mmap_attach(kv)) {
            static_cast<void>(close(fd));
            kv->wal_fd = -1;
            delete kv;
            return nullptr;
        }
        // spec/31 §6.2.1: if there is a usable dump, only the rest of the WAL from its
        // high-water mark is replayed -- otherwise everything.
        kv_wal_replay(kv, kv_idx_try_load(kv));
    }
    kv->store_name = registry_key;
    persistent_kvs_by_name()[registry_key] = kv;
    persistent_kvs().push_back(kv);
    return kv;
}
}  // namespace

extern "C" void* aiml_db_kv_open_persist(const char* name, int64_t val_size,
                                           const char* base_path) {
    return kv_open_persist_impl(name, val_size, base_path, /*index_dump=*/false);
}

extern "C" void* aiml_db_kv_open_persist_idx(const char* name, int64_t val_size,
                                               const char* base_path, int32_t index_dump) {
    return kv_open_persist_impl(name, val_size, base_path, index_dump != 0);
}

extern "C" int32_t aiml_db_kv_checkpoint(void* kv_ptr) {
    if (kv_ptr == nullptr) { return -1; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
#ifdef __EMSCRIPTEN__
    // Nothing to compact in the browser; what remains of a checkpoint is its promise
    // that everything written so far is durable (spec/31 §6.11).
    if (!kv->persistent) { return 0; }
    return kv->wal_fd < 0 ? -1 : aiml_db_web_flush();
#else
    if (!kv->persistent || kv->wal_fd < 0) { return 0; }
    kv_checkpoint_locked(kv);
    return 0;
#endif
}

// db.write_error() — why the last write of a persistent Kv did not reach the browser's
// storage, "" if it did.  Natively a failing write is reported at the call itself.
extern "C" char* aiml_db_write_error(void) {
#ifdef __EMSCRIPTEN__
    char* const why = aiml_db_web_error();
    char* const out = aiml_str_dup(why != nullptr ? why : "");
    aiml::rt::mem_release(why);
    return out;
#else
    return aiml_str_dup("");
#endif
}

namespace {
// The rewrite itself.  The caller holds kv->mtx; called by kv.checkpoint and by
// the compaction on grow (spec/31 §6.3.1).  In the anonymous namespace like its
// forward declaration next to kv_wal_write_set.
#ifdef __EMSCRIPTEN__
static void kv_checkpoint_locked(AimlKv* kv) {
    // Browser: only the compaction on grow comes here.  The live records move into a
    // fresh image; IndexedDB holds no dead ones.
    void* const old_mmap = kv->wal_mmap;
    const auto  old_index = std::move(kv->index);
    kv->index.clear();
    if (!kv_mmap_attach(kv)) { _exit(1); }
    kv->compacting = true;
    for (const auto& [k, loc] : old_index) {
        const void* const val = &static_cast<const char*>(old_mmap)[loc.offset];
        kv_wal_write_set(kv, k.c_str(), val, loc.length);
        kv->index[k] = AimlKvValueLoc{kv->wal_used - loc.length, loc.length};
    }
    kv->compacting = false;
    aiml::rt::mem_release(old_mmap);
}
#else
static void kv_checkpoint_locked(AimlKv* kv) {
    kv->compacting = true;
    // Crash-safe Compaction via Temp-File + atomic rename.
    // Old file stays intact until rename succeeds.
    const bool typed = (kv->ser_nodes != nullptr);
    const bool blob_only_save = kv->blob_only;
    std::string temp_path = kv->wal_path + ".compact";

    // 1. Cleanup any orphan from a previously interrupted checkpoint
    static_cast<void>(unlink(temp_path.c_str()));

    // 2. Open temp file, write header, ftruncate to initial reserve, mmap
    const int32_t temp_fd = open(temp_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (temp_fd < 0) {
        aiml::rt::err_print(
            "[AionDB] FATAL: kv_checkpoint: cannot create temp '%s' (errno=%d)\n",
            temp_path.c_str(), aiml::rt::last_error());
        _exit(1);
    }
    if (!kv_wal_init_header(temp_fd, typed, kv->val_size)) {
        static_cast<void>(close(temp_fd)); static_cast<void>(unlink(temp_path.c_str()));
        aiml::rt::err_print(
            "[AionDB] FATAL: kv_checkpoint: header write failed for '%s'\n",
            temp_path.c_str());
        _exit(1);
    }
    if (ftruncate(temp_fd, static_cast<off_t>(KV_MMAP_RESERVE_INITIAL)) != 0) {
        static_cast<void>(close(temp_fd)); static_cast<void>(unlink(temp_path.c_str()));
        aiml::rt::err_print(
            "[AionDB] FATAL: kv_checkpoint: ftruncate(temp) failed (errno=%d)\n", aiml::rt::last_error());
        _exit(1);
    }
    void* const temp_mmap = mmap(nullptr, KV_MMAP_RESERVE_INITIAL,
                           PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_NORESERVE,
                           temp_fd, 0);
    if (temp_mmap == MAP_FAILED) {
        static_cast<void>(close(temp_fd)); static_cast<void>(unlink(temp_path.c_str()));
        aiml::rt::err_print(
            "[AionDB] FATAL: kv_checkpoint: mmap(temp) failed (errno=%d)\n", aiml::rt::last_error());
        _exit(1);
    }

    // 3. Save old state, point kv at temp for the rewrite loop
    void*  const old_mmap      = kv->wal_mmap;
    const size_t old_mmap_size = kv->wal_mmap_size;
    const int32_t    old_fd        = kv->wal_fd;
    auto   old_index     = std::move(kv->index);
    // spec/31 §6.2.1: the dump entries also point into old_mmap and
    // must be copied over as well.  If the checkpoint only iterated over the overflow,
    // it would lose everything that is ONLY in the dump -- i.e. almost everything.
    const AimlKvIdxEntry* const old_ents  = kv->idx_entries;
    const char*           const old_keys  = kv->idx_keys;
    const uint64_t        old_count = kv->idx_count;
    void*  const old_idx_mmap      = kv->idx_mmap;
    const size_t old_idx_mmap_size = kv->idx_mmap_size;
    kv->idx_entries = nullptr;
    kv->idx_keys    = nullptr;
    kv->idx_count   = 0;
    kv->idx_mmap      = nullptr;
    kv->idx_mmap_size = 0;

    kv->wal_mmap      = temp_mmap;
    kv->wal_mmap_size = KV_MMAP_RESERVE_INITIAL;
    kv->wal_used      = sizeof(AimlKvWalHeader);
    kv->wal_fd        = temp_fd;
    kv->index.clear();
    kv->blob_only = blob_only_save;  // preserve mode through rewrite

    // With a dump, the new locations are collected in a LIST instead of in the overflow: roughly
    // 60 bytes per key against 434 in the unordered_map, and the overflow
    // stays empty afterwards (spec/31 §6.2.1, "After the checkpoint the store
    // gives up its RAM index").  Without a dump the overflow stays the index.
    const bool want_dump = kv->index_dump && !kv->idx_path.empty();
    std::vector<std::pair<std::string, AimlKvValueLoc>> frisch;
    if (want_dump) { frisch.reserve(static_cast<size_t>(old_count) + old_index.size()); }

    // 4. Copy each record from old mmap → temp via kv_wal_write_* (uses memcpy
    //    into temp_mmap; kv_mmap_grow handles overflow within temp).
    //    First the dump, without the keys hidden by the overflow; then the
    //    overflow without tombstones.  That way every key lands exactly once.
    for (uint64_t i = 0; i < old_count; i++) {
        const AimlKvIdxEntry& e = old_ents[i];
        std::string k(&old_keys[e.key_off], e.key_len);
        if (old_index.find(k) != old_index.end()) { continue; }  // value or tombstone in the overflow
        const void* const old_val = &static_cast<const char*>(old_mmap)[e.val_off];
        if (blob_only_save) {
            kv_wal_write_set_blob(kv, k.c_str(), old_val, e.val_len);
        } else {
            kv_wal_write_set(kv, k.c_str(), old_val, e.val_len);
        }
        const AimlKvValueLoc loc{kv->wal_used - e.val_len, e.val_len};
        if (want_dump) { frisch.emplace_back(std::move(k), loc); }
        else           { kv->index[k] = loc; }
    }
    for (auto& [k, old_loc] : old_index) {
        if (old_loc.offset == KV_IDX_TOMB) { continue; }   // tombstone: nothing to write
        const void* const old_val = &static_cast<const char*>(old_mmap)[old_loc.offset];
        if (blob_only_save) {
            kv_wal_write_set_blob(kv, k.c_str(), old_val, old_loc.length);
        } else {
            kv_wal_write_set(kv, k.c_str(), old_val, old_loc.length);
        }
        const AimlKvValueLoc loc{kv->wal_used - old_loc.length, old_loc.length};
        if (want_dump) { frisch.emplace_back(k, loc); }
        else           { kv->index[k] = loc; }
    }
    // The old overflow is written off.  With a dump this lowers the peak by
    // exactly the item this section wants to save.
    if (want_dump) { old_index.clear(); old_index.rehash(0); }

    // 5. Persist + sync temp
    kv_mmap_persist_used(kv);
    if (fsync(temp_fd) != 0) {
        // The old log is still complete; it must not be replaced by a copy that
        // may not be on disk.
        aiml::rt::err_print(
            "[AionDB] FATAL: kv_checkpoint: fsync '%s' failed (errno=%d)\n",
            temp_path.c_str(), aiml::rt::last_error());
        _exit(1);
    }

    // 6. Detach old mmap + close old fd (data fully captured in temp now)
    if (old_mmap != nullptr) { static_cast<void>(munmap(old_mmap, old_mmap_size)); }
    if (old_fd >= 0) { static_cast<void>(close(old_fd)); }

    // 7. Atomic rename temp → real path
    if (aiml::rt::file_rename(temp_path.c_str(), kv->wal_path.c_str()) != 0) {
        aiml::rt::err_print(
            "[AionDB] FATAL: kv_checkpoint: rename '%s' → '%s' failed (errno=%d)\n",
            temp_path.c_str(), kv->wal_path.c_str(), aiml::rt::last_error());
        _exit(1);
    }
    // 8. Release the old dump (its offsets point into the file that was just
    //    deleted) and write the new one -- spec/31 §6.2.1 writes the dump
    //    exclusively here, because this is where the offsets come into being.  Only AFTER the
    //    rename, so that fstat delivers the final inode.
    if (old_idx_mmap != nullptr) { static_cast<void>(munmap(old_idx_mmap, old_idx_mmap_size)); }
    if (want_dump) {
        const bool steht = kv_idx_write_items(kv, frisch);
        // Load first; only then may the overflow stay empty.  If the
        // fresh dump does NOT load, the overflow must be filled from the list
        // before the lock is released -- a store with an empty overflow and
        // without a valid dump would have lost its entire content without
        // a single line missing (spec/31 §6.2.1, fallback).
        bool dump_complete = false;
        if (steht) { dump_complete = kv_idx_try_load(kv) == kv->wal_used; }
        if (!dump_complete) {
            for (auto& p : frisch) { kv->index[std::move(p.first)] = p.second; }
        }
    }
    // 9. And the secondary indexes (spec/45 "Writing happens at checkpoint time") --
    //    with the stamp of the WAL that was just renamed, i.e. after the primary index.
    kv_sidx_write_all(kv);
    kv->compacting = false;
}
#endif
}  // namespace

namespace { static void kv_layouts_reload(AimlKv* kv); }   // forward decl, spec/31 §7

// Reload: re-read WAL from the beginning so cross-process writes become visible.
extern "C" void aiml_db_kv_reload(void* kv_ptr) {
    if (kv_ptr == nullptr) { return; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (!kv->persistent || kv->wal_path.empty()) { return; }
#ifdef __EMSCRIPTEN__
    if (kv_web_fill(kv)) { kv->wal_fd = KV_WEB_FD; }   // another tab may have written
    kv_layouts_reload(kv);
    return;
#endif
    // Close existing fd and reopen fresh so we see any bytes written by other processes
    kv_mmap_detach(kv);
    if (kv->wal_fd >= 0) { static_cast<void>(close(kv->wal_fd)); }
    const bool typed = (kv->ser_nodes != nullptr);
    kv->wal_fd = kv_wal_open_with_header(kv->wal_path, typed, kv->val_size);
    if (kv->wal_fd < 0) {
        aiml::rt::err_print(
            "[AionDB] FATAL: kv_reload: cannot reopen '%s'\n",
            kv->wal_path.c_str());
        _exit(1);
    }
    if (!kv_mmap_attach(kv)) {
        // kv_mmap_attach already printed a FATAL message; refuse to leave
        // the store with an open fd but no mmap (silent write-loss zone).
        _exit(1);
    }
    // Clear current in-memory state (persistent path)
    kv_decoded_clear_all(kv);
    kv->index.clear();
    kv->blob_only = false;  // reset — WAL replay will set it again if needed
    // Replay WAL. Append-position is tracked in kv->wal_used,
    // do NOT SEEK_END the fd — after ftruncate(RESERVE) it points to 16 GB.
    // spec/31 §6.2.1: if there is a usable dump, only the rest from its
    // high-water mark -- exactly the case reload is meant for (another
    // process has appended, the inode is the same, the dump stays valid).
    kv_wal_replay(kv, kv_idx_try_load(kv));
    kv_layouts_reload(kv);   // the other process may be a newer version of the program
}

// ── Schema evolution (spec/31 §7) ───────────────────────────────────────────
// Next to its records a persistent Kv keeps the layouts of its value type:
// natively the file <name>.kvlayout ("AIMLKVLY", u32 version, then u32 length + layout
// each), in the browser an IndexedDB store of its own.  Records with heap fields stay
// as they were written and are brought into the current form when read; plain struct
// bytes carry no fingerprint and are rewritten once, at the open.
namespace {
static const std::array<char, 8> KV_LAYOUT_MAGIC = {'A', 'I', 'M', 'L', 'K', 'V', 'L', 'Y'};
static const uint32_t KV_LAYOUT_VERSION = 1;

#ifdef __EMSCRIPTEN__
static std::string kv_layout_store(const AimlKv* kv) { return kv->store_name + "\nlayout"; }
#endif

// False: there is something, but it cannot be read — it must not be overwritten.
static bool kv_layouts_load(const AimlKv* kv, std::vector<aiml::layout::Layout>& out) {
    out.clear();
    bool good = true;
#ifdef __EMSCRIPTEN__
    uint8_t* const block = aiml_db_web_load(kv_layout_store(kv).c_str());
    if (block == nullptr) { return false; }
    uint32_t count = 0;
    aiml::rt::mem_copy(&count, block, 4);
    const uint8_t* at = &block[4];
    for (uint32_t i = 0; i < count && good; i++) {
        uint32_t key_len = 0;
        uint32_t val_len = 0;
        aiml::rt::mem_copy(&key_len, at, 4);
        aiml::rt::mem_copy(&val_len, &at[4], 4);
        aiml::layout::Layout one;
        good = aiml::layout::from_bytes(&at[9U + key_len], val_len, one);
        if (good) { out.push_back(std::move(one)); }
        at = &at[9U + key_len + val_len];
    }
    aiml::rt::mem_release(block);
#else
    const std::string path = kv_layout_path(kv->wal_path);
    std::FILE* const file = aiml::rt::file_open(path.c_str(), "rb");
    if (file == nullptr) { return aiml::rt::last_error() == ENOENT; }
    std::vector<uint8_t> bytes;
    std::array<uint8_t, 4096> part{};
    for (size_t n = 0; (n = aiml::rt::file_read(part.data(), 1, part.size(), file)) > 0;) {
        bytes.insert(bytes.end(), part.begin(), part.begin() + static_cast<std::ptrdiff_t>(n));
    }
    good = aiml::rt::file_error(file) == 0;
    static_cast<void>(aiml::rt::file_close(file));
    uint32_t version = 0;
    if (bytes.size() >= 12) { aiml::rt::mem_copy(&version, &bytes[8], 4); }
    good = good && version == KV_LAYOUT_VERSION
        && aiml::rt::mem_compare(bytes.data(), KV_LAYOUT_MAGIC.data(), 8) == 0;
    size_t pos = 12;
    while (good && pos < bytes.size()) {
        uint32_t len = 0;
        if (bytes.size() - pos >= 4) { aiml::rt::mem_copy(&len, &bytes[pos], 4); }
        pos += 4;
        aiml::layout::Layout one;
        good = pos <= bytes.size() && len > 0 && len <= bytes.size() - pos
            && aiml::layout::from_bytes(&bytes[pos], len, one);
        if (good) { out.push_back(std::move(one)); }
        pos += len;
    }
#endif
    if (!good) {
        aiml::rt::err_print("[AionDB] ERROR: the stored layouts of KV '%s' are unreadable; records of an "
                            "older version of its value type cannot be read (spec/31 §7).\n", kv->wal_path.c_str());
    }
    return good;
}

static void kv_layouts_save(const AimlKv* kv, const std::vector<aiml::layout::Layout>& all) {
#ifdef __EMSCRIPTEN__
    // Joins the transaction of the records rewritten in the same step.
    const std::string store = kv_layout_store(kv);
    aiml_db_web_clear(store.c_str());
    for (size_t i = 0; i < all.size(); i++) {
        const std::string key   = std::to_string(i);
        const std::string bytes = aiml::layout::to_bytes(all[i]);
        aiml_db_web_put(store.c_str(), key.c_str(), static_cast<uint32_t>(key.size()),
                        bytes.data(), static_cast<uint32_t>(bytes.size()), true);
    }
#else
    std::string out(KV_LAYOUT_MAGIC.data(), KV_LAYOUT_MAGIC.size());
    out.append(reinterpret_cast<const char*>(&KV_LAYOUT_VERSION), 4);
    for (const aiml::layout::Layout& one : all) {
        const std::string bytes = aiml::layout::to_bytes(one);
        const uint32_t    len   = static_cast<uint32_t>(bytes.size());
        out.append(reinterpret_cast<const char*>(&len), 4);
        out += bytes;
    }
    const std::string path = kv_layout_path(kv->wal_path);
    const std::string temp = path + "." + std::to_string(getpid());
    const int32_t fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    bool done = fd >= 0;
    if (done) {
        done = wal_write_all(fd, out.data(), out.size());
        done = fsync(fd) == 0 && done;
        static_cast<void>(close(fd));
        done = done && aiml::rt::file_rename(temp.c_str(), path.c_str()) == 0;
        if (!done) { static_cast<void>(unlink(temp.c_str())); }
    }
    if (!done) {
        aiml::rt::err_print("[AionDB] ERROR: cannot write '%s' (errno=%d): once the value type of this KV gets "
                            "new fields, its records will not be readable (spec/31 §7).\n",
                            path.c_str(), aiml::rt::last_error());
    }
#endif
}

static void kv_layouts_keep_older(AimlKv* kv, const std::vector<aiml::layout::Layout>& all) {
    kv->older.clear();
    for (const aiml::layout::Layout& one : all) {
        if (!one.raw && one.fp != kv->layout.fp) { kv->older.push_back({one, false, false}); }
    }
}

static void kv_layouts_reload(AimlKv* kv) {
    if (kv->layout.nodes.empty() || kv->ser_nodes == nullptr) { return; }
    std::vector<aiml::layout::Layout> all;
    if (kv_layouts_load(kv, all)) { kv_layouts_keep_older(kv, all); }
}

// aiml_ser_decode for a record of this Kv, whatever version of the type wrote it.
static int32_t kv_decode(AimlKv* kv, const char* blob, void* out) {
    const uint32_t fp = kv->layout.nodes.empty() ? 0U : aiml::layout::blob_fingerprint(blob);
    if (fp != 0U && fp != kv->layout.fp) {
        for (AimlKvOlderLayout& old : kv->older) {
            if (old.layout.fp != fp) { continue; }
            if (!old.checked) {
                std::string why;
                old.checked = true;
                old.usable  = aiml::layout::compatible(old.layout, kv->layout, why);
                if (!old.usable) {
                    aiml::rt::err_print(
                        "[AionDB] ERROR: KV '%s' holds records of an older version of its value type that "
                        "cannot be read: %s.  Only fields appended at the end are filled in; anything else "
                        "needs a new type and an explicit migration (spec/31 §7).  The records are kept.\n",
                        kv->wal_path.c_str(), why.c_str());
                }
            }
            if (!old.usable) { return -2; }
            std::string now;
            if (!aiml::layout::upgrade_blob(blob, old.layout, kv->layout, now)) { return -1; }
            return aiml_ser_decode(now.data(), out, kv->ser_nodes, kv->ser_n);
        }
    }
    return aiml_ser_decode(blob, out, kv->ser_nodes, kv->ser_n);
}

static void kv_rewrite_record(AimlKv* kv, const std::string& key, const void* val, uint32_t len) {
    kv_wal_write_set(kv, key.c_str(), val, len);
    kv->index[key] = AimlKvValueLoc{kv->wal_used - len, len};
}

// All live records, copied: rewriting changes the index and can move the mapping.
static std::vector<std::pair<std::string, std::string>> kv_copy_records(AimlKv* kv) {
    std::vector<std::pair<std::string, std::string>> out;
    kv_for_each_live(kv, [&](const std::string& key, const AimlKvValueLoc& loc) {
        out.emplace_back(key, std::string(&static_cast<const char*>(kv->wal_mmap)[loc.offset], loc.length));
    });
    return out;
}

// The value type got its first heap field: plain struct bytes become blobs of their own layout.
static void kv_raw_to_blobs(AimlKv* kv, std::vector<aiml::layout::Layout>& all) {
    SerGuardOn _sg_;
    for (const auto& [key, bytes] : kv_copy_records(kv)) {
        if (bytes.size() >= 12 && aiml::layout::blob_fingerprint(bytes.data()) != 0U) { continue; }
        for (const aiml::layout::Layout& from : all) {
            std::string plain;
            if (!from.raw || static_cast<size_t>(from.size()) != bytes.size()
                || !aiml::layout::upgrade_raw(reinterpret_cast<const uint8_t*>(bytes.data()), from, from, plain)) { continue; }
            char* const blob = aiml_ser_encode(plain.data(), from.nodes.data(), static_cast<int32_t>(from.nodes.size()));
            uint32_t len = 0;
            aiml::rt::mem_copy(&len, blob, 4);
            kv_rewrite_record(kv, key, blob, len + 4U);
            aiml::rt::mem_release(blob);
            break;
        }
    }
    for (aiml::layout::Layout& one : all) { one.raw = false; }
}

// Plain struct bytes: brings every record into the current layout.  Can be repeated after an
// interruption, a record that is done is recognised by its length.  False: some were left alone.
static bool kv_raw_upgrade(AimlKv* kv, const std::vector<aiml::layout::Layout>& all) {
    const aiml::layout::Layout& now = kv->layout;
    const size_t want = static_cast<size_t>(now.size());
    bool mixed = false;   // records of the current layout may be among them already
    for (const aiml::layout::Layout& one : all) { mixed = mixed || (one.raw && one.fp == now.fp); }
    size_t left = 0;
    std::string why;
    for (const auto& [key, bytes] : kv_copy_records(kv)) {
        const uint8_t* const data = reinterpret_cast<const uint8_t*>(bytes.data());
        std::string fresh;
        bool known = false;
        for (const aiml::layout::Layout& from : all) {
            if (known || from.fp == now.fp || static_cast<size_t>(from.size()) != bytes.size()) { continue; }
            if (bytes.size() == want && mixed) { continue; }
            known = from.raw && aiml::layout::compatible(from, now, why)
                 && aiml::layout::upgrade_raw(data, from, now, fresh);
        }
        if (!known && why.empty()) {
            if (bytes.size() == want) { continue; }
            known = all.empty() && bytes.size() < want && aiml::layout::extend_raw(data, bytes.size(), now, fresh);
        }
        if (known) { kv_rewrite_record(kv, key, fresh.data(), static_cast<uint32_t>(fresh.size())); }
        else       { left++; }
    }
    if (left > 0) {
        aiml::rt::err_print(
            "[AionDB] ERROR: KV '%s' holds %zu records of another version of its value type that do not fit "
            "the current one%s%s.  Only fields appended at the end are filled in; anything else needs a new "
            "type and an explicit migration (spec/31 §7).\n",
            kv->wal_path.c_str(), left, why.empty() ? "" : ": ", why.c_str());
    }
    return left == 0;
}
}  // namespace

extern "C" void aiml_db_kv_layout(void* kv_ptr, const AimlTypeNode* nodes, int32_t n_nodes,
                                  const uint8_t* table, int32_t table_len) {
    if (kv_ptr == nullptr) { return; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (!kv->persistent || kv->wal_fd < 0 || kv->wal_mmap == nullptr || !kv->layout.nodes.empty()) { return; }
    aiml::layout::Layout now;
    if (!aiml::layout::from_compiler(nodes, n_nodes, table, table_len, now)) {
        aiml::rt::err_print("[AionDB] ERROR: KV '%s': the compiler's layout table is damaged\n", kv->wal_path.c_str());
        return;
    }
    now.raw = kv->ser_nodes == nullptr;
    kv->layout = now;
    std::vector<aiml::layout::Layout> all;
    if (!kv_layouts_load(kv, all)) { return; }

    bool have    = false;   // the current layout is stored already
    bool changed = false;
    bool had_raw = false;
    for (aiml::layout::Layout& one : all) {
        had_raw = had_raw || one.raw;
        if (one.fp != now.fp || one.raw != now.raw) { continue; }
        have = true;
        const std::string what = aiml::layout::renamed(one, now);
        if (what.empty()) { continue; }
        aiml::rt::err_print("[AionDB] WARN: KV '%s': %s.  The records do not name their fields, old values now "
                            "count as the new field (spec/31 §7).\n", kv->wal_path.c_str(), what.c_str());
        one     = now;
        changed = true;
    }
    if (now.raw) {
        if (have && all.size() == 1) {
            if (changed) { kv_layouts_save(kv, all); }
            return;
        }
        if (kv_raw_upgrade(kv, all)) { all.clear(); have = false; }
    } else if (had_raw) {
        kv_raw_to_blobs(kv, all);
        changed = true;
    } else {
        // blobs only: read as they are
    }
#ifndef __EMSCRIPTEN__
    if (!all.empty() || now.raw) {   // the open compares the header with the declared type
        AimlKvWalHeader* const hdr = static_cast<AimlKvWalHeader*>(kv->wal_mmap);
        hdr->val_size = kv->val_size;
        if (!now.raw) { hdr->flags |= KV_WAL_FLAG_TYPED; }
    }
#endif
    if (!have) { all.push_back(now); }
    if (!have || changed) { kv_layouts_save(kv, all); }
    if (!now.raw) { kv_layouts_keep_older(kv, all); }
}

extern "C" void* aiml_db_kv_open_typed(const char* name, int64_t val_size,
                                         const AimlTypeNode* nodes, int32_t n_nodes) {
    std::string nm = name != nullptr ? name : "kv";
    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = non_persist_kvs_by_name().find(nm);
    if (it != non_persist_kvs_by_name().end()) {
        kv_guard_reopen(it->second, nm, val_size, nodes, n_nodes);   // spec/31 §6.10
        return it->second;
    }
    AimlKv* const kv    = new AimlKv();
    kv->val_size  = val_size;
    kv->ser_nodes = nodes;
    kv->ser_n     = n_nodes;
    non_persist_kvs_by_name()[nm] = kv;
    return kv;
}

namespace {
static void* kv_open_typed_persist_impl(const char* name, int64_t val_size,
                                        const char* base_path,
                                        const AimlTypeNode* nodes, int32_t n_nodes,
                                        bool index_dump) {
    std::string dir = resolve_aiondb_dir(base_path);
    std::string nm  = name != nullptr ? name : "kv";
    std::string registry_key = dir + nm;
#ifdef __EMSCRIPTEN__
    static_cast<void>(index_dump);
    return kv_web_open(registry_key, val_size, nodes, n_nodes);
#endif

    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = persistent_kvs_by_name().find(registry_key);
    if (it != persistent_kvs_by_name().end()) {
        kv_guard_reopen(it->second, registry_key, val_size, nodes, n_nodes);   // spec/31 §6.10
        return it->second;
    }

    db_mkdir_p(dir);
    AimlKv* const kv    = new AimlKv();
    kv->val_size   = val_size;
    kv->ser_nodes  = nodes;
    kv->ser_n      = n_nodes;
    kv->persistent = true;
    kv->wal_path   = dir + nm + ".kvwal";
    kv->index_dump = index_dump;
    kv->idx_path   = index_dump ? (dir + nm + ".kvidx") : std::string();
    const int32_t fd = kv_wal_open_with_header(kv->wal_path, /*typed=*/true, val_size);
    if (fd >= 0) {
        kv->wal_fd = fd;
        if (!kv_mmap_attach(kv)) {
            static_cast<void>(close(fd));
            kv->wal_fd = -1;
            delete kv;
            return nullptr;
        }
        // spec/31 §6.2.1: if there is a usable dump, only the rest of the WAL from its
        // high-water mark is replayed -- otherwise everything.
        kv_wal_replay(kv, kv_idx_try_load(kv));
    }
    kv->store_name = registry_key;
    persistent_kvs_by_name()[registry_key] = kv;
    persistent_kvs().push_back(kv);
    return kv;
}
}  // namespace

extern "C" void* aiml_db_kv_open_typed_persist(const char* name, int64_t val_size,
                                                 const char* base_path,
                                                 const AimlTypeNode* nodes, int32_t n_nodes) {
    return kv_open_typed_persist_impl(name, val_size, base_path, nodes, n_nodes,
                                      /*index_dump=*/false);
}

extern "C" void* aiml_db_kv_open_typed_persist_idx(const char* name, int64_t val_size,
                                                     const char* base_path,
                                                     const AimlTypeNode* nodes, int32_t n_nodes,
                                                     int32_t index_dump) {
    return kv_open_typed_persist_impl(name, val_size, base_path, nodes, n_nodes,
                                      index_dump != 0);
}

extern "C" void aiml_db_kv_set(void* kv_ptr, const char* key, const void* val, int64_t val_size) {
    SerGuardOn _sg_;
    if (kv_ptr == nullptr || key == nullptr) { return; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    ++kv->writes;   // doc/spec/99 F99-5: a counter, not a timestamp (no clock access)
    std::lock_guard<std::mutex> lock(kv->mtx);
    // A crippled persistent KV (its WAL could not be opened — see aiml_db_kv_open_persist)
    // has no backing store.  Refuse the write LOUDLY (once) instead of dereferencing a
    // null mmap; the server stays up but this KV cannot persist until ops fixes it.
    if (kv->persistent && kv->wal_fd < 0) {
        static thread_local bool warned_crippled = false;
        if (!warned_crippled) {
            warned_crippled = true;
            aiml::rt::err_print("[AionDB] ERROR: write to UNAVAILABLE KV '%s' refused "
                    "(its WAL could not be opened — check file ownership/permissions).\n",
                    kv->wal_path.c_str());
        }
        return;
    }
    if (kv->ser_nodes != nullptr && val != nullptr) {
        // Typed: encode struct → blob, then invalidate decoded cache.
        //
        // Order is critical: encode MUST run before evict because `val` can
        // alias into the decoded_cache. If evict ran first it would free
        // buffers the encoder still needs to read → use-after-free in strlen.
        // See doc/issue/kv_get_mutate_set_same_key_crash.md
        char* const blob = aiml_ser_encode(val, kv->ser_nodes, kv->ser_n);
        if (blob == nullptr) { return; }
        // Self-write: `val` is this key's own cache slot (a ref<T> from kv.get).
        // The slot is canonical and stays — the borrow remains valid and the slot
        // keeps owning its fields (spec/61 §5.5 step 0, spec/31 §6.7).
        auto dc = kv->decoded_cache.find(key);
        const bool val_is_cache = (dc != kv->decoded_cache.end() && dc->second.data() == val);
        if (val_is_cache) {
            kv_decoded_touch(kv, key);
        } else {
            kv_decoded_evict(kv, key);
        }
        int32_t data_len{};
        aiml::rt::mem_copy(&data_len, blob, 4);
        const uint32_t total_blob = static_cast<uint32_t>((4 + data_len));
        if (kv->persistent && kv->wal_fd >= 0) {
            // The same record again costs nothing: no log entry, no write in the browser.
            AimlKvValueLoc loc{};
            const bool same = kv_lookup(kv, key, &loc) && loc.length == total_blob
                && aiml::rt::mem_compare(&static_cast<const char*>(kv->wal_mmap)[loc.offset], blob, total_blob) == 0;
            if (!same) {
                kv_wal_write_set(kv, key, blob, total_blob);
                const uint64_t value_offset = kv->wal_used - total_blob;
                kv->index[key] = AimlKvValueLoc{value_offset, total_blob};
            }
        } else {
            // Non-persistent typed: blob in kv->map (legacy path)
            std::vector<uint8_t> buf(total_blob);
            aiml::rt::mem_copy(buf.data(), blob, total_blob);
            kv->map[key] = std::move(buf);
        }
        aiml::rt::mem_release(blob);
    } else if (val_size == 0) {
        const char* const str = val != nullptr ? static_cast<const char*>(val) : "";
        const uint32_t slen_with_nul = static_cast<uint32_t>(aiml::rt::str_length(str)) + 1;  // include \0
        if (kv->persistent && kv->wal_fd >= 0) {
            // String mode, persistent: the WAL holds strlen+1 bytes incl. \0,
            // so that kv_get returns a direct mmap pointer as a C string.
            AimlKvValueLoc loc{};
            const bool same = kv_lookup(kv, key, &loc) && loc.length == slen_with_nul
                && aiml::rt::mem_compare(&static_cast<const char*>(kv->wal_mmap)[loc.offset], str, slen_with_nul) == 0;
            if (!same) {
                kv_wal_write_set(kv, key, str, slen_with_nul);
                const uint64_t value_offset = kv->wal_used - slen_with_nul;
                kv->index[key] = AimlKvValueLoc{value_offset, slen_with_nul};
            }
        } else {
            // Non-persistent string: kv->map mit strdup'd char* (legacy)
            auto old_it = kv->map.find(key);
            if (old_it != kv->map.end()) {
                char* old_ptr = nullptr;
                aiml::rt::mem_copy(&old_ptr, old_it->second.data(), sizeof(char*));
                aiml::rt::mem_release(old_ptr);
            }
            char* copy = aiml::rt::str_duplicate(str);
            std::vector<uint8_t> buf(sizeof(char*));
            aiml::rt::mem_copy(buf.data(), &copy, sizeof(char*));
            kv->map[key] = std::move(buf);
        }
    } else {
        // Fixed-size mode
        if (kv->persistent && kv->wal_fd >= 0) {
            kv_wal_write_set(kv, key, val, val != nullptr ? static_cast<uint32_t>(val_size) : 0);
            const uint64_t value_offset = kv->wal_used - static_cast<uint32_t>(val_size);
            kv->index[key] = AimlKvValueLoc{value_offset, static_cast<uint32_t>(val_size)};
        } else {
            std::vector<uint8_t> buf(static_cast<size_t>(val_size));
            if (val != nullptr) { aiml::rt::mem_copy(buf.data(), val, static_cast<size_t>(val_size)); }
            kv->map[key] = std::move(buf);
        }
    }
}

extern "C" void* aiml_db_kv_get(void* kv_ptr, const char* key) {
    SerGuardOn _sg_;
    if (kv_ptr == nullptr || key == nullptr) { return nullptr; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (kv->persistent) {
        // index path (step 3)
        AimlKvValueLoc loc{};
        if (!kv_lookup(kv, key, &loc)) { return nullptr; }
        const char* const val_ptr = &static_cast<const char*>(kv->wal_mmap)[loc.offset];
        if (kv->ser_nodes != nullptr) {
            // Typed: decode in cache (bounded LRU)
            auto dc = kv->decoded_cache.find(key);
            if (dc != kv->decoded_cache.end()) {
                kv_decoded_touch(kv, key);
                return dc->second.data();
            }
            std::vector<uint8_t> decoded(static_cast<size_t>(kv->val_size), 0);
            if (kv_decode(kv, val_ptr, decoded.data()) != 0) {
                // Corrupt/schema-mismatched blob: free any partial heap and cache a
                // CLEAN zeroed value instead of publishing a half-decoded one (P0.3).
                // (Zeroed slot rather than nullptr → ptr<T> view callers don't null-deref.)
                aiml_ser_free_decoded(decoded.data(), kv->ser_nodes, kv->ser_n);
                decoded.assign(static_cast<size_t>(kv->val_size), 0);
                // Restore container handles — a zeroed field is never
                // valid (see get_copy_at).  Without this the first `.len` crashes.
                aiml_ser_init_empty_containers(decoded.data(), kv->ser_nodes, kv->ser_n);
            }
            auto& cached = kv->decoded_cache[key];
            cached = std::move(decoded);
            kv_decoded_touch(kv, key);
            kv_decoded_lru_trim(kv);
            return cached.data();
        }
        // String / blob / fixed: pointer directly into the mmap (zero-copy).
        // The string has its \0 terminator within the length bytes (step 4).
        return const_cast<char*>(val_ptr);
    }
    // Non-persistent: legacy map path
    auto it = kv->map.find(key);
    if (it == kv->map.end()) { return nullptr; }
    if (kv->ser_nodes != nullptr) {
        auto dc = kv->decoded_cache.find(key);
        if (dc != kv->decoded_cache.end()) {
            kv_decoded_touch(kv, key);
            return dc->second.data();
        }
        std::vector<uint8_t> decoded(static_cast<size_t>(kv->val_size), 0);
        if (aiml_ser_decode(reinterpret_cast<const char*>(it->second.data()),
                            decoded.data(), kv->ser_nodes, kv->ser_n) != 0) {
            aiml_ser_free_decoded(decoded.data(), kv->ser_nodes, kv->ser_n);
            decoded.assign(static_cast<size_t>(kv->val_size), 0);   // clean zeroed, no garbage (P0.3)
            // spec/61 §5 (memV3): zeroing nulled every container-handle field, but a
            // container FIELD is never null — the caller's next `.len`/`.at` derefs it.
            // Without this the "safe, no crash" path of a schema-mismatch (-2) still
            // SIGSEGVs on the first access (measured 2026-10-13: cosmos after adding a
            // field to PipelineStage).  Same repair as the get_copy_at path below.
            aiml_ser_init_empty_containers(decoded.data(), kv->ser_nodes, kv->ser_n);
        }
        auto& cached = kv->decoded_cache[key];
        cached = std::move(decoded);
        kv_decoded_touch(kv, key);
        kv_decoded_lru_trim(kv);
        return cached.data();
    }
    if (kv->val_size == 0) {
        char* ptr = nullptr;
        aiml::rt::mem_copy(&ptr, it->second.data(), sizeof(char*));
        return ptr;
    }
    return it->second.data();
}

// Like aiml_db_kv_get but returns a freshly deep-copied struct (typed only).
// Caller (typically `kv.get(k, {copy: true})`) gets an instance whose
// strings/lists/maps/buffers are independent of the kv's decoded_cache —
// safe for mutate-and-set-same-key. See doc/issue/kv_get_mutate_set_same_key_crash.md.
//
// Lifetime contract: the returned pointer is valid until the next
// get_copy / set / delete on the same key. Subsequent get_copy on the same
// key frees the previous copy's heap allocations.
extern "C" void* aiml_db_kv_get_copy(void* kv_ptr, const char* key) {
    SerGuardOn _sg_;
    if (kv_ptr == nullptr || key == nullptr) { return nullptr; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (kv->persistent) {
        AimlKvValueLoc loc{};
        if (!kv_lookup(kv, key, &loc)) { return nullptr; }
        const char* const val_ptr = &static_cast<const char*>(kv->wal_mmap)[loc.offset];
        if (kv->ser_nodes != nullptr) {
            // Always decode fresh from WAL. Previous slot heap allocations
            // (if any from a prior get/get_copy) are freed first.
            kv_decoded_evict(kv, key);
            std::vector<uint8_t> decoded(static_cast<size_t>(kv->val_size), 0);
            if (kv_decode(kv, val_ptr, decoded.data()) != 0) {
                // Corrupt blob: free partial heap, publish a CLEAN zeroed slot (P0.3).
                aiml_ser_free_decoded(decoded.data(), kv->ser_nodes, kv->ser_n);
                decoded.assign(static_cast<size_t>(kv->val_size), 0);
                // Restore container handles — a zeroed field is never
                // valid (see get_copy_at).  Without this the first `.len` crashes.
                aiml_ser_init_empty_containers(decoded.data(), kv->ser_nodes, kv->ser_n);
            }
            auto& slot = kv->decoded_cache[key];
            slot = std::move(decoded);
            kv_decoded_touch(kv, key);
            kv_decoded_lru_trim(kv);
            return slot.data();
        }
        return const_cast<char*>(val_ptr);  // non-typed: same as get (zero-copy from mmap)
    }
    // Non-persistent legacy path
    auto it = kv->map.find(key);
    if (it == kv->map.end()) { return nullptr; }
    if (kv->ser_nodes != nullptr) {
        kv_decoded_evict(kv, key);
        std::vector<uint8_t> decoded(static_cast<size_t>(kv->val_size), 0);
        if (aiml_ser_decode(reinterpret_cast<const char*>(it->second.data()),
                            decoded.data(), kv->ser_nodes, kv->ser_n) != 0) {
            aiml_ser_free_decoded(decoded.data(), kv->ser_nodes, kv->ser_n);
            decoded.assign(static_cast<size_t>(kv->val_size), 0);   // clean zeroed (P0.3)
        }
        auto& slot = kv->decoded_cache[key];
        slot = std::move(decoded);
        kv_decoded_touch(kv, key);
        kv_decoded_lru_trim(kv);
        return slot.data();
    }
    if (kv->val_size == 0) {
        char* ptr = nullptr;
        aiml::rt::mem_copy(&ptr, it->second.data(), sizeof(char*));
        return ptr;
    }
    return it->second.data();
}

// get_copy_at — deep-copy the value for `key` into a CALLER-owned buffer `dst`
// (spec/31 §6.7.2).  Unlike get_copy (which allocates a fresh copy each call and
// hands back a decoded_cache slot), this reuses the caller's buffer: it frees dst's
// prior heap fields FIRST, then decodes a fresh independent copy into dst.  The
// STRUCT SHELL (dst) is reused, but decode re-allocates the nested heap fields
// (lists/strings/maps) each call and the prior ones are freed first — so there is
// no accumulation across calls into the same dst (a bounded steady-state footprint),
// NOT zero allocation.  Never touches the decoded_cache.  Returns:
//    1 = found & copied,
//    0 = missing key (dst left unchanged),
//   -1 = value present but the blob failed to decode (schema mismatch / corrupt);
//        dst is deep-freed and zero-inited (safe, but holds no valid value).
// On the first call dst must be zero-initialised (freeing zeroed fields is a no-op).
extern "C" int32_t aiml_db_kv_get_copy_at(void* kv_ptr, const char* key, void* dst) {
    SerGuardOn _sg_;
    if (kv_ptr == nullptr || key == nullptr || dst == nullptr) { return 0; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    const char* val_ptr = nullptr;
    if (kv->persistent) {
        AimlKvValueLoc loc{};
        if (!kv_lookup(kv, key, &loc)) { return 0; }
        val_ptr = &static_cast<const char*>(kv->wal_mmap)[loc.offset];
    } else {
        auto it = kv->map.find(key);
        if (it == kv->map.end()) { return 0; }
        val_ptr = reinterpret_cast<const char*>(it->second.data());
    }
    if (kv->ser_nodes != nullptr) {
        // Free the caller buffer's prior heap (nested lists/strings/maps) before the
        // refill, then decode a fresh independent deep-copy into it.  No cache touch.
        aiml_ser_free_decoded(dst, kv->ser_nodes, kv->ser_n);
        aiml::rt::mem_fill(dst, 0, static_cast<size_t>(kv->val_size));
        const int32_t rc = kv_decode(kv, val_ptr, dst);
        if (rc != 0) {
            // Invalid blob (schema mismatch = -2, structural error = -1).  decode()
            // may have partially populated dst before failing → deep-free the partial
            // heap and re-zero so the caller never reads a half-decoded value.  Signal
            // -1 so the caller skips this record (no tick, no write-back).
            aiml_ser_free_decoded(dst, kv->ser_nodes, kv->ser_n);
            aiml::rt::mem_fill(dst, 0, static_cast<size_t>(kv->val_size));
            // spec/61 §5 (memV3): the memset nulled every container-handle field, but a container FIELD
            // is never null — the caller's next `.len`/`.at` on dst would deref null. Re-init empty
            // handles so the caller reads a valid empty list/map/buffer (test_kv_get_copy_at F3/FAIL 10).
            aiml_ser_init_empty_containers(dst, kv->ser_nodes, kv->ser_n);
            return -1;
        }
        return 1;
    }
    // Non-serialized typed value: plain byte copy of val_size bytes.
    if (kv->val_size > 0) {
        aiml::rt::mem_copy(dst, val_ptr, static_cast<size_t>(kv->val_size));
        return 1;
    }
    // val_size==0 (pointer-stored / non-typed): copy the stored pointer.
    aiml::rt::mem_copy(dst, val_ptr, sizeof(void*));
    return 1;
}

extern "C" int32_t aiml_db_kv_has(void* kv_ptr, const char* key) {
    if (kv_ptr == nullptr || key == nullptr) { return 0; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (kv->persistent) { return kv_lookup(kv, key, nullptr) ? 1 : 0; }
    return kv->map.count(key) != 0 ? 1 : 0;
}

extern "C" int32_t aiml_db_kv_len(void* kv_ptr) {
    if (kv_ptr == nullptr) { return 0; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (kv->persistent) { return kv_live_count(kv); }
    return static_cast<int32_t>(kv->map.size());
}

// spec/71 §1.2: Kv.keys() — every live key, sorted, appended as owned strings to the
// list<string> at `list_ptr` ({i32 size, i32 cap, void* data}, the list header layout).
extern "C" int32_t aiml_db_kv_keys_fill(void* kv_ptr, void* list_ptr) {
    struct ListRaw { int32_t size; int32_t capacity; void* data; };
    if (kv_ptr == nullptr || list_ptr == nullptr) { return 0; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    auto* const list = static_cast<ListRaw*>(list_ptr);
    std::vector<std::string> keys;
    {
        std::lock_guard<std::mutex> lock(kv->mtx);
        if (!kv->persistent) {
            for (auto& e : kv->map) { keys.push_back(e.first); }
        } else {
            std::unordered_map<std::string, bool> live;   // key -> live
            for (uint64_t i = 0; kv->idx_entries != nullptr && i < kv->idx_count; ++i) {
                const AimlKvIdxEntry& e = kv->idx_entries[i];
                live[std::string(&kv->idx_keys[e.key_off], e.key_len)] = true;
            }
            for (auto& e : kv->index) { live[e.first] = e.second.offset != KV_IDX_TOMB; }
            for (auto& e : live) { if (e.second) { keys.push_back(e.first); } }
        }
    }
    std::sort(keys.begin(), keys.end());
    const int32_t need = list->size + static_cast<int32_t>(keys.size());
    if (need > list->capacity) {
        int32_t cap = list->capacity > 0 ? list->capacity : 8;
        while (cap < need) { cap *= 2; }
        void* const grown = aiml::rt::mem_resize(list->data, static_cast<size_t>(cap) * sizeof(char*));
        if (grown == nullptr) { return list->size; }
        list->data = grown;
        list->capacity = cap;
    }
    char** const out = static_cast<char**>(list->data);
    for (const std::string& k : keys) { out[list->size] = aiml_str_dup(k.c_str()); ++list->size; }
    return list->size;
}

extern "C" void aiml_db_kv_delete(void* kv_ptr, const char* key) {
    if (kv_ptr == nullptr || key == nullptr) { return; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (kv->persistent) {
        if (!kv_lookup(kv, key, nullptr)) { return; }
        kv_wal_write_delete(kv, key);
        if (kv->ser_nodes != nullptr) { kv_decoded_evict(kv, key); }
        if (kv->idx_entries != nullptr) {
            // spec/31 §6.2.1: if the key is in the dump, a tombstone must
            // hide it -- an erase in the overflow would fetch it back from the dump
            // on the next lookup.
            kv->index[key] = AimlKvValueLoc{KV_IDX_TOMB, 0};
        } else {
            kv->index.erase(key);
        }
        return;
    }
    // Non-persistent
    auto it = kv->map.find(key);
    if (it == kv->map.end()) { return; }
    if (kv->ser_nodes != nullptr) {
        kv_decoded_evict(kv, key);
    } else if (kv->val_size == 0 && !kv->blob_only) {
        char* ptr = nullptr;
        aiml::rt::mem_copy(&ptr, it->second.data(), sizeof(char*));
        aiml::rt::mem_release(ptr);
    } else {
        // No other case.
    }
    kv->map.erase(it);
}

// ── Blob operations for buffer persistence ──────────────────────────────────
// set_blob: stores raw binary data as a single KV entry (uses WAL like normal set)
extern "C" void aiml_db_kv_set_blob(void* kv_ptr, const char* key,
                                      const void* data, int32_t size) {
    if (kv_ptr == nullptr || key == nullptr || data == nullptr || size <= 0) { return; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    kv->blob_only = true;  // mark as blob-mode (no strdup entries to free)
    if (kv->persistent && kv->wal_fd >= 0) {
        kv_wal_write_set_blob(kv, key, data, static_cast<uint32_t>(size));
        const uint64_t value_offset = kv->wal_used - static_cast<uint32_t>(size);
        kv->index[key] = AimlKvValueLoc{value_offset, static_cast<uint32_t>(size)};
    } else {
        std::vector<uint8_t> buf(static_cast<size_t>(size));
        aiml::rt::mem_copy(buf.data(), data, static_cast<size_t>(size));
        kv->map[key] = std::move(buf);
    }
}

// get_blob: returns pointer to raw data + writes size to out_size
// Returns nullptr if key not found. Data valid until next set/delete on same key.
extern "C" void* aiml_db_kv_get_blob(void* kv_ptr, const char* key, int32_t* out_size) {
    if (kv_ptr == nullptr || key == nullptr) { if (out_size != nullptr) { *out_size = 0; } return nullptr; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (kv->persistent) {
        AimlKvValueLoc loc{};
        if (!kv_lookup(kv, key, &loc)) { if (out_size != nullptr) { *out_size = 0; } return nullptr; }
        if (out_size != nullptr) { *out_size = static_cast<int32_t>(loc.length); }
        return const_cast<char*>(&static_cast<const char*>(kv->wal_mmap)[loc.offset]);
    }
    // Non-persistent: legacy map path
    auto it = kv->map.find(key);
    if (it == kv->map.end()) { if (out_size != nullptr) { *out_size = 0; } return nullptr; }
    if (out_size != nullptr) { *out_size = static_cast<int32_t>(it->second.size()); }
    return it->second.data();
}

extern "C" void aiml_db_kv_clear(void* kv_ptr) {
    if (kv_ptr == nullptr) { return; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    if (kv->persistent && kv->wal_fd >= 0) {
        // Truncate WAL — clear is atomic. Detach mmap first (truncate would
        // invalidate the mapping), re-init header, re-attach mmap.
        kv_mmap_detach(kv);
#ifdef __EMSCRIPTEN__
        aiml_db_web_clear(kv->store_name.c_str());
        if (!kv_mmap_attach(kv)) { _exit(1); }
#else
        const bool typed = (kv->ser_nodes != nullptr);
        bool rewritten = ftruncate(kv->wal_fd, 0) == 0;
        if (rewritten) { rewritten = kv_wal_init_header(kv->wal_fd, typed, kv->val_size); }
        if (!rewritten) {
            aiml::rt::err_print(
                "[AionDB] FATAL: kv_clear: cannot rewrite header for '%s'\n",
                kv->wal_path.c_str());
            _exit(1);
        }
        if (!kv_mmap_attach(kv)) {
            // kv_mmap_attach already printed a FATAL message; refuse to leave
            // the store in a zombie state where writes silently fail.
            _exit(1);
        }
        // wal_used was read from the header by kv_mmap_attach
#endif
    }
    // Decoded-Cache leeren (typed)
    kv_decoded_clear_all(kv);
    // Non-persistent: kv->map mit strdup'd Strings leeren
    if (!kv->persistent && kv->val_size == 0 && !kv->blob_only) {
        for (auto& [k, v] : kv->map) {
            char* ptr = nullptr;
            aiml::rt::mem_copy(&ptr, v.data(), sizeof(char*));
            aiml::rt::mem_release(ptr);
        }
    }
    kv->index.clear();
    kv->map.clear();
    kv->blob_only = false;
    // spec/31 §6.2.1: a dump left lying around would repopulate the emptied store
    // on the next open.  The fingerprint would catch it anyway,
    // but relying on a check where deletion is
    // unambiguous would be careless.
    if (kv->index_dump) {
        kv_idx_detach(kv);
        if (!kv->idx_path.empty()) { static_cast<void>(unlink(kv->idx_path.c_str())); }
    }
    // The secondary indexes belong to the store: an emptied store must not
    // return hits any more (spec/45).  Applies without index_dump too -- then
    // there is just nothing to delete.
    kv_sidx_unlink_all(kv);
}

// Evict: drop in-memory data while keeping the index intact.
// Persistent: madvise(MADV_DONTNEED) returns mmap'd pages to the OS;
// kernel re-faults them transparently on the next read via the index.
// Non-persistent: kv->map is cleared (no WAL → data is lost).
// Decoded-cache (typed) is always cleared.
extern "C" void aiml_db_kv_evict(void* kv_ptr) {
    if (kv_ptr == nullptr) { return; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    // Decoded-cache (typed) freigeben
    kv_decoded_clear_all(kv);
#ifdef __EMSCRIPTEN__
    if (kv->persistent) { return; }   // the image in the heap is what `get` reads (spec/31 §6.11)
#endif
    if (kv->persistent) {
        // 1) Shrink the mapping to the actual end of the WAL → virtual
        //    address space is returned, the apparent file size drops.
        // 2) madvise(MADV_DONTNEED) on the remaining region → RSS drops.
        // The index stays intact; reads page the data back in on demand.
        intptr_t page = sysconf(_SC_PAGESIZE);
        if (page <= 0) { page = 4096; }
        if (kv->wal_mmap != nullptr && kv->wal_used > 0) {
            size_t aligned_used = (static_cast<size_t>(kv->wal_used) + static_cast<size_t>(page) - 1)
                                  & ~(static_cast<size_t>(page) - 1);
            // Mindestens header-grosse Page beibehalten
            if (aligned_used < static_cast<size_t>(page)) { aligned_used = static_cast<size_t>(page); }
            if (aligned_used < kv->wal_mmap_size) {
                void* const p = mremap(kv->wal_mmap, kv->wal_mmap_size,
                                 aligned_used, 0);
                if (p != MAP_FAILED) {
                    kv->wal_mmap      = p;
                    kv->wal_mmap_size = aligned_used;
                    // ftruncate gives back the apparent file size — Antigravity-friendly
                    static_cast<void>(ftruncate(kv->wal_fd, static_cast<off_t>(aligned_used)));
                }
                // ignore mremap-shrink errors — the data stays valid,
                // only the footprint stays in its current state
            }
            (void)madvise(kv->wal_mmap, kv->wal_mmap_size, MADV_DONTNEED);
        }
    } else {
        // Non-persistent: strdup'd Strings im map freigeben + map leeren
        if (kv->val_size == 0 && !kv->blob_only) {
            for (auto& [k, v] : kv->map) {
                char* ptr = nullptr;
                aiml::rt::mem_copy(&ptr, v.data(), sizeof(char*));
                aiml::rt::mem_release(ptr);
            }
        }
        kv->index.clear();
        kv->map.clear();
    }
    // NOTE: WAL fd, mmap, file and (for persistent) the index stay intact
}


// ─────────────────────────────────────────────────────────────────────────────
// Iterator implementation
// ─────────────────────────────────────────────────────────────────────────────

namespace {
struct AimlIterator {
    int32_t type;               // 0 = kv_keys (future: 1=list, 2=store, 3=map)
    // KV live iterator — no copy, points directly into either index (persistent)
    // or map (non-persistent). Caller must NOT modify the KV during iteration.
    AimlKv* kv;
    bool persistent_path;   // true → use idx_cur; false → use map_cur
    std::unordered_map<std::string, AimlKvValueLoc>::iterator idx_cur;
    std::unordered_map<std::string, AimlKvValueLoc>::iterator idx_end;
    std::unordered_map<std::string, std::vector<uint8_t>>::iterator map_cur;
    std::unordered_map<std::string, std::vector<uint8_t>>::iterator map_end;
    // ── Index dump (spec/31 §6.2.1) ────────────────────────────────────────
    // With a dump the overflow runs first, then the dump without the keys hidden
    // by it.  Dump keys are in the mmap WITHOUT \0, a
    // pointer to them would not be a valid C string -- hence one
    // copy per step.  Without a dump the old route stays untouched, so that the
    // lifetime of the returned pointers does not change.
    bool        dump_path = false;
    uint64_t    dump_pos  = 0;
    bool        have      = false;
    std::string cur_key;   // next key
    std::string ret_key;   // the last one returned, valid until the next call
};

// Provide the next live key: overflow before dump.
static void iter_kv_advance(AimlIterator* it) {
    it->have = false;
    AimlKv* const kv = it->kv;
    while (it->idx_cur != it->idx_end) {
        const std::string key  = it->idx_cur->first;
        const uint64_t    off  = it->idx_cur->second.offset;
        ++it->idx_cur;
        if (off != KV_IDX_TOMB) {               // a tombstone is not an entry
            it->cur_key = key;
            it->have    = true;
            return;
        }
    }
    while (it->dump_pos < kv->idx_count) {
        const AimlKvIdxEntry& de = kv->idx_entries[it->dump_pos++];
        std::string key(&kv->idx_keys[de.key_off], de.key_len);
        if (kv->index.find(key) == kv->index.end()) {  // otherwise the overflow wins
            it->cur_key = std::move(key);
            it->have    = true;
            return;
        }
    }
}
}  // namespace

extern "C" void* aiml_iter_create_kv(void* kv_ptr) {
    if (kv_ptr == nullptr) { return nullptr; }
    AimlKv* const kv = static_cast<AimlKv*>(kv_ptr);
    std::lock_guard<std::mutex> lock(kv->mtx);
    auto* const it = new AimlIterator();
    it->type = 0;
    it->kv   = kv;
    it->persistent_path = kv->persistent;
    it->dump_path = (kv->persistent && kv->idx_entries != nullptr);
    if (it->persistent_path) {
        it->idx_cur = kv->index.begin();
        it->idx_end = kv->index.end();
        if (it->dump_path) { it->dump_pos = 0; iter_kv_advance(it); }
    } else {
        it->map_cur = kv->map.begin();
        it->map_end = kv->map.end();
    }
    return it;
}

extern "C" const char* aiml_iter_next(void* iter_ptr) {
    if (iter_ptr == nullptr) { return ""; }
    AimlIterator* const it = static_cast<AimlIterator*>(iter_ptr);
    if (it->dump_path) {
        if (!it->have) { return ""; }
        it->ret_key = it->cur_key;
        iter_kv_advance(it);
        return it->ret_key.c_str();
    }
    if (it->persistent_path) {
        if (it->idx_cur == it->idx_end) { return ""; }
        const char* const key = it->idx_cur->first.c_str();
        ++it->idx_cur;
        return key;
    }
    if (it->map_cur == it->map_end) { return ""; }
    const char* const key = it->map_cur->first.c_str();
    ++it->map_cur;
    return key;
}

extern "C" int32_t aiml_iter_has_next(void* iter_ptr) {
    if (iter_ptr == nullptr) { return 0; }
    AimlIterator* const it = static_cast<AimlIterator*>(iter_ptr);
    if (it->dump_path) { return it->have ? 1 : 0; }
    if (it->persistent_path) { return (it->idx_cur != it->idx_end) ? 1 : 0; }
    return (it->map_cur != it->map_end) ? 1 : 0;
}

extern "C" void aiml_iter_reset(void* iter_ptr) {
    if (iter_ptr == nullptr) { return; }
    AimlIterator* const it = static_cast<AimlIterator*>(iter_ptr);
    if (it->persistent_path) {
        it->idx_cur = it->kv->index.begin();
        it->idx_end = it->kv->index.end();
        if (it->dump_path) { it->dump_pos = 0; it->have = false; iter_kv_advance(it); }
    } else {
        it->map_cur = it->kv->map.begin();
        it->map_end = it->kv->map.end();
    }
}

extern "C" void aiml_iter_free(void* iter_ptr) {
    if (iter_ptr == nullptr) { return; }
    delete static_cast<AimlIterator*>(iter_ptr);
}

// ─────────────────────────────────────────────────────────────────────────────
// VecStore implementation
// ─────────────────────────────────────────────────────────────────────────────

extern "C" void* aiml_db_vec_open(const char* name, int32_t dims) {
    if (dims <= 0) { return nullptr; }
    std::string nm = name != nullptr ? name : "vec";
    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = non_persist_vecs_by_name().find(nm);
    if (it != non_persist_vecs_by_name().end()) { return it->second->dims == dims ? it->second : nullptr; }
    AimlVecStore* const vs = new AimlVecStore();
    vs->dims = dims;
    non_persist_vecs_by_name()[nm] = vs;
    return vs;
}

// WAL format per record: [id_len:u32][id:N bytes][dims * sizeof(float) bytes] sets an id;
// [id_len | VEC_WAL_DELETE : u32][id:N bytes] deletes it (spec/71 §1.4).  Files written before
// delete existed never have the bit set (ids are capped at 1 MiB).
namespace {
static const uint32_t VEC_WAL_DELETE = 0x80000000U;
}  // namespace

namespace {
static void vec_wal_write_insert(const AimlVecStore* vs, const char* id, const float32_t* emb) {
    if (!(vs->wal_fd < 0)) {
        uint32_t id_len = static_cast<uint32_t>(aiml::rt::str_length(id));
        std::string rec;
        wal_put(rec, &id_len, 4);
        wal_put(rec, id, id_len);
        wal_put(rec, emb, static_cast<size_t>(vs->dims) * sizeof(float));
        static_cast<void>(wal_append_record(vs->wal_fd, rec, "vector store"));
    }
}

static void vec_wal_write_delete(const AimlVecStore* vs, const char* id) {
    if (!(vs->wal_fd < 0)) {
        const uint32_t id_len = static_cast<uint32_t>(aiml::rt::str_length(id));
        uint32_t tag = id_len | VEC_WAL_DELETE;
        std::string rec;
        wal_put(rec, &tag, 4);
        wal_put(rec, id, id_len);
        static_cast<void>(wal_append_record(vs->wal_fd, rec, "vector store"));
    }
}

static intptr_t vec_find(const AimlVecStore* vs, const std::string& id) {
    const auto found = vs->id_slots.find(id);
    return found == vs->id_slots.end() ? -1 : static_cast<intptr_t>(found->second);
}

// spec/71 §1.4: set(k, vec) — one vector per id; an existing id is overwritten.
static void vec_mem_set(AimlVecStore* vs, const std::string& id, const float32_t* emb) {
    float32_t norm = 0.0F;
    for (int32_t d = 0; d < vs->dims; d++) { norm += emb[d] * emb[d]; }
    const intptr_t at = vec_find(vs, id);
    if (at >= 0) {
        std::copy(emb, &emb[vs->dims], vs->embeddings.begin() + static_cast<size_t>(at) * vs->dims);
        vs->norms[static_cast<size_t>(at)] = sqrtf(norm);
    } else {
        // Reserve geometrically and allocate the string/map node before
        // changing dense arrays, so an allocation failure cannot split them.
        const size_t slot = vs->ids.size();
        std::string owned_id = id;
        const size_t next = slot + 1;
        if (next > vs->ids.capacity()) { vs->ids.reserve(std::max(next, vs->ids.capacity() * 2)); }
        if (next > vs->norms.capacity()) { vs->norms.reserve(std::max(next, vs->norms.capacity() * 2)); }
        const size_t coordinates = next * static_cast<size_t>(vs->dims);
        if (coordinates > vs->embeddings.capacity()) {
            vs->embeddings.reserve(std::max(coordinates, vs->embeddings.capacity() * 2));
        }
        vs->id_slots.emplace(id, slot);
        vs->ids.push_back(std::move(owned_id));
        vs->embeddings.insert(vs->embeddings.end(), emb, &emb[vs->dims]);
        vs->norms.push_back(sqrtf(norm));
    }
}

static int32_t vec_mem_delete(AimlVecStore* vs, const std::string& id) {
    const intptr_t at = vec_find(vs, id);
    int32_t ret_val = 0;
    if (!(at < 0)) {
        const size_t slot = static_cast<size_t>(at);
        const size_t last = vs->ids.size() - 1;
        vs->id_slots.erase(id);
        if (slot != last) {
            // Repair the moved vector's index entry. The index is a total bijection
            // with the dense arrays (spec/31 §3.5), so this lookup always finds the
            // moved ID; guard it anyway so a hypothetical desync is a safe no-op and
            // never a null dereference.
            const auto moved = vs->id_slots.find(vs->ids[last]);
            if (moved != vs->id_slots.end()) { moved->second = slot; }
            vs->ids[slot] = std::move(vs->ids[last]);
            const auto from = vs->embeddings.begin() + last * vs->dims;
            std::copy(from, from + vs->dims, vs->embeddings.begin() + slot * vs->dims);
            vs->norms[slot] = vs->norms[last];
        }
        vs->ids.pop_back();
        vs->norms.pop_back();
        vs->embeddings.resize(last * vs->dims);
        ret_val = 1;
    }
    return ret_val;
}

static void vec_wal_replay(AimlVecStore* vs) {
    if (!(vs->wal_fd < 0)) {
        static_cast<void>(lseek(vs->wal_fd, 0, SEEK_SET));
        const size_t emb_bytes = static_cast<size_t>(vs->dims) * sizeof(float);
        std::vector<float> buf(static_cast<size_t>(vs->dims));
        uint32_t tag{};
        while (read(vs->wal_fd, &tag, 4) == 4) {
            const bool del = (tag & VEC_WAL_DELETE) != 0;
            const uint32_t id_len = tag & ~VEC_WAL_DELETE;
            if (id_len > 1024 * 1024) { break; } // sanity limit
            std::string id(id_len, '\0');
            if (id_len > 0) {
                if (static_cast<uint32_t>(read(vs->wal_fd, id.data(), id_len)) != id_len) { break; }
            }
            if (del) {
                static_cast<void>(vec_mem_delete(vs, id));
            } else {
                if (read(vs->wal_fd, buf.data(), emb_bytes) != static_cast<ssize_t>(emb_bytes)) { break; }
                vec_mem_set(vs, id, buf.data());
            }
        }
    }
}
}  // namespace

extern "C" void* aiml_db_vec_open_persist(const char* name, int32_t dims,
                                            const char* base_path) {
#ifdef __EMSCRIPTEN__
    db_web_not_durable("VecStore", name);
#endif
    if (dims <= 0) { return nullptr; }
    std::string dir = resolve_aiondb_dir(base_path);
    std::string nm = name != nullptr ? name : "vec";
    std::string registry_key = dir + nm;

    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = persistent_vecs_by_name().find(registry_key);
    if (it != persistent_vecs_by_name().end()) { return it->second->dims == dims ? it->second : nullptr; }

    db_mkdir_p(dir);
    AimlVecStore* const vs = new AimlVecStore();
    vs->dims       = dims;
    vs->persistent = true;
    vs->wal_path   = dir + nm + ".vecwal";
    const int32_t fd = open(vs->wal_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (fd >= 0) {
        vs->wal_fd = fd;
        vec_wal_replay(vs);
        static_cast<void>(lseek(fd, 0, SEEK_END)); // append mode
    }
    persistent_vecs_by_name()[registry_key] = vs;
    persistent_vecs().push_back(vs);
    return vs;
}

extern "C" int32_t aiml_db_vec_checkpoint(void* vs_ptr) {
    if (vs_ptr == nullptr) { return -1; }
    AimlVecStore* const vs = static_cast<AimlVecStore*>(vs_ptr);
    std::lock_guard<std::shared_mutex> lock(vs->mtx);
    if (!vs->persistent || vs->wal_fd < 0) { return 0; }
    // Compact: truncate + rewrite all entries
    std::string all;
    for (size_t i = 0; i < vs->ids.size(); i++) {
        uint32_t id_len = static_cast<uint32_t>(vs->ids[i].size());
        wal_put(all, &id_len, 4);
        wal_put(all, vs->ids[i].data(), id_len);
        wal_put(all, &vs->embeddings[static_cast<size_t>(i) * vs->dims], static_cast<size_t>(vs->dims) * sizeof(float));
    }
    // Each step runs only while the ones before it succeeded.
    bool written = ftruncate(vs->wal_fd, 0) == 0;
    if (written) { written = lseek(vs->wal_fd, 0, SEEK_SET) == 0; }
    if (written) { written = wal_write_all(vs->wal_fd, all.data(), all.size()); }
    if (written) { written = fsync(vs->wal_fd) == 0; }
    if (!written) {
        aiml::rt::err_print("[db] vector store: checkpoint failed: %s\n", aiml::rt::error_text(aiml::rt::last_error()));
        return -1;
    }
    return 0;
}

extern "C" void aiml_db_vec_set(void* vs_ptr, const char* id, const float32_t* emb, int32_t dims) {
    if (vs_ptr == nullptr || id == nullptr || emb == nullptr) { return; }
    AimlVecStore* const vs = static_cast<AimlVecStore*>(vs_ptr);
    if (dims != vs->dims) { return; }
    std::lock_guard<std::shared_mutex> lock(vs->mtx);
    vec_mem_set(vs, id, emb);
    if (vs->persistent) { vec_wal_write_insert(vs, id, emb); }
}

extern "C" int32_t aiml_db_vec_delete(void* vs_ptr, const char* id) {
    if (vs_ptr == nullptr || id == nullptr) { return 0; }
    AimlVecStore* const vs = static_cast<AimlVecStore*>(vs_ptr);
    std::lock_guard<std::shared_mutex> lock(vs->mtx);
    const int32_t had = vec_mem_delete(vs, id);
    if (had != 0 && vs->persistent) { vec_wal_write_delete(vs, id); }
    return had;
}

// dot-only similarity helper — norms are precomputed
namespace {
static float32_t cosine_sim_prenorm(const float32_t* a, float32_t norm_a,
                                const float32_t* b, float32_t norm_b,
                                int32_t dims) {
    float32_t dot = 0.0F;
    for (int32_t i = 0; i < dims; i++) { dot += a[i] * b[i]; }
    const float32_t denom = norm_a * norm_b;
    return (denom < 1e-10F) ? 0.0F : dot / denom;
}
}  // namespace

// Checked entry point used by newly compiled programs. Keep the old ABI below for
// binaries already compiled against the four-argument entry point.
extern "C" void aiml_db_vec_search_checked(void* vs_ptr, const float32_t* query,
                                            int32_t query_dims, int32_t k, void* result_list) {
    if (vs_ptr == nullptr || query == nullptr || result_list == nullptr) { return; }
    AimlVecStore* const vs = static_cast<AimlVecStore*>(vs_ptr);
    AimlListRaw* const list = static_cast<AimlListRaw*>(result_list);

    std::shared_lock<std::shared_mutex> lock(vs->mtx);
    const int32_t n = static_cast<int32_t>(vs->ids.size());
    if (n == 0 || k <= 0 || query_dims != vs->dims) { return; }

    float32_t qnorm = 0.0F;
    for (int32_t d = 0; d < vs->dims; d++) {
        if (!std::isfinite(query[d])) { return; }
        qnorm += query[d] * query[d];
    }
    qnorm = sqrtf(qnorm);
    if (!std::isfinite(qnorm)) { return; }

    using Scored = std::pair<float, int32_t>;
    // "Better" orders descending by score, ascending by ID. With this
    // comparator the heap root is the worst retained candidate.
    const auto better = [vs](const Scored& a, const Scored& b) {
        if (a.first != b.first) { return a.first > b.first; }
        return vs->ids[a.second] < vs->ids[b.second];
    };
    const int32_t limit = std::min(k, n);
    std::vector<Scored> scores;
    scores.reserve(static_cast<size_t>(limit));
    for (int32_t i = 0; i < n; i++) {
        const float32_t* const emb = &vs->embeddings.data()[static_cast<size_t>(i) * vs->dims];
        const float32_t score = cosine_sim_prenorm(query, qnorm, emb, vs->norms[i], vs->dims);
        if (!std::isfinite(score)) { continue; }
        const Scored candidate{score, i};
        if (scores.size() < static_cast<size_t>(limit)) {
            scores.push_back(candidate);
            std::push_heap(scores.begin(), scores.end(), better);
        } else if (better(candidate, scores.front())) {
            std::pop_heap(scores.begin(), scores.end(), better);
            scores.back() = candidate;
            std::push_heap(scores.begin(), scores.end(), better);
        }
    }

    std::sort_heap(scores.begin(), scores.end(), better);
    const int32_t actual_k = static_cast<int32_t>(scores.size());
    if (actual_k == 0) { return; }
    if (list->data == nullptr || list->capacity < actual_k) {
        aiml::rt::mem_release(list->data);
        list->data     = static_cast<void**>(aiml::rt::mem_alloc(static_cast<size_t>(actual_k) * sizeof(void*)));
        list->capacity = actual_k;
    }
    for (int32_t i = 0; i < actual_k; i++) {
        AimlVecResult* const r = static_cast<AimlVecResult*>(aiml::rt::mem_alloc(sizeof(AimlVecResult)));
        r->id = aiml_str_dup(vs->ids[scores[i].second].c_str());
        r->score = scores[i].first;
#if UINTPTR_MAX > 0xFFFFFFFFU
        aiml::rt::mem_fill(r->_pad.data(), 0, 4);
#endif
        list->data[i] = r;
    }
    list->size = actual_k;
}

extern "C" void aiml_db_vec_search(void* vs_ptr, const float32_t* query, int32_t k, void* result_list) {
    if (vs_ptr == nullptr) { return; }
    const AimlVecStore* const vs = static_cast<AimlVecStore*>(vs_ptr);
    // Legacy callers do not pass a length, and retain the original buffer contract.
    aiml_db_vec_search_checked(vs_ptr, query, vs->dims, k, result_list);
}

extern "C" int32_t aiml_db_vec_len(void* vs_ptr) {
    if (vs_ptr == nullptr) { return 0; }
    AimlVecStore* const vs = static_cast<AimlVecStore*>(vs_ptr);
    std::shared_lock<std::shared_mutex> lock(vs->mtx);
    return static_cast<int32_t>(vs->ids.size());
}

// ─────────────────────────────────────────────────────────────────────────────
// TimeSeries<T> implementation
// ─────────────────────────────────────────────────────────────────────────────

extern "C" void* aiml_db_ts_open(const char* name, int64_t elem_size) {
    if (elem_size <= 0) { return nullptr; }
    std::string nm = name != nullptr ? name : "ts";
    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = non_persist_ts_by_name().find(nm);
    if (it != non_persist_ts_by_name().end()) { return it->second; }
    AimlTimeSeries* const ts = new AimlTimeSeries();
    ts->elem_size = elem_size;
    non_persist_ts_by_name()[nm] = ts;
    return ts;
}

extern "C" void* aiml_db_ts_open_persist(const char* name, int64_t elem_size,
                                           const char* base_path) {
#ifdef __EMSCRIPTEN__
    db_web_not_durable("TimeSeries", name);
#endif
    if (elem_size <= 0) { return nullptr; }
    std::string dir = resolve_aiondb_dir(base_path);
    std::string nm  = name != nullptr ? name : "ts";
    std::string registry_key = dir + nm;

    std::lock_guard<std::mutex> lock(g_db_mutex);
    auto it = persistent_ts_by_name().find(registry_key);
    if (it != persistent_ts_by_name().end()) { return it->second; }

    db_mkdir_p(dir);
    AimlTimeSeries* const ts = new AimlTimeSeries();
    ts->elem_size   = elem_size;
    ts->persistent  = true;
    ts->log_path    = dir + nm + ".tslog";
    const int32_t fd = open(ts->log_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
    if (fd >= 0) {
        ts->log_fd = fd;
        // Replay: each record = [int64 timestamp][elem_size bytes]
        static_cast<void>(lseek(fd, 0, SEEK_SET));
        std::vector<uint8_t> buf(static_cast<size_t>(elem_size));
        int64_t ts_val{};
        while (read(fd, &ts_val, sizeof(int64_t)) == static_cast<ssize_t>(sizeof(int64_t))) {
            const ssize_t n = read(fd, buf.data(), static_cast<size_t>(elem_size));
            if (n != static_cast<ssize_t>(elem_size)) { break; }
            ts->data.insert(ts->data.end(), buf.begin(), buf.end());
            ts->timestamps.push_back(ts_val);
            ts->count++;
        }
        static_cast<void>(lseek(fd, 0, SEEK_END)); // append mode
    }
    persistent_ts_by_name()[registry_key] = ts;
    persistent_ts().push_back(ts);
    return ts;
}

extern "C" int32_t aiml_db_ts_checkpoint(void* ts_ptr) {
    if (ts_ptr == nullptr) { return -1; }
    AimlTimeSeries* const ts = static_cast<AimlTimeSeries*>(ts_ptr);
    std::lock_guard<std::mutex> lock(ts->mtx);
    if (!ts->persistent || ts->log_fd < 0) { return 0; }
    return fsync(ts->log_fd) == 0 ? 0 : -1;
}

extern "C" void aiml_db_ts_append(void* ts_ptr, const void* elem,
                                   int64_t elem_size, int64_t timestamp) {
    if (ts_ptr == nullptr || elem == nullptr) { return; }
    AimlTimeSeries* const ts = static_cast<AimlTimeSeries*>(ts_ptr);
    std::lock_guard<std::mutex> lock(ts->mtx);
    if (ts->persistent && ts->log_fd >= 0) {
        std::string rec;
        wal_put(rec, &timestamp, sizeof(int64_t));
        wal_put(rec, elem, static_cast<size_t>(ts->elem_size));
        static_cast<void>(wal_append_record(ts->log_fd, rec, "time series"));
    }
    const uint8_t* const src = static_cast<const uint8_t*>(elem);
    ts->data.insert(ts->data.end(), src, &src[static_cast<size_t>(ts->elem_size)]);
    ts->timestamps.push_back(timestamp);
    ts->count++;
}

extern "C" void* aiml_db_ts_at(void* ts_ptr, int64_t timestamp) {
    if (ts_ptr == nullptr) { return nullptr; }
    AimlTimeSeries* const ts = static_cast<AimlTimeSeries*>(ts_ptr);
    std::lock_guard<std::mutex> lock(ts->mtx);
    if (ts->count == 0) { return nullptr; }
    // Last entry with timestamp <= t
    auto it = std::upper_bound(ts->timestamps.begin(), ts->timestamps.end(), timestamp);
    if (it == ts->timestamps.begin()) { return nullptr; }
    --it;
    const int32_t idx = static_cast<int32_t>((it - ts->timestamps.begin()));
    return &ts->data.data()[static_cast<size_t>(idx) * static_cast<size_t>(ts->elem_size)];
}

extern "C" void aiml_db_ts_range(void* ts_ptr, int64_t from, int64_t to, void* result_list) {
    if (ts_ptr == nullptr || result_list == nullptr) { return; }
    AimlTimeSeries* const ts   = static_cast<AimlTimeSeries*>(ts_ptr);
    std::lock_guard<std::mutex> lock(ts->mtx);
    AimlListRaw*    const list = static_cast<AimlListRaw*>(result_list);

    if (ts->count == 0) { return; }
    auto begin_it = std::lower_bound(ts->timestamps.begin(), ts->timestamps.end(), from);
    auto end_it   = std::upper_bound(ts->timestamps.begin(), ts->timestamps.end(), to);
    const int32_t n = static_cast<int32_t>((end_it - begin_it));
    if (n <= 0) { return; }

    if (list->data == nullptr || list->capacity < n) {
        aiml::rt::mem_release(list->data);
        list->data     = static_cast<void**>(aiml::rt::mem_alloc(static_cast<size_t>(n) * sizeof(void*)));
        list->capacity = n;
    }
    const int32_t base_idx = static_cast<int32_t>((begin_it - ts->timestamps.begin()));
    for (int32_t i = 0; i < n; i++) {
        list->data[i] = &ts->data.data()[static_cast<size_t>((base_idx + i)) * static_cast<size_t>(ts->elem_size)];
    }
    list->size = n;
}

extern "C" int32_t aiml_db_ts_len(void* ts_ptr) {
    if (ts_ptr == nullptr) { return 0; }
    AimlTimeSeries* const ts = static_cast<AimlTimeSeries*>(ts_ptr);
    std::lock_guard<std::mutex> lock(ts->mtx);
    return ts->count;
}

// ─────────────────────────────────────────────────────────────────────────────
// Store iteration helpers — used by db.run_system and db.query
// ─────────────────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_db_store_total(void* store_ptr) {
    if (store_ptr == nullptr) { return 0; }
    return static_cast<AimlStore*>(store_ptr)->total;
}

extern "C" int32_t aiml_db_store_is_active(void* store_ptr, int32_t slot) {
    if (store_ptr == nullptr || slot < 1) { return 0; }
    AimlStore* const s = static_cast<AimlStore*>(store_ptr);
    const int32_t idx = slot - 1;
    if (s->column_layout) {
        if (idx >= static_cast<int32_t>(s->col_active.size())) { return 0; }
        return s->col_active[static_cast<size_t>(idx)] != 0 ? 1 : 0;
    } else if (s->persistent) {
        if (s->typed_persistent && s->ser_nodes != nullptr) {
            if (idx >= static_cast<int32_t>(s->mem_active.size())) { return 0; }
            return s->mem_active[static_cast<size_t>(idx)] != 0 ? 1 : 0;
        }
        if (idx >= s->total || s->active_ptr == nullptr) { return 0; }
        return s->active_ptr[static_cast<size_t>(idx)] != 0 ? 1 : 0;
    } else {
        if (idx >= static_cast<int32_t>(s->mem_active.size())) { return 0; }
        return s->mem_active[static_cast<size_t>(idx)] != 0 ? 1 : 0;
    }
}

extern "C" void* aiml_db_store_get_ptr(void* store_ptr, int32_t slot) {
    return aiml_db_store_get(store_ptr, slot);
}

namespace {
typedef int32_t (*AimlPredicateFn)(const void*);
}  // namespace

extern "C" void aiml_db_store_query(void* store_ptr, void* pred_fn,
                                     int32_t ord_off, int32_t ord_sz, int32_t ord_dir,
                                     int32_t limit, int32_t offset,
                                     void* result_list) {
    if (store_ptr == nullptr || result_list == nullptr) { return; }
    AimlStore*      const s    = static_cast<AimlStore*>(store_ptr);
    AimlListRaw*    const list = static_cast<AimlListRaw*>(result_list);
    const AimlPredicateFn pred = reinterpret_cast<AimlPredicateFn>(pred_fn);

    // 1. Collect all matching elements (predicate only, no limit yet)
    std::vector<void*> matches;
    for (int32_t slot = 1; slot <= s->total; slot++) {
        if (aiml_db_store_is_active(store_ptr, slot) == 0) { continue; }
        void* const ptr = aiml_db_store_get(store_ptr, slot);
        if (ptr == nullptr) { continue; }
        if (pred != nullptr) {
            if (pred(ptr) == 0) { continue; }
        }
        matches.push_back(ptr);
    }

    // 2. Sort by field at ord_off (signed integer comparison, 4 or 8 bytes; else memcmp)
    if (ord_off >= 0 && ord_sz > 0 && matches.size() > 1) {
        std::sort(matches.begin(), matches.end(),
            [ord_off, ord_sz, ord_dir](const void* a, const void* b) {
                const uint8_t* fa = &static_cast<const uint8_t*>(a)[ord_off];
                const uint8_t* fb = &static_cast<const uint8_t*>(b)[ord_off];
                int32_t cmp = 0;
                if (ord_sz == 4) {
                    int32_t va{};
                    int32_t vb{};
                    aiml::rt::mem_copy(&va, fa, 4); aiml::rt::mem_copy(&vb, fb, 4);
                    cmp = (va < vb) ? -1 : (va > vb) ? 1 : 0;
                } else if (ord_sz == 8) {
                    int64_t va{};
                    int64_t vb{};
                    aiml::rt::mem_copy(&va, fa, 8); aiml::rt::mem_copy(&vb, fb, 8);
                    cmp = (va < vb) ? -1 : (va > vb) ? 1 : 0;
                } else {
                    cmp = aiml::rt::mem_compare(fa, fb, static_cast<size_t>(ord_sz));
                }
                return ord_dir == 0 ? cmp < 0 : cmp > 0;
            });
    }

    // 3. Apply offset + limit
    const int32_t start     = (offset > 0) ? offset : 0;
    const int32_t available = static_cast<int32_t>(matches.size()) - start;
    if (available <= 0) { list->size = 0; return; }
    const int32_t n = (limit >= 0 && limit < available) ? limit : available;
    if (n <= 0) { return; }

    if (list->data == nullptr || list->capacity < n) {
        aiml::rt::mem_release(list->data);
        list->data     = static_cast<void**>(aiml::rt::mem_alloc(static_cast<size_t>(n) * sizeof(void*)));
        list->capacity = n;
    }
    for (int32_t i = 0; i < n; i++) { list->data[i] = matches[static_cast<size_t>((start + i))]; }
    list->size = n;
}

// ─────────────────────────────────────────────────────────────────────────────
// Secondary Index (db_indexed modifier, spec/45_db_indexed_fields.md)
// ─────────────────────────────────────────────────────────────────────────────
//
// Indexes are pure in-memory state in V1.  Each (parent_kv, field_name) pair
// owns one AimlIndex; the registry is global so that findings_by/finding_by
// can resolve the handle from just the parent_kv variable and a field literal.
//
// For unique:true the index is a flat map<field_val, kv_key>; otherwise it's
// a 1:N map<field_val, vector<kv_key>> with set semantics (idempotent add,
// no duplicate kv_keys per field_val — see backlog Edge-Cases).

// A bucket of the 1:N index: the kv keys in INSERTION ORDER, plus the
// position of every key in it.  spec/45 "Cost of index maintenance": add and
// remove are amortised O(1), independent of the bucket size.
//
// Previously the bucket was a bare vector<string>: `add` searched it with
// std::find for duplicates, `remove` shifted it with std::remove — both
// O(bucket) per kv.set.  A bucket holds all rows that carry ONE field value,
// so for a field with few distinct values it grows to
// the size of the store, and a write batch became quadratic: per 4000
// sets, 487 ms with 4k rows and 4608 ms with 24k (cai 2026-11-04, German
// Wikipedia: a 69 s batch was not finished after 600 s).
//
// `remove` sets a grave instead of shifting and only compacts when the
// graves outnumber the live entries — that way the order is
// preserved, and compacting costs amortised O(1).  A grave is not recognisable by
// the empty key ("" is a legitimate kv key), but
// by its own marker.
namespace {
struct AimlIndexBucket {
    // `pos` OWNS the keys, `slots` points to its nodes: the nodes
    // of an unordered_map are stable (a rehash does not move them), and so
    // every key is in memory only ONCE.  A grave is nullptr —
    // it would not be recognisable by the empty key, "" is a legitimate
    // kv key.  Whoever clears a slot clears it BEFORE the pos.erase.
    std::vector<const std::string*>         slots;  // Einfuegereihenfolge
    std::unordered_map<std::string, size_t> pos;    // key → position in slots
    size_t graves = 0;

    void add(const char* kv_key) {
        auto [it, fresh] = pos.emplace(kv_key, slots.size());
        if (!fresh) { return; }                         // already in — the index is a set
        slots.push_back(&it->first);
    }
    // true if the bucket is empty afterwards (the caller then deletes it)
    bool remove(const char* kv_key) {
        auto it = pos.find(kv_key);
        if (it == pos.end()) { return pos.empty(); }
        slots[it->second] = nullptr;                // before the erase, otherwise the pointer dangles
        pos.erase(it);
        ++graves;
        if (pos.empty()) { return true; }
        if (graves > pos.size()) { compact(); }
        return false;
    }
    void compact() {
        size_t write = 0;
        for (size_t read = 0; read < slots.size(); ++read) {
            if (slots[read] != nullptr) { slots[write] = slots[read]; ++write; }
        }
        slots.resize(write);
        // Only relabel existing keys — no insert, hence no
        // rehash, hence the nodes that slots points to stay valid.
        for (size_t i = 0; i < slots.size(); ++i) { pos[*slots[i]] = i; }
        graves = 0;
    }
};

// ── Secondary index dump: format (spec/45 "Persistence") ───────────────────
// One file per (store, field).  The entries are sorted by the NORMALISED
// field value -- that is exactly what the query searches by, and writing and searching
// must use the same order (kv_idx_cmp), otherwise the binary
// search finds nothing, and does so silently.
static const std::array<char, 8> KV_SIDX_MAGIC = {'A','I','M','L','K','V','S','X'};
static const uint32_t KV_SIDX_VERSION  = 1;

struct AimlSidxHeader {     // 64 Byte, natuerlich ausgerichtet
    std::array<char, 8> magic;
    uint32_t version;
    uint32_t flags;         // unique / lower -- must match the declaration
    uint64_t wal_dev;
    uint64_t wal_ino;
    uint64_t wal_used;      // stamp of the main WAL, as in spec/31 §6.2.1
    uint64_t wal_fp;
    uint32_t val_count;
    uint32_t key_count;
    uint64_t reserved;
};
struct AimlSidxVal {        // 16 Byte
    uint32_t val_off;
    uint32_t val_len;      // Stelle im Stringblock
    uint32_t key_first;
    uint32_t key_cnt;    // Fenster im Schluesselfeld
};
struct AimlSidxKey {        // 8 Byte
    uint32_t key_off;
    uint32_t key_len;
};

struct AimlIndex {
    std::mutex mtx;
    bool unique = false;
    std::string mode;  // "" | "lower"
    std::unordered_map<std::string, AimlIndexBucket> map_1n;
    std::unordered_map<std::string, std::string>     map_unique;

    // Secondary index dump (spec/45 "Persistence").  As long as `loaded` is set,
    // the file mapping answers every field value that is NOT in `owned`;
    // for those in `owned` only the memory index applies.  Never both
    // at once -- otherwise a key would come twice or not at all.
    std::string path;                        // <name>__<feld>.kvsidx
    void*              dump       = nullptr;
    size_t             dump_size  = 0;
    const AimlSidxVal* dvals      = nullptr;
    const AimlSidxKey* dkeys      = nullptr;
    uint32_t           dval_count = 0;
    bool               loaded     = false;
    std::unordered_set<std::string> owned;   // im Speicher gefuehrte Feldwerte
};
}  // namespace

namespace {
struct IndexKey {
    void* parent_kv;
    std::string field_name;
    friend bool operator==(const IndexKey& a, const IndexKey& b) noexcept {
        return a.parent_kv == b.parent_kv && a.field_name == b.field_name;
    }
};
struct IndexKeyHash {
    size_t operator()(const IndexKey& k) const noexcept {
        return std::hash<void*>{}(k.parent_kv) ^
               (std::hash<std::string>{}(k.field_name) << 1);
    }
};
std::unordered_map<IndexKey, AimlIndex*, IndexKeyHash> g_index_registry;
std::mutex g_index_registry_mtx;

std::string idx_normalize(const std::string& v, const std::string& mode) {
    std::string ret_val{};
    if (mode != "lower") {
        ret_val = v;
    } else {
        std::string r = v;
        for (char& c : r) { c = static_cast<char>(aiml::ascii_tolower(static_cast<unsigned char>(c))); }
        ret_val = std::move(r);
    }
    return ret_val;
}
}  // namespace


// ── Nebenindex-Dump: Lesen, Kopieren, Schreiben (spec/45 "Persistence") ────

// <dir>/<name>__<field>.kvsidx, derived from the WAL path.
static std::string sidx_path(AimlKv* kv, const std::string& field) {
    std::string base = kv->wal_path;
    const std::string suf = ".kvwal";
    if (base.size() > suf.size() && base.compare(base.size() - suf.size(), suf.size(), suf) == 0) {
        base.erase(base.size() - suf.size());
    }
    return base + "__" + field + ".kvsidx";
}

namespace {
static inline uint32_t sidx_flags(bool unique, const std::string& mode) {
    static const uint32_t KV_SIDX_F_UNIQUE = 1U << 0;
    static const uint32_t KV_SIDX_F_LOWER  = 1U << 1;
    uint32_t f = 0;
    if (unique)         { f |= KV_SIDX_F_UNIQUE; }
    if (mode == "lower") { f |= KV_SIDX_F_LOWER; }
    return f;
}

static void sidx_detach(AimlIndex* idx) {
    if (idx->dump != nullptr) { static_cast<void>(munmap(idx->dump, idx->dump_size)); }
    idx->dump       = nullptr;
    idx->dump_size  = 0;
    idx->dvals      = nullptr;
    idx->dkeys      = nullptr;
    idx->dval_count = 0;
    idx->loaded     = false;
}

// Binary search in the mapped dump -- no build-up, no allocation.
static const AimlSidxVal* sidx_find(const AimlIndex* idx, const std::string& k) {
    const AimlSidxVal* ret_val{};
    bool ret_found = false;
    if (!idx->loaded || idx->dval_count == 0) {
        ret_val = nullptr;
    } else {
        const char* const base = static_cast<const char*>(idx->dump);
        uint32_t lo = 0;
        uint32_t hi = idx->dval_count;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            const AimlSidxVal& v = idx->dvals[mid];
            const int32_t c = kv_idx_cmp(&base[v.val_off], v.val_len, k.data(), k.size());
            if (c == 0) { ret_val = &v; ret_found = true; break; }
            if (c < 0) { lo = mid + 1; } else { hi = mid; }
        }
        if (!ret_found) {
            ret_val = nullptr;
        }
    }
    return ret_val;
}
}  // namespace

// Check and map the dump.  Takes kv->mtx, so it must NOT run under the
// registry lock (the checkpoint holds kv->mtx and then reaches into the
// registry -- the other order would be a deadlock).
static bool sidx_try_load(AimlKv* kv, AimlIndex* idx, const char* field) {
    sidx_detach(idx);
    if (kv == nullptr || field == nullptr || !kv->index_dump) { return false; }
    std::lock_guard<std::mutex> klk(kv->mtx);
    if (kv->wal_fd < 0 || kv->wal_mmap == nullptr) { return false; }
    idx->path = sidx_path(kv, field);

    const int32_t fd = open(idx->path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) { return false; }
    struct stat st{};
    if (fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < sizeof(AimlSidxHeader)) { static_cast<void>(close(fd)); return false; }
    void* m = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    static_cast<void>(close(fd));
    if (m == MAP_FAILED) { return false; }
    const size_t msize = static_cast<size_t>(st.st_size);
    const AimlSidxHeader* const h = static_cast<const AimlSidxHeader*>(m);
    auto verwerfen = [&](void) -> bool { static_cast<void>(munmap(m, msize)); return false; };

    if (aiml::rt::mem_compare(h->magic.data(), KV_SIDX_MAGIC.data(), 8) != 0) { return verwerfen(); }
    if (h->version != KV_SIDX_VERSION)           { return verwerfen(); }
    // `db_indexed: true` was turned into `unique` or "lower": the old
    // dump describes a different order and is unusable.
    if (h->flags != sidx_flags(idx->unique, idx->mode)) { return verwerfen(); }
    if (h->wal_used < sizeof(AimlKvWalHeader))   { return verwerfen(); }
    if (h->wal_used != kv->wal_used)             { return verwerfen(); }
    if (h->wal_used > kv->wal_mmap_size)         { return verwerfen(); }

    struct stat ws{};
    if (fstat(kv->wal_fd, &ws) != 0)             { return verwerfen(); }
    if (static_cast<uint64_t>(ws.st_dev) != h->wal_dev)       { return verwerfen(); }
    if (static_cast<uint64_t>(ws.st_ino) != h->wal_ino)       { return verwerfen(); }

    const uint64_t fp = kv_idx_fingerprint(static_cast<const uint8_t*>(kv->wal_mmap),
                                           sizeof(AimlKvWalHeader), static_cast<size_t>(h->wal_used));
    if (fp != h->wal_fp)                         { return verwerfen(); }

    // Check the layout BEFORE pointers are set.
    const size_t vals_at = sizeof(AimlSidxHeader);
    if (msize < vals_at) { return verwerfen(); }
    if (static_cast<size_t>(h->val_count) > (msize - vals_at) / sizeof(AimlSidxVal)) { return verwerfen(); }
    const size_t keys_at = vals_at + static_cast<size_t>(h->val_count) * sizeof(AimlSidxVal);
    if (keys_at > msize) { return verwerfen(); }
    if (static_cast<size_t>(h->key_count) > (msize - keys_at) / sizeof(AimlSidxKey)) { return verwerfen(); }
    const size_t str_at = keys_at + static_cast<size_t>(h->key_count) * sizeof(AimlSidxKey);
    if (str_at > msize) { return verwerfen(); }

    const AimlSidxVal* const vals = reinterpret_cast<const AimlSidxVal*>((&static_cast<const char*>(m)[vals_at]));
    const AimlSidxKey* const keys = reinterpret_cast<const AimlSidxKey*>((&static_cast<const char*>(m)[keys_at]));
    // Every string must lie in the string block, with its terminating 0;
    // every key window in the key array.  Too large a count would read
    // beyond the end of the file.
    for (uint32_t i = 0; i < h->val_count; i++) {
        const AimlSidxVal& v = vals[i];
        if (static_cast<size_t>(v.val_off) < str_at || static_cast<size_t>(v.val_off) >= msize)            { return verwerfen(); }
        if (static_cast<size_t>(v.val_len) > msize - v.val_off - 1)                           { return verwerfen(); }
        if ((static_cast<const char*>(m))[static_cast<size_t>(v.val_off) + v.val_len] != '\0')             { return verwerfen(); }
        if (static_cast<size_t>(v.key_first) > h->key_count)                                  { return verwerfen(); }
        if (static_cast<size_t>(v.key_cnt) > static_cast<size_t>(h->key_count) - v.key_first)              { return verwerfen(); }
        if (idx->unique && v.key_cnt > 1)                                        { return verwerfen(); }
    }
    for (uint32_t i = 0; i < h->key_count; i++) {
        const AimlSidxKey& ke = keys[i];
        if (static_cast<size_t>(ke.key_off) < str_at || static_cast<size_t>(ke.key_off) >= msize)          { return verwerfen(); }
        if (static_cast<size_t>(ke.key_len) > msize - ke.key_off - 1)                         { return verwerfen(); }
        // finding_by returns this pointer as a C string -- without the 0
        // the caller reads beyond the end (spec/45 "File").
        if ((static_cast<const char*>(m))[static_cast<size_t>(ke.key_off) + ke.key_len] != '\0')           { return verwerfen(); }
    }

    idx->dump       = m;
    idx->dump_size  = msize;
    idx->dvals      = vals;
    idx->dkeys      = keys;
    idx->dval_count = h->val_count;
    idx->loaded     = true;
    return true;
}

// Copy per field value: before EVERY change to a field value, fetch its window from the
// dump into the memory index and mark it as kept there.
// The caller holds idx->mtx.
namespace {
static void sidx_materialize(AimlIndex* idx, const std::string& k) {
    if (!idx->loaded) { return; }
    if (!idx->owned.insert(k).second) { return; }      // already kept in memory
    const AimlSidxVal* const v = sidx_find(idx, k);
    if (v == nullptr) { return; }                                 // im Dump unbekannt
    const char* const base = static_cast<const char*>(idx->dump);
    if (idx->unique) {
        if (v->key_cnt > 0) {
            const AimlSidxKey& ke = idx->dkeys[v->key_first];
            idx->map_unique[k].assign(&base[ke.key_off], ke.key_len);
        }
        return;
    }
    AimlIndexBucket& b = idx->map_1n[k];
    for (uint32_t i = 0; i < v->key_cnt; i++) {
        const AimlSidxKey& ke = idx->dkeys[v->key_first + i];
        b.add(&base[ke.key_off]);                   // im Dump 0-terminiert
    }
}

// All live pairs (field value, kv key): the memory index, plus whatever in the
// dump is still responsible.  The same pattern as kv_for_each_live -- and
// the same error if one forgets it: one half silently drops out (0 instead of
// 682593 facts, measured 2026-11-06).  The caller holds idx->mtx.
template <typename F>
static void sidx_for_each(AimlIndex* idx, F&& fn) {
    if (idx->unique) {
        for (auto& kvp : idx->map_unique) { fn(kvp.first, kvp.second.data(), static_cast<uint32_t>(kvp.second.size())); }
    } else {
        for (auto& kvp : idx->map_1n) {
            for (const std::string* sl : kvp.second.slots) {
                if (sl != nullptr) { fn(kvp.first, sl->data(), static_cast<uint32_t>(sl->size())); }
            }
        }
    }
    if (idx->loaded) {
        const char* base = static_cast<const char*>(idx->dump);
        for (uint32_t i = 0; i < idx->dval_count; i++) {
            const AimlSidxVal& v = idx->dvals[i];
            const std::string val(&base[v.val_off], v.val_len);
            if (idx->owned.find(val) != idx->owned.end()) { continue; }   // Speicher gewinnt
            for (uint32_t j = 0; j < v.key_cnt; j++) {
                const AimlSidxKey& ke = idx->dkeys[v.key_first + j];
                fn(val, &base[ke.key_off], ke.key_len);
            }
        }
    }
}
}  // namespace

// Write one secondary index file.  Only at checkpoint; the caller holds
// kv->mtx.  If it fails, that is not an error: without a dump the next
// open is slow, not wrong.
static void sidx_write_one(AimlKv* kv, AimlIndex* idx, const std::string& field) {
    if (kv->wal_fd < 0 || kv->wal_mmap == nullptr) { return; }
    std::lock_guard<std::mutex> lk(idx->mtx);

    // Flat layout: one field-value array, plus all keys one after the other.
    // Pointers instead of copies -- the maps and the mapping are under the lock.
    struct Tmp { const char* val; uint32_t val_len; uint32_t first; uint32_t cnt; };
    std::vector<Tmp> vals;
    std::vector<std::pair<const char*, uint32_t>> keys;
    {
        std::vector<std::vector<std::pair<const char*, uint32_t>>> sammel;
        std::unordered_map<std::string, size_t> nach_wert;
        sidx_for_each(idx, [&](const std::string& val, const char* key, uint32_t klen) {
            auto it = nach_wert.find(val);
            size_t at{};
            if (it == nach_wert.end()) {
                at = vals.size();
                nach_wert.emplace(val, at);
                vals.push_back(Tmp{val.data(), static_cast<uint32_t>(val.size()), 0, 0});
                sammel.emplace_back();
            } else {
                at = it->second;
            }
            sammel[at].emplace_back(key, klen);
        });
        // The field-value pointers must be those of the map keys, not those
        // of the temporary `val` copy from sidx_for_each: there the string only lives
        // until the end of the lambda.  Hence take the names from nach_wert.
        for (auto& nw : nach_wert) {
            vals[nw.second].val     = nw.first.data();
            vals[nw.second].val_len = static_cast<uint32_t>(nw.first.size());
        }
        size_t total = 0;
        for (auto& sv : sammel) { total += sv.size(); }
        keys.reserve(total);
        for (size_t i = 0; i < vals.size(); i++) {
            vals[i].first = static_cast<uint32_t>(keys.size());
            vals[i].cnt   = static_cast<uint32_t>(sammel[i].size());
            for (auto& ks : sammel[i]) { keys.push_back(ks); }
        }
        // nach_wert holds the field-value strings until the file is written:
        // vals[].val points into it.  That is why this block only ends after
        // writing -- see below.
        if (vals.size() > 0xFFFFFFFFULL || keys.size() > 0xFFFFFFFFULL) { return; }

        std::sort(vals.begin(), vals.end(), [](const Tmp& a, const Tmp& b) {
            return kv_idx_cmp(a.val, a.val_len, b.val, b.val_len) < 0;
        });

        // Compute the offsets in advance, so that nothing has to be buffered.
        const size_t vals_at = sizeof(AimlSidxHeader);
        const size_t keys_at = vals_at + vals.size() * sizeof(AimlSidxVal);
        const size_t str_at  = keys_at + keys.size() * sizeof(AimlSidxKey);
        size_t str_bytes = 0;
        for (auto& v : vals)  { str_bytes += static_cast<size_t>(v.val_len) + 1; }
        for (auto& k : keys)  { str_bytes += static_cast<size_t>(k.second) + 1; }
        if (str_at + str_bytes > 0xFFFFFFFFULL) { return; }   // 32-Bit-Offsets

        const std::string pfad = sidx_path(kv, field);
        const std::string tmp  = pfad + ".tmp";
        static_cast<void>(unlink(tmp.c_str()));
        int32_t fd = open(tmp.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_TRUNC, (S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH));
        if (fd < 0) { return; }
        struct stat ws{};
        if (fstat(kv->wal_fd, &ws) != 0) { static_cast<void>(close(fd)); static_cast<void>(unlink(tmp.c_str())); return; }

        std::string buf;
        buf.reserve(1U << 20);
        bool ok = true;
        auto spuel = [&](bool erzwingen) {
            if (!ok) { return; }
            if (!erzwingen && buf.size() < (1U << 20)) { return; }
            if (!buf.empty()) {
                if (write(fd, buf.data(), buf.size()) != static_cast<ssize_t>(buf.size())) { ok = false; }
            }
            buf.clear();
        };
        auto roh = [&](const void* p, size_t n) { buf.append(static_cast<const char*>(p), n); spuel(false); };

        AimlSidxHeader h{};
        aiml::rt::mem_copy(h.magic.data(), KV_SIDX_MAGIC.data(), 8);
        h.version   = KV_SIDX_VERSION;
        h.flags     = sidx_flags(idx->unique, idx->mode);
        h.wal_dev   = static_cast<uint64_t>(ws.st_dev);
        h.wal_ino   = static_cast<uint64_t>(ws.st_ino);
        h.wal_used  = kv->wal_used;
        h.wal_fp    = kv_idx_fingerprint(static_cast<const uint8_t*>(kv->wal_mmap),
                                         sizeof(AimlKvWalHeader), static_cast<size_t>(kv->wal_used));
        h.val_count = static_cast<uint32_t>(vals.size());
        h.key_count = static_cast<uint32_t>(keys.size());
        roh(&h, sizeof(h));

        // Feldwert-Eintraege: Stringstellen laufen in Emissionsreihenfolge mit.
        uint32_t voff = static_cast<uint32_t>(str_at);
        uint32_t run  = 0;
        for (auto& v : vals) {
            AimlSidxVal e{};
            e.val_off   = voff;
            e.val_len   = v.val_len;
            e.key_first = run;
            e.key_cnt   = v.cnt;
            roh(&e, sizeof(e));
            voff += v.val_len + 1;
            run  += v.cnt;
        }
        // Key entries, in the order of the sorted field values.
        uint32_t koff = voff;
        for (auto& v : vals) {
            for (uint32_t i = 0; i < v.cnt; i++) {
                AimlSidxKey ke{};
                ke.key_off = koff;
                ke.key_len = keys[v.first + i].second;
                roh(&ke, sizeof(ke));
                koff += ke.key_len + 1;
            }
        }
        // String block: first the field values, then the keys, each with 0.
        for (auto& v : vals) { roh(v.val, v.val_len); buf.push_back('\0'); spuel(false); }
        for (auto& v : vals) {
            for (uint32_t i = 0; i < v.cnt; i++) {
                auto& ks = keys[v.first + i];
                roh(ks.first, ks.second);
                buf.push_back('\0');
                spuel(false);
            }
        }
        spuel(true);
        if (ok) { ok = fsync(fd) == 0; }
        if (!ok) { static_cast<void>(close(fd)); static_cast<void>(unlink(tmp.c_str())); return; }
        static_cast<void>(close(fd));
        // Link in atomically: a half-written dump must never stand under the
        // name.
        if (aiml::rt::file_rename(tmp.c_str(), pfad.c_str()) != 0) { static_cast<void>(unlink(tmp.c_str())); }
    }
}

// All secondary indexes of this store.  Lock order:
// kv->mtx (caller) -> g_index_registry_mtx -> idx->mtx.
namespace {
static void kv_sidx_for_all(AimlKv* kv, const std::function<void(AimlIndex*, const std::string&)>& fn) {
    std::lock_guard<std::mutex> lk(g_index_registry_mtx);
    for (auto& e : g_index_registry) {
        if (e.first.parent_kv == static_cast<void*>(kv)) { fn(e.second, e.first.field_name); }
    }
}

static void kv_sidx_write_all(AimlKv* kv) {
    if (kv != nullptr && kv->index_dump) {
        kv_sidx_for_all(kv, [&](AimlIndex* idx, const std::string& field) {
            sidx_write_one(kv, idx, field);
        });
    }
}

// clear empties the store -- so the secondary indexes must be empty AND their
// files gone.  A dump left lying around would repopulate the emptied store on the
// next open; the stamp would catch it anyway,
// but relying on a check where deletion is unambiguous would be
// careless.
static void kv_sidx_unlink_all(AimlKv* kv) {
    if (kv != nullptr) {
        kv_sidx_for_all(kv, [&](AimlIndex* idx, const std::string& field) {
            std::lock_guard<std::mutex> lk(idx->mtx);
            sidx_detach(idx);
            idx->owned.clear();
            idx->map_1n.clear();
            idx->map_unique.clear();
            const std::string pfad = idx->path.empty() ? sidx_path(kv, field) : idx->path;
            static_cast<void>(unlink(pfad.c_str()));
        });
    }
}
}  // namespace

extern "C" void* aiml_db_index_open_for_kv(void* parent_kv, const char* field_name,
                                            int32_t unique, const char* mode) {
    if (parent_kv == nullptr || field_name == nullptr) { return nullptr; }
    {
        std::lock_guard<std::mutex> lk(g_index_registry_mtx);
        auto it = g_index_registry.find({parent_kv, field_name});
        if (it != g_index_registry.end()) { return it->second; }
    }
    auto* const idx = new AimlIndex();
    idx->unique = (unique != 0);
    idx->mode   = mode != nullptr ? mode : "";
    // Load the dump BEFORE the registry lock is taken: loading needs
    // kv->mtx, and the checkpoint holds kv->mtx and then reaches into the
    // registry -- the other order would be a deadlock (spec/45).
    static_cast<void>(sidx_try_load(static_cast<AimlKv*>(parent_kv), idx, field_name));   // no dump: the index fills from the data

    std::lock_guard<std::mutex> lk(g_index_registry_mtx);
    auto ins = g_index_registry.emplace(IndexKey{parent_kv, field_name}, idx);
    if (!ins.second) {                      // lost the race: take the other one
        sidx_detach(idx);
        delete idx;
        return ins.first->second;
    }
    return idx;
}

extern "C" void* aiml_db_index_lookup(void* parent_kv, const char* field_name) {
    if (parent_kv == nullptr || field_name == nullptr) { return nullptr; }
    std::lock_guard<std::mutex> lk(g_index_registry_mtx);
    auto it = g_index_registry.find({parent_kv, field_name});
    return it == g_index_registry.end() ? nullptr : static_cast<void*>(it->second);
}

extern "C" void aiml_db_index_add(void* idx_ptr, const char* field_val, const char* kv_key) {
    if (idx_ptr == nullptr || field_val == nullptr || kv_key == nullptr) { return; }
    auto* const idx = static_cast<AimlIndex*>(idx_ptr);
    std::lock_guard<std::mutex> lk(idx->mtx);
    std::string k = idx_normalize(field_val, idx->mode);
    sidx_materialize(idx, k);               // spec/45: Kopie je Feldwert
    if (idx->unique) {
        idx->map_unique[k] = kv_key;
    } else {
        idx->map_1n[k].add(kv_key);
    }
}

extern "C" void aiml_db_index_remove(void* idx_ptr, const char* field_val, const char* kv_key) {
    if (idx_ptr == nullptr || field_val == nullptr || kv_key == nullptr) { return; }
    auto* const idx = static_cast<AimlIndex*>(idx_ptr);
    std::lock_guard<std::mutex> lk(idx->mtx);
    std::string k = idx_normalize(field_val, idx->mode);
    sidx_materialize(idx, k);               // spec/45: Kopie je Feldwert
    if (idx->unique) {
        auto it = idx->map_unique.find(k);
        if (it != idx->map_unique.end() && it->second == kv_key) {
            idx->map_unique.erase(it);
        }
    } else {
        auto it = idx->map_1n.find(k);
        if (it == idx->map_1n.end()) { return; }
        if (it->second.remove(kv_key)) { idx->map_1n.erase(it); }
    }
}

extern "C" void aiml_db_index_findings(void* idx_ptr, const char* field_val, void* out_list_v) {
    auto* const out = static_cast<AimlListRaw*>(out_list_v);
    if (out == nullptr) { return; }
    out->size = 0;
    if (idx_ptr == nullptr || field_val == nullptr) { return; }
    auto* const idx = static_cast<AimlIndex*>(idx_ptr);
    std::lock_guard<std::mutex> lk(idx->mtx);
    std::string k = idx_normalize(field_val, idx->mode);

    // Pointers to the hits, no copy of the keys — the list is built
    // entry by entry with aiml_str_dup right afterwards anyway.  Graves (spec/45)
    // are skipped, the order stays the insertion order.
    // Pointers to 0-terminated keys -- from the memory index or from
    // the file mapping.  Which route applies is decided by `owned`: a field value
    // is kept either in memory or in the dump, never in both (spec/45).
    std::vector<const char*> hits;
    const bool im_dump = idx->loaded && idx->owned.find(k) == idx->owned.end();
    if (im_dump) {
        const AimlSidxVal* const v = sidx_find(idx, k);
        if (v != nullptr) {
            hits.reserve(v->key_cnt);
            for (uint32_t i = 0; i < v->key_cnt; i++) {
                hits.push_back(&static_cast<const char*>(idx->dump)[idx->dkeys[v->key_first + i].key_off]);
            }
        }
    } else if (idx->unique) {
        auto it = idx->map_unique.find(k);
        if (it != idx->map_unique.end()) { hits.push_back(it->second.c_str()); }
    } else {
        auto it = idx->map_1n.find(k);
        if (it != idx->map_1n.end()) {
            hits.reserve(it->second.pos.size());
            for (const std::string* sl : it->second.slots) { if (sl != nullptr) { hits.push_back(sl->c_str()); } }
        }
    }
    const int32_t n = static_cast<int32_t>(hits.size());
    if (n == 0) { return; }
    if (out->data == nullptr || out->capacity < n) {
        aiml::rt::mem_release(out->data);
        out->data     = static_cast<void**>(aiml::rt::mem_alloc(static_cast<size_t>(n) * sizeof(void*)));
        out->capacity = n;
    }
    for (int32_t i = 0; i < n; i++) {
        // aiml_str_dup (not libc strdup) so the returned char* is an aiml-managed string with an rc
        // header — the findings list<string> is a memV3 handle whose teardown decrefs each element
        // (libc strdup → no header → invalid read in aiml_str_decref). Survives index mutations.
        out->data[i] = aiml_str_dup(hits[static_cast<size_t>(i)]);
    }
    out->size = n;
}

// Field-type tags used by aiml_db_index_backfill.
// 0=string (char*), 1=i32, 2=i64, 3=list<string>.
namespace {
enum AimlIndexFieldTag : int32_t {
    AIML_IDX_FT_STRING         = 0,
    AIML_IDX_FT_I32            = 1,
    AIML_IDX_FT_I64            = 2,
    AIML_IDX_FT_LIST_STR       = 3,   // OFF: field IS the inline {size,cap,data} list struct
    AIML_IDX_FT_LIST_STR_HANDLE = 4,  // memV3 (spec/61 §5): field is a POINTER to a list HANDLE
};
}  // namespace

// Walks the main Kv (`kv`), extracting `field_name` from each decoded record
// at byte offset `field_offset` and populating the index.  Used at open time
// when the index is empty but the Kv already has entries (cross-process reopen,
// or first-time enabling of `db_indexed:` on an existing model).
extern "C" void aiml_db_index_backfill(void* kv_ptr, void* idx_ptr,
                                        int32_t field_offset, int32_t field_tag) {
    SerGuardOn _sg_;
    if (kv_ptr == nullptr || idx_ptr == nullptr) { return; }
    AimlKv* kv = static_cast<AimlKv*>(kv_ptr);
    auto* idx  = static_cast<AimlIndex*>(idx_ptr);

    // The dump IS the result of the fill, stamped onto the same
    // WAL bytes (spec/45 "Persistence") -- then there is nothing to do here.
    {
        std::lock_guard<std::mutex> lk(idx->mtx);
        if (idx->loaded) { return; }
    }

    auto extract_and_add = [&](const std::string& key, const uint8_t* row) {
        const uint8_t* field = &row[field_offset];
        switch (field_tag) {
            case AIML_IDX_FT_STRING: {
                const char* p = *reinterpret_cast<const char* const*>(field);
                if (p == nullptr) { return; }
                aiml_db_index_add(idx, p, key.c_str());
                break;
            }
            case AIML_IDX_FT_I32: {
                int32_t v = *reinterpret_cast<const int32_t*>(field);
                std::array<char, 16> buf{};
                aiml::rt::text_write(buf.data(), buf.size(), "%d", v);
                aiml_db_index_add(idx, buf.data(), key.c_str());
                break;
            }
            case AIML_IDX_FT_I64: {
                int64_t v = aiml::load_unaligned<int64_t>(field);
                std::array<char, 32> buf{};
                aiml::rt::text_write(buf.data(), buf.size(), "%lld", static_cast<long long>(v));
                aiml_db_index_add(idx, buf.data(), key.c_str());
                break;
            }
            case AIML_IDX_FT_LIST_STR: {
                // OFF: `field` IS the inline list struct { i32 size, i32 capacity, char** data }.
                int32_t size = *reinterpret_cast<const int32_t*>(field);
                char* const* data = aiml::load_unaligned<char* const*>(&field[8]);
                if (data == nullptr || size <= 0) { return; }
                for (int32_t i = 0; i < size; i++) {
                    if (data[i] != nullptr) { aiml_db_index_add(idx, data[i], key.c_str()); }
                }
                break;
            }
            case AIML_IDX_FT_LIST_STR_HANDLE: {
                // spec/61 §5 (memV3): `field` holds a POINTER to a refcounted list HANDLE
                // [i32 rc][i32 pad][{ i32 size, i32 cap, char** data }]. Deref the handle first; its
                // {size,cap,data} part starts at the handle pointer (8 bytes past the block start, which
                // is exactly what the slot stores). Reading `field` inline would treat the handle
                // pointer's bytes as size/data → garbage (a string's bytes as a pointer → SIGSEGV).
                const uint8_t* handle = *reinterpret_cast<const uint8_t* const*>(field);
                if (handle == nullptr) { return; }
                int32_t size = *reinterpret_cast<const int32_t*>(handle);
                char* const* data = aiml::load_unaligned<char* const*>(&handle[8]);
                if (data == nullptr || size <= 0) { return; }
                for (int32_t i = 0; i < size; i++) {
                    if (data[i] != nullptr) { aiml_db_index_add(idx, data[i], key.c_str()); }
                }
                break;
            }
        }
    };

    std::lock_guard<std::mutex> lock(kv->mtx);
    if (kv->persistent) {
        kv_for_each_live(kv, [&](const std::string& key, const AimlKvValueLoc& loc) {
            const uint8_t* val_ptr = &static_cast<const uint8_t*>(kv->wal_mmap)[loc.offset];
            if (kv->ser_nodes != nullptr) {
                // spec/31 §6.7.3 rule 2: only reading fills the decoded_cache.  An already
                // decoded entry is SHARED (and not touched), a row decoded here
                // belongs in a buffer of its own and is freed again right away.
                // Previously EVERY row ended up in the cache: when opening a
                // store with N rows, N decoded rows got stuck (the 1024 bound
                // then is none), and the LRU list knows about none of them — afterwards
                // kv_decoded_lru_trim clears the list and frees the slot that the next
                // read returns (cai 2026-11-04).
                // extract_and_add copies the field value and key into the index and keeps
                // no pointers to the row — freeing directly afterwards is safe.
                auto dc = kv->decoded_cache.find(key);
                if (dc != kv->decoded_cache.end()) {
                    extract_and_add(key, dc->second.data());
                    return;   // next entry (lambda, no continue)
                }
                std::vector<uint8_t> decoded(static_cast<size_t>(kv->val_size), 0);
                if (kv_decode(kv, reinterpret_cast<const char*>(val_ptr), decoded.data()) != 0) {
                    // Corrupt record: free partial heap and SKIP indexing it — do
                    // not feed garbage field pointers to extract_and_add (P0.3).
                    // Partial index (bad rows omitted) rather than a hard abort.
                    aiml_ser_free_decoded(decoded.data(), kv->ser_nodes, kv->ser_n);
                    return;
                }
                extract_and_add(key, decoded.data());
                aiml_ser_free_decoded(decoded.data(), kv->ser_nodes, kv->ser_n);
            } else {
                extract_and_add(key, val_ptr);
            }
        });
    } else {
        for (auto& [key, bytes] : kv->map) {
            extract_and_add(key, bytes.data());
        }
    }
}

extern "C" const char* aiml_db_index_finding(void* idx_ptr, const char* field_val) {
    static const char* empty = "";
    if (idx_ptr == nullptr || field_val == nullptr) { return empty; }
    auto* const idx = static_cast<AimlIndex*>(idx_ptr);
    std::lock_guard<std::mutex> lk(idx->mtx);
    std::string k = idx_normalize(field_val, idx->mode);
    // The return value is a C string.  In the dump the keys therefore carry
    // a terminating 0 (spec/45 "File"), and sidx_try_load checks it --
    // otherwise the caller would read beyond the end of the mapping.
    if (idx->loaded && idx->owned.find(k) == idx->owned.end()) {
        const AimlSidxVal* const v = sidx_find(idx, k);
        if (v != nullptr && v->key_cnt > 0) {
            return &static_cast<const char*>(idx->dump)[idx->dkeys[v->key_first].key_off];
        }
        return empty;
    }
    if (idx->unique) {
        auto it = idx->map_unique.find(k);
        if (it != idx->map_unique.end()) { return it->second.c_str(); }
    } else {
        auto it = idx->map_1n.find(k);
        if (it != idx->map_1n.end()) {
            for (const std::string* sl : it->second.slots) { if (sl != nullptr) { return sl->c_str(); } }
        }
    }
    return empty;
}

// ─────────────────────────────────────────────────────────────────────────────
// Insight into the OPEN stores (cosmos doc/spec/99 §99.2)
//
// Only open, persistent stores are shown — a store that nobody has
// opened is not operational state but a file (F99-6).  And only
// METRICS, never contents: a UI that shows KV values will sooner
// or later show a secret (F99-7).
// ─────────────────────────────────────────────────────────────────────────────

extern "C" int32_t aiml_db_kv_open_count(void) {
    std::lock_guard<std::mutex> lock(g_db_mutex);
    return static_cast<int32_t>(persistent_kvs().size());
}

namespace {
static AimlKv* kv_at_index(int32_t idx) {
    AimlKv* ret_val = nullptr;
    if (!(idx < 0) && !(idx >= static_cast<int32_t>(persistent_kvs().size()))) {
        ret_val = persistent_kvs()[static_cast<size_t>(idx)];
    }
    return ret_val;
}
}  // namespace

extern "C" char* aiml_db_kv_open_name(int32_t idx) {
    std::lock_guard<std::mutex> lock(g_db_mutex);
    AimlKv* const kv = kv_at_index(idx);
    const std::string nm = kv != nullptr ? kv->store_name : std::string();
    char* const out = aiml_str_alloc(nm.size());
    if (!nm.empty()) { aiml::rt::mem_copy(out, nm.data(), nm.size()); }
    return out;
}

extern "C" char* aiml_db_kv_open_path(int32_t idx) {
    std::lock_guard<std::mutex> lock(g_db_mutex);
    AimlKv* const kv = kv_at_index(idx);
    const std::string pth = kv != nullptr ? kv->wal_path : std::string();
    char* const out = aiml_str_alloc(pth.size());
    if (!pth.empty()) { aiml::rt::mem_copy(out, pth.data(), pth.size()); }
    return out;
}

extern "C" int64_t aiml_db_kv_open_wal_used(int32_t idx) {
    std::lock_guard<std::mutex> lock(g_db_mutex);
    AimlKv* const kv = kv_at_index(idx);
    return kv != nullptr ? static_cast<int64_t>(kv->wal_used) : 0;
}

extern "C" int64_t aiml_db_kv_open_entries(int32_t idx) {
    std::lock_guard<std::mutex> lock(g_db_mutex);
    AimlKv* const kv = kv_at_index(idx);
    if (kv == nullptr) { return 0; }
    return static_cast<int64_t>((kv->persistent ? kv_live_count(kv) : static_cast<int32_t>(kv->map.size())));
}

extern "C" int64_t aiml_db_kv_open_writes(int32_t idx) {
    std::lock_guard<std::mutex> lock(g_db_mutex);
    AimlKv* const kv = kv_at_index(idx);
    return kv != nullptr ? static_cast<int64_t>(kv->writes) : 0;
}

