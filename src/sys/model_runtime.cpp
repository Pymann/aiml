#include <array>
#include "model_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ser_runtime.h"        // aiml_ser_free_decoded + AimlTypeNode
#include "mem_diff_runtime.h"   // AIML_MEM_DIFF leaf-allocation tracking (no-op when disabled)
#include "log_runtime.h"        // AIML_MODEL_TRACE diagnostic ring + loud UAF reports
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

// ── Reference-counted MODEL heap objects (AIML v2) ───────────────────────────
// Mirrors the refcounted-string scheme in string_runtime.cpp. 8-byte header:
//   { uint32_t magic = 'MODL', uint32_t refcount }
// The returned pointer skips the header; incref/decref read the header at
// `obj - 8` and magic-guard so a non-MODL pointer (stack model, borrowed view)
// is left untouched. See doc/aiml_v2_memory_model.md §3.

struct AimlModelHeader {
    uint32_t magic;
    uint32_t refcount;
};

// The header is 8 bytes; the struct that follows needs at most 8-byte alignment
// (pointers / i64 / double). malloc already returns max-aligned memory, and 8 is
// a multiple of the header size, so obj = base + 8 stays 8-aligned. (Mirrors the
// string header, which returns base + 8 for char data.)
static_assert(sizeof(AimlModelHeader) == 8, "MODL header must stay 8 bytes (8-byte struct alignment)");

// A freed shell's header magic is overwritten with this instead of 0, so a later
// incref/decref/read on a dangling model pointer is recognisably a use-after-free
// ("FREE" in little-endian memory) rather than an ambiguous zero. See the loud
// reports below and doc/aiml_v2_impl_plan.md (heisenbug hunt).
namespace {
static const uint32_t AIML_MODEL_FREED_MAGIC = 0x45455246U;  // 'F''R''E''E'
}  // namespace

// ── Trace bookkeeping (AIML_MODEL_TRACE only) ────────────────────────────────
// A side table of live shell sizes, populated at alloc and consulted at free so
// quarantine (level >= 2) can poison the exact struct extent without widening the
// 8-byte header. Guarded by its own mutex; touched only when tracing is on.
namespace {
std::mutex                              g_model_sizes_mutex;
std::unordered_map<const void*, size_t> g_model_sizes;

void note_alloc_size(const void* obj, size_t structSize) {
    std::lock_guard<std::mutex> lock(g_model_sizes_mutex);
    g_model_sizes[obj] = structSize;
}
// Returns the recorded size and forgets it; 0 if unknown.
size_t take_alloc_size(const void* obj) {
    std::lock_guard<std::mutex> lock(g_model_sizes_mutex);
    auto it = g_model_sizes.find(obj);
    size_t ret_val = 0;
    if (it != g_model_sizes.end()) {
        const size_t s = it->second;
        g_model_sizes.erase(it);
        ret_val = s;
    }
    return ret_val;
}

// Report a use-after-free on a poisoned (already-freed) shell: dump the object's
// recent lifetime history so the premature decref that freed it is visible.
void report_uaf(const char* op, void* obj, const AimlModelHeader* hdr) {
    std::array<char, 96> buf{};
    aiml::rt::text_write(buf.data(), sizeof(buf), "v2 model use-after-free: %s on freed shell (magic=FREE, rc=%u)",
             op, hdr->refcount);
    aiml_log_error(buf.data(), "model_runtime");
    aiml_trace_record("UAF", obj, hdr->magic, hdr->refcount, op);
    aiml_trace_dump(obj, buf.data());
}
} // namespace

extern "C" void* aiml_model_alloc(size_t structSize) {
    void* const mem = aiml::rt::mem_alloc(sizeof(AimlModelHeader) + structSize);
    if (mem == nullptr) { return nullptr; }
    AimlModelHeader* const hdr = static_cast<AimlModelHeader*>(mem);
    hdr->magic    = AIML_MODEL_MAGIC;
    hdr->refcount = 1;
    void* const obj = &static_cast<char*>(mem)[sizeof(AimlModelHeader)];
    aiml::rt::mem_fill(obj, 0, structSize);   // aiml_ser_* precondition: heap pointer fields NULL
    aiml_memdiff_record(obj, sizeof(AimlModelHeader) + structSize);
    if (aiml_trace_level() != 0) {
        note_alloc_size(obj, structSize);
        aiml_trace_record("ALLOC", obj, static_cast<unsigned long>(structSize), 1, "size");
    }
    return obj;
}

extern "C" void* aiml_model_adopt(void* oldObj, size_t structSize) {
    // spec/61 §6.2: ptr<T> [fields] → shared<T> [rc=1|fields]. New refcounted shell, move the
    // fields in verbatim (handles bit-copied, no incref), free the old ptr block as raw memory.
    if (oldObj == nullptr) { return nullptr; }
    void* const obj = aiml_model_alloc(structSize);        // [rc=1|fields], fields zeroed
    if (obj == nullptr) { return nullptr; }
    aiml::rt::mem_copy(obj, oldObj, structSize);                 // move fields (string/container handles verbatim)
    // The old block is a unique ptr<T> box: plain-allocated (calloc in visitNewExpr), no MODL
    // header, no member release (members moved). Free it raw at its own base.
    aiml_memdiff_forget(oldObj);
    if (aiml_trace_level() != 0) { static_cast<void>(take_alloc_size(oldObj)); }
    aiml::rt::mem_release(oldObj);
    return obj;
}

extern "C" void aiml_model_incref(void* obj) {
    if (obj == nullptr || reinterpret_cast<uintptr_t>(obj) < sizeof(AimlModelHeader)) { return; }
    AimlModelHeader* const hdr = reinterpret_cast<AimlModelHeader*>((&static_cast<char*>(obj)[-static_cast<std::ptrdiff_t>(sizeof(AimlModelHeader))]));
    if (hdr->magic == AIML_MODEL_MAGIC) {
        hdr->refcount++;
        aiml_trace_record("incref", obj, AIML_MODEL_MAGIC, hdr->refcount, nullptr);
        return;
    }
    if (hdr->magic == AIML_MODEL_FREED_MAGIC) { report_uaf("incref", obj, hdr); return; }
    // stack model / borrowed view — not counted
    aiml_trace_record("incref?", obj, hdr->magic, 0, "non-MODL");
}

// Shared tail for the two decref entry points: validates the header, reports a
// use-after-free on a poisoned shell, and returns 1 iff the caller should free
// (refcount reached 0, header now poisoned). Returns 0 for still-referenced,
// non-MODL, or already-freed pointers.
namespace {
static int32_t model_dec_common(void* obj, const char* op) {
    if (obj == nullptr || reinterpret_cast<uintptr_t>(obj) < sizeof(AimlModelHeader)) { return 0; }
    AimlModelHeader* const hdr = reinterpret_cast<AimlModelHeader*>((&static_cast<char*>(obj)[-static_cast<std::ptrdiff_t>(sizeof(AimlModelHeader))]));
    if (hdr->magic == AIML_MODEL_FREED_MAGIC) { report_uaf(op, obj, hdr); return 0; }
    if (hdr->magic != AIML_MODEL_MAGIC) {       // stack model / borrowed view — not freed here
        aiml_trace_record("decref?", obj, hdr->magic, 0, "non-MODL");
        return 0;
    }
    if (hdr->refcount <= 1) {
        hdr->magic = AIML_MODEL_FREED_MAGIC;    // poison to catch use-after-free
        aiml_trace_record("FREE", obj, AIML_MODEL_FREED_MAGIC, 0, op);
        return 1;
    }
    hdr->refcount--;
    aiml_trace_record("decref", obj, AIML_MODEL_MAGIC, hdr->refcount, op);
    return 0;
}

// Poison the freed shell's struct bytes (quarantine, level >= 2) so a later
// dangling auto-deref read hits 0xDD… (crash at 0xdddddddddddddddd, unmistakable)
// instead of silently reused memory. Returns true if the shell was quarantined
// (kept, not returned to the allocator).
static bool quarantine_shell(void* obj) {
    bool ret_val = false;
    if (!(aiml_trace_level() < 2)) {
        const size_t sz = take_alloc_size(obj);
        if (sz != 0) { aiml::rt::mem_fill(obj, 0xDD, sz); }
        ret_val = true;   // keep the allocation; header stays FREE-poisoned
    }
    return ret_val;
}
}  // namespace

extern "C" void aiml_model_decref(void* obj, const void* nodes, int32_t n_nodes) {
    if (model_dec_common(obj, "decref") == 0) { return; }
    // refcount hit 0: deep-free the inner heap BEFORE releasing the shell.
    if (nodes != nullptr && n_nodes > 0) {
        aiml_ser_free_decoded(obj, static_cast<const AimlTypeNode*>(nodes), n_nodes);
    }
    aiml_memdiff_forget(obj);
    if (quarantine_shell(obj)) { return; }           // level >= 2: keep poisoned shell
    if (aiml_trace_level() != 0) { static_cast<void>(take_alloc_size(obj)); } // level 1: drop the size record
    aiml::rt::mem_release(&static_cast<char*>(obj)[-static_cast<std::ptrdiff_t>(sizeof(AimlModelHeader))]);
}

extern "C" uint32_t aiml_model_refcount(const void* obj) {
    if (obj == nullptr || reinterpret_cast<uintptr_t>(obj) < sizeof(AimlModelHeader)) { return 0; }
    const AimlModelHeader* const hdr = reinterpret_cast<const AimlModelHeader*>((&static_cast<const char*>(obj)[-static_cast<std::ptrdiff_t>(sizeof(AimlModelHeader))]));
    if (hdr->magic != AIML_MODEL_MAGIC) { return 0; }
    return hdr->refcount;
}

extern "C" int32_t aiml_model_dec_hits_zero(void* obj) {
    // Same validation + poisoning as decref, but the caller frees the inner heap
    // (its field descriptors start at a subtree index, not node 0) and the shell.
    return model_dec_common(obj, "dec_hits_zero");
}

extern "C" void aiml_model_free_shell(void* obj) {
    if (obj == nullptr || reinterpret_cast<uintptr_t>(obj) < sizeof(AimlModelHeader)) { return; }
    aiml_memdiff_forget(obj);
    if (quarantine_shell(obj)) { return; }           // level >= 2: keep poisoned shell
    if (aiml_trace_level() != 0) { static_cast<void>(take_alloc_size(obj)); } // level 1: drop the size record
    aiml::rt::mem_release(&static_cast<char*>(obj)[-static_cast<std::ptrdiff_t>(sizeof(AimlModelHeader))]);
}
