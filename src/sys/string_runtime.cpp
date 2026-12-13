#include "unaligned_load.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "float_types.h"
#include "model_runtime.h"
#include "string_runtime.h"
#include "mem_diff_runtime.h"   // AIML_MEM_DIFF leaf-allocation tracking (no-op when disabled)
#include "log_runtime.h"        // AIML_MODEL_TRACE diagnostic ring (no-op when disabled)
#include "checked_alloc.h"     // aiml_xrealloc / aiml_alloc_failed for aiml_list_push_str_copy
#include "collection_runtime.h"
#include "ser_runtime.h"        // aiml_ser_free_decoded, aiml_ser_retain
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <type_traits>
#if !defined(__wasm__)
#include <sys/mman.h>   // mincore: is the page before a string mapped?
#include <unistd.h>
#endif

// OC-0248: `long` / `unsigned long` are written as intptr_t / uintptr_t in the runtime.  That is
// the same type on every aiml target (LP64 Linux x86-64/ARM64: 64 bit, wasm32: 32 bit), so the
// generated code does not change; a target where it is not the same type fails here.
static_assert(std::is_same<intptr_t, long>::value, "intptr_t must be long on aiml targets");
static_assert(std::is_same<uintptr_t, unsigned long>::value, "uintptr_t must be unsigned long on aiml targets");

// Must match GenericList layout (list_impl.cpp / path_runtime.cpp)
namespace {
struct AimlListRaw {
    int32_t size;
    int32_t capacity;
    void**  data;
};

// ── Handle lifecycle trace (AIML_TRACE_FRE) ─────────────────────────────────
// Debug-only: log every list/map handle new / incref / release / fre-decref with
// the handle-block pointer + rc, to pinpoint a double-free (an address whose rc
// drops to 0 and is freed, then freed again). No-op unless AIML_TRACE_FRE is set.
static inline bool aiml_trace_fre() {
    static int32_t on = -1;
    if (on < 0) { const char* const e = getenv("AIML_TRACE_FRE"); on = (e != nullptr && *e != 0) ? 1 : 0; }
    return on == 1;
}
}  // namespace
extern "C" void aiml_trace_fre_log(const char* tag, void* h, int32_t rc) {
    if (aiml_trace_fre() && h != nullptr) {
        aiml::rt::err_print("[FRE] %-10s h=%p rc=%d\n", tag, h, rc);
    }
}

// ── Refcounted string allocator (UAF protection) ─────────────────────────────
// Strings allocated via aiml_str_alloc get an 8-byte header prefixed:
//   {uint32_t magic = 'STRN', uint32_t refcount}
// Returned pointer skips the header → user code sees a normal char*.
// Decref-on-zero frees the whole allocation.
//
// Literals (.rodata) don't have the header.  incref/decref check the magic at
// `s - 8`; if it doesn't match, they no-op (literal / unmanaged buffer).
// False-positive risk: ~2^-32 per literal.
//
// Why bother: mirror's aiml_ser_free_decoded must release deserialized strings
// when a session closes (or a delta replaces them).  But user code may have
// aliased those string pointers into local variables.  Refcounting keeps the
// strings alive as long as any reference exists.
// Repro: tests/test_mirror_close_string_uaf.aiml
#define AIML_STR_MAGIC 0x5354524EU   // "STRN" in little-endian memory

namespace {
struct AimlStrHeader {
    uint32_t magic;
    uint32_t refcount;
};
}  // namespace

extern "C" char* aiml_str_alloc(size_t len) {
    void* const mem = aiml::rt::mem_alloc(sizeof(AimlStrHeader) + len + 1);
    if (mem == nullptr) { return nullptr; }
    AimlStrHeader* const hdr = static_cast<AimlStrHeader*>(mem);
    hdr->magic    = AIML_STR_MAGIC;
    hdr->refcount = 1;
    char* const data = &static_cast<char*>(mem)[sizeof(AimlStrHeader)];
    data[len] = '\0';
    aiml_memdiff_record(data, sizeof(AimlStrHeader) + len + 1);
    return data;
}

// IMMORTAL empty string: a single static "" with the STRN header and a sentinel refcount that
// incref/decref never touch and never free. Used for the DEFAULT value of unset model string
// fields (spec/61): a `.rodata` "" literal there is unsafe under drops-on — aiml_ser_free_decoded
// decref's every string field, and decref of a raw literal reads its `-8` header (may fault at a
// page boundary, or false-positive the STRN magic and free() rodata → SIGSEGV, the drops-on
// ZoneEntry-free crash). This immortal, header-carrying "" is safe to decref (no-op), `.len`→0.
#define AIML_STR_IMMORTAL 0xFFFFFFFFU
extern "C" char* aiml_str_empty(void) {
    static struct { AimlStrHeader hdr; char data[1]; } g_empty = { { AIML_STR_MAGIC, AIML_STR_IMMORTAL }, { '\0' } };
    return g_empty.data;
}

// aiml_dbg_strcmp: retained as a thin strcmp delegate.  The compiler emits a
// direct `strcmp` for AIML string ==/!= again (the instrumented variant was a
// WASM string-corruption hunt, root-caused to a serializer stride bug — see
// container_abi.h).  Kept so the exported symbol/header decl stay valid.
extern "C" int32_t aiml_dbg_strcmp(const char* a, const char* b) {
    return aiml::rt::str_compare(a, b);
}

extern "C" char* aiml_str_dup(const char* s) {
    if (s == nullptr) { return aiml_str_alloc(0); }
    const size_t len = aiml::rt::str_length(s);
    char* const dst = aiml_str_alloc(len);
    if (dst == nullptr) { return nullptr; }
    aiml::rt::mem_copy(dst, s, len);
    return dst;
}

extern "C" char* aiml_str_ndup(const char* s, size_t len) {
    if (s == nullptr) { return aiml_str_alloc(0); }
    // Honour C strndup semantics: stop at \0 even if len is larger.
    size_t actual = 0;
    while (actual < len && s[actual] != '\0') { actual++; }
    char* const dst = aiml_str_alloc(actual);
    if (dst == nullptr) { return nullptr; }
    aiml::rt::mem_copy(dst, s, actual);
    return dst;
}

// May the 8 bytes before `s` be read?  Within s's own page always (s is readable).  When the
// header would lie on the previous page and `s` is an unmanaged literal at the very start of a
// mapping (JIT rodata), that page may be unmapped — reading it faulted (seen in
// tests/lifetime/173: a "" literal landed at a page start once the code layout shifted).
// Rare (1 string in 512), so the syscall in that case costs nothing measurable.
namespace {
static inline bool header_readable(const char* s) {
#if defined(__wasm__)
    (void)s;
    return true;                     // linear memory: no unmapped pages below the data
#else
    static const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t p = reinterpret_cast<uintptr_t>(s);
    if ((p & (page - 1)) >= sizeof(AimlStrHeader)) { return true; }
    unsigned char resident{};
    return mincore(reinterpret_cast<void*>(((p - sizeof(AimlStrHeader)) & ~(page - 1))), 1, &resident) == 0;
#endif
}
}  // namespace

extern "C" void aiml_str_incref(char* s) {
    bool readable = s != nullptr && reinterpret_cast<uintptr_t>(s) >= sizeof(AimlStrHeader);
    if (readable) { readable = header_readable(s); }
    if (!readable) { return; }
    AimlStrHeader* const hdr = reinterpret_cast<AimlStrHeader*>((&static_cast<char*>(s)[-static_cast<std::ptrdiff_t>(sizeof(AimlStrHeader))]));
    if (hdr->magic != AIML_STR_MAGIC) { return; }
    if (hdr->refcount == AIML_STR_IMMORTAL) { return; }   // immortal "" default — never counted
    hdr->refcount++;
}

extern "C" void aiml_str_decref(char* s) {
    bool readable = s != nullptr && reinterpret_cast<uintptr_t>(s) >= sizeof(AimlStrHeader);
    if (readable) { readable = header_readable(s); }
    if (!readable) { return; }
    AimlStrHeader* const hdr = reinterpret_cast<AimlStrHeader*>((&static_cast<char*>(s)[-static_cast<std::ptrdiff_t>(sizeof(AimlStrHeader))]));
    if (hdr->magic != AIML_STR_MAGIC) { return; }
    if (hdr->refcount == AIML_STR_IMMORTAL) { return; }   // immortal "" default — never freed
    if (hdr->refcount <= 1) {
        hdr->magic = 0;  // poison to catch use-after-free in next access
        aiml_memdiff_forget(s);
        aiml::rt::mem_release(hdr);
    } else {
        hdr->refcount--;
    }
}

// ── spec/61 §7 managed string-local assignment helpers ───────────────────────
// See string_runtime.h. These maintain the invariant "slot = null | one owned RC ref" and
// never dereference a header before a foreign/possibly-freed address (dup reads only content;
// the released value is the slot's own owned reference).
extern "C" int32_t aiml_str_assign_copy(char** dst, const char* src) {
    if (dst == nullptr) { return 0; }
    char* const next = aiml_str_dup(src);   // acquire an independent RC reference BEFORE releasing old
    if (next == nullptr && src != nullptr) { return 0; }        // allocation failure → leave slot unchanged (src!=null case)
    char* const old = *dst;
    *dst = next;
    aiml_str_decref(old);              // safe: `old` was this slot's own owned ref (or null)
    return 1;
}

extern "C" void aiml_str_assign_move(char** dst, char* next) {
    if (dst == nullptr) { return; }
    char* const old = *dst;
    *dst = next;                       // `next` is a separate owned reference (or null)
    aiml_str_decref(old);
}

// ── spec/61 §4 target: SHARE on assignment (incref), not dup (AIML_MEM_V3 gate) ──────────────
// `set: [a, b]` where b is a borrow SHARES b's buffer (incref) instead of deep-copying it.
// Secure-before-release order (§5.5): incref the source FIRST, then decref the old dst — so a
// self-assignment `set:[x,x]` (src == old) is a safe no-op (rc +1 then −1). A literal / immortal
// src has no header → incref is a no-op (still shared safely). Distinct from aiml_str_assign_copy
// (which dups): this is the immutable-string share of §4, used only under AIML_MEM_V3.
// spec/61 §4.1: only a MANAGED string (STRN header) can be shared — its reference keeps it
// alive.  A string without one is memory somebody else owns: a literal, or a buffer of the
// runtime (rpc.method, a c_str(), a scratch buffer) that it frees or rewrites on its own
// schedule.  Sharing that pointer left the slot dangling (cosmosd: a global set from
// rpc.method, freed by the next poll_rpc).  Such a source is COPIED into a managed string.
// Literals are copied too: a header-less pointer cannot be told apart safely.
namespace {
static inline bool str_is_managed(const char* s) {
    bool ret_val = false;
    bool readable = s != nullptr && reinterpret_cast<uintptr_t>(s) >= sizeof(AimlStrHeader);
    if (readable) { readable = header_readable(s); }
    if (readable) {
        const AimlStrHeader* const hdr = reinterpret_cast<const AimlStrHeader*>((&s[-static_cast<std::ptrdiff_t>(sizeof(AimlStrHeader))]));
        ret_val = hdr->magic == AIML_STR_MAGIC;
    }
    return ret_val;
}
}  // namespace

extern "C" char* aiml_str_share(char* s) {
    if (s == nullptr) { return s; }
    if (str_is_managed(s)) { aiml_str_incref(s); return s; }
    return aiml_str_dup(s);
}

extern "C" int32_t aiml_str_assign_share(char** dst, char* src) {
    if (dst == nullptr) { return 0; }
    char* const next = aiml_str_share(src);  // acquire (shared or copied) BEFORE releasing old
    if (next == nullptr && src != nullptr) { return 0; }         // allocation failure → slot unchanged
    char* const old = *dst;
    *dst = next;
    aiml_str_decref(old);             // safe even if old == src (net rc unchanged)
    return 1;
}

extern "C" char* aiml_str_take_local(char** src) {
    if (src == nullptr) { return nullptr; }
    char* const value = *src;
    *src = nullptr;                    // slot nulled → its later scope-drop / decref-old is a no-op
    return value;
}

// ── spec/61 list scope-drop primitive ───────────────────────────────────────
// Frees an owned list<T> value-local's heap at scope exit (visitBlockStmt, kind 2).
// elemKind: 0 = raw/scalar (free the data buffer only); 1 = string (decref each
// element char*, then free the buffer); 2 = model (free each element struct's heap
// fields via aiml_ser_free_decoded using elemSize as the stride + serNodes, then free
// the buffer).  The list owns its elements by MOVE (ListImpl::push stores the raw value,
// no incref/copy — see list_impl.cpp), so exactly one free per element balances the
// original alloc.  Idempotent: nulls the struct so a double-drop (should not happen
// given move-detection) is a no-op, not a crash.
// spec/61 §5.5: release one owning interface fat pointer {obj, vtable}. The vtable's trailing slot
// (index = interface method count) is the concrete class's __free_ (fields + shell); without a
// vtable / method count the shell is freed shallow.
namespace {
static void aiml_free_iface_elem(const char* slot, int32_t methodCount) {
    void* const obj = aiml::load_unaligned<void*>(slot);
    if (obj == nullptr) { return; }
    void** const vt = aiml::load_unaligned<void**>(&slot[sizeof(void*)]);
    if (vt != nullptr && methodCount > 0 && vt[methodCount] != nullptr) {
        reinterpret_cast<void (*)(void*)>(vt[methodCount])(obj);
        return;
    }
    aiml::rt::mem_release(obj);
}
}  // namespace
extern "C" void aiml_iface_elem_free(void* slot, int32_t methodCount) {
    if (slot != nullptr) { aiml_free_iface_elem(static_cast<char*>(slot), methodCount); }
}
// A list<process> element (spec/23 §5.5).  Weak: runtimes without processes
// (WASM) link this file without process_runtime.
extern "C" void aiml_process_release(void* handle) __attribute__((weak));
namespace {
static void release_process_elem(void* handle) {
    if (handle != nullptr && aiml_process_release != nullptr) { aiml_process_release(handle); }
}
}  // namespace

extern "C" void aiml_list_free(void* list_ptr, int32_t elemKind,
                               int64_t elemSize, void* serNodes, int32_t serNodesCount) {
    if (list_ptr == nullptr) { return; }
    AimlListRaw* const lst = static_cast<AimlListRaw*>(list_ptr);
    if (lst->data == nullptr) { lst->size = 0; lst->capacity = 0; return; }
    if (elemKind == 1) {
        char** const elems = reinterpret_cast<char**>(lst->data);
        for (int32_t i = 0; i < lst->size; ++i) {
            if (elems[i] != nullptr) { aiml_str_decref(elems[i]); }
        }
    } else if (elemKind == 2 && serNodes != nullptr && elemSize > 0) {
        char* const base = reinterpret_cast<char*>(lst->data);
        for (int32_t i = 0; i < lst->size; ++i) {
            aiml_ser_free_decoded(&base[static_cast<int64_t>(i) * elemSize], static_cast<const AimlTypeNode*>(serNodes), serNodesCount);
        }
    } else if (elemKind == 3 && serNodes != nullptr) {
        // AIML v2 P3: elements are %M* references — decref each (order-independent, frees at 0).
        char** const elems = reinterpret_cast<char**>(lst->data);
        aiml_trace_record("list_free3", list_ptr, reinterpret_cast<unsigned long>(lst->data), static_cast<unsigned long>(lst->size), "elemK3");
        for (int32_t i = 0; i < lst->size; ++i) {
            if (elems[i] != nullptr) { aiml_model_decref(elems[i], serNodes, serNodesCount); }
        }
    } else if (elemKind == 4) {
        // spec/61 §5.5 (memV3): list<ptr<T>> elements are OWNING boxes ([fields], no rc). Deep-free
        // each box's heap fields (when it has a serNodes descriptor) then free the box shell. push
        // moved the box in (one owner) → exactly one free per element.
        char** const elems = reinterpret_cast<char**>(lst->data);
        for (int32_t i = 0; i < lst->size; ++i) {
            if (elems[i] != nullptr) {
                if (serNodes != nullptr) { aiml_ser_free_decoded(elems[i], static_cast<const AimlTypeNode*>(serNodes), serNodesCount); }
                aiml::rt::mem_release(elems[i]);
            }
        }
    } else if (elemKind == 5 && serNodes != nullptr) {
        // spec/61 §5.7 (memV3): a NESTED CONTAINER element is a refcounted HANDLE. Each element slot
        // holds a handle pointer; release it via its handle-rooted descriptor (LIST_PTR/MAP_PTR/
        // BUFFER_PTR root) → decref the inner handle, recursively releasing its own elements at rc 0.
        // elemSize is the pointer stride; the descriptor root reads the handle at the slot address.
        char* const base = reinterpret_cast<char*>(lst->data);
        for (int32_t i = 0; i < lst->size; ++i) {
            aiml_ser_free_decoded(&base[static_cast<int64_t>(i) * elemSize], static_cast<const AimlTypeNode*>(serNodes), serNodesCount);
        }
    } else if (elemKind == 7) {
        // spec/23 §5.5: list<process> elements are owned process handles.
        void** const elems = reinterpret_cast<void**>(lst->data);
        for (int32_t i = 0; i < lst->size; ++i) { release_process_elem(elems[i]); }
    } else if (elemKind == 6 && elemSize > 0) {
        // interface polymorphism: list<ptr<Interface>> elements are 16-byte fat pointers
        // {obj, vtable} (elemSize = sizeof(AimlFatPtr_<Iface>)). Stride by elemSize and free ONLY the
        // obj pointer (field 0) — the concrete implementation object push moved in (one owner). A
        // char** (8B) walk would misread the vtable global at odd indices and free() it → "invalid
        // pointer" (test_card_base_engine_api). The concrete type is dynamic, so there is no serNodes
        // to deep-free the obj's own heap fields here; the obj shell is freed shallow (behaviors are
        // field-less — a stateful implementor's inner heap fields would leak, not corrupt).
        char* const base = reinterpret_cast<char*>(lst->data);
        for (int32_t i = 0; i < lst->size; ++i) {
            aiml_free_iface_elem(&base[static_cast<int64_t>(i) * elemSize], serNodesCount);
        }
    } else {
        // No other case.
    }
    if (lst->data != nullptr) {
        if (aiml_trace_fre()) {
            aiml::rt::err_print("[FRE] %-10s h=%p rc=%d  (elemKind=%d size=%d)\n", "LDATA", lst->data, elemKind, elemKind, lst->size);
        }
    }
    aiml::rt::mem_release(lst->data);
    lst->data = nullptr;
    lst->size = 0;
    lst->capacity = 0;
}

// spec/61 §5.4: free the OWNED heap reachable from ONE list element slot, WITHOUT touching the data
// buffer or size. Mirrors the per-element branches of aiml_list_free. Used by clear()/pop() so a
// drained element's ownership is released mid-lifetime (the pop-loop / clear() idiom) — not only at
// the list's scope drop. clear()/pop() shrink `size` after the release, so aiml_list_free never
// revisits these slots. elemKind 2 (value-model inline) is released too: since CopyRetain a value
// copy taken from the element owns its own refs and survives (tests/lifetime/73).
namespace {
static void free_list_elem_at(char* slot, int32_t elemKind, int64_t /*elemSize*/,
                              void* serNodes, int32_t serNodesCount) {
    if (slot == nullptr) { return; }
    switch (elemKind) {
        case 1: { char* const s = aiml::load_unaligned<char*>(slot); if (s != nullptr) { aiml_str_decref(s); } break; }
        case 3: { char* const m = aiml::load_unaligned<char*>(slot); if (m != nullptr) { aiml_model_decref(m, serNodes, serNodesCount); } break; }
        case 4: { char* const box = aiml::load_unaligned<char*>(slot);
                  if (box != nullptr) { if (serNodes != nullptr) { aiml_ser_free_decoded(box, static_cast<const AimlTypeNode*>(serNodes), serNodesCount); } aiml::rt::mem_release(box); } break; }
        case 5: { if (serNodes != nullptr) { aiml_ser_free_decoded(slot, static_cast<const AimlTypeNode*>(serNodes), serNodesCount); } break; }  // nested handle (slot-rooted)
        case 6: { aiml_free_iface_elem(slot, serNodesCount); break; }                          // iface fat pointer
        case 2: { if (serNodes != nullptr) { aiml_ser_free_decoded(slot, static_cast<const AimlTypeNode*>(serNodes), serNodesCount); } break; }
        case 7: { release_process_elem(aiml::load_unaligned<void*>(slot)); break; }
        default: break;  // elemKind 0: scalar/POD, nothing to free
    }
}
}  // namespace

// spec/61 §5.4: clear() — release every element's owned heap, then reset size to 0 KEEPING the data
// buffer/capacity for reuse.
extern "C" void aiml_list_clear_elems(void* list_ptr, int32_t elemKind, int64_t elemSize,
                                      void* serNodes, int32_t serNodesCount) {
    if (list_ptr == nullptr) { return; }
    AimlListRaw* const lst = static_cast<AimlListRaw*>(list_ptr);
    if (lst->data != nullptr && elemKind != 0) {
        char* const base = reinterpret_cast<char*>(lst->data);
        const int64_t stride = elemSize > 0 ? elemSize : static_cast<int64_t>(sizeof(void*));  // spec/61 §5.7
        for (int32_t i = 0; i < lst->size; ++i) {
            free_list_elem_at(&base[static_cast<int64_t>(i) * stride], elemKind, elemSize,
                              serNodes, serNodesCount);
        }
    }
    lst->size = 0;
}

// spec/61 §5.4: pop() whose result is DISCARDED — release the last element's owned heap, then size--.
// Same element-ownership release as clear(); keeps the buffer. (A BOUND pop — decl x = l.pop — goes
// through ListImpl::pop and the local owns/drops the result instead.)
extern "C" void aiml_list_pop_free(void* list_ptr, int32_t elemKind, int64_t elemSize,
                                   void* serNodes, int32_t serNodesCount) {
    if (list_ptr == nullptr) { return; }
    AimlListRaw* const lst = static_cast<AimlListRaw*>(list_ptr);
    if (lst->size <= 0) { return; }
    if (lst->data != nullptr && elemKind != 0) {
        char* const base = reinterpret_cast<char*>(lst->data);
        const int64_t stride = elemSize > 0 ? elemSize : static_cast<int64_t>(sizeof(void*));  // spec/61 §5.7
        free_list_elem_at(&base[static_cast<int64_t>((lst->size - 1)) * stride], elemKind, elemSize,
                          serNodes, serNodesCount);
    }
    lst->size -= 1;
}

// ── spec/61 §5 Option B: list<T> as a refcounted HANDLE (memV3 only) ──────────
// A list<T> value-local under AIML_MEM_V3 is a heap block laid out as
//   [ int32 rc ][ int32 pad ][ AimlListRaw {size,cap,data} ]
// and the pointer stored in the variable slot points at the AimlListRaw part, so
// every ListImpl op (which GEPs a GenericList) is UNCHANGED — the rc lives 8
// bytes before the returned pointer. Assignment increfs (aliasing); scope-exit
// decrefs and frees data + block at rc 0. Kept out of the OFF/deployed path
// (list stays an inline value struct there).
extern "C" void* aiml_list_handle_new() {
    // 8-byte header + AimlListRaw (16 bytes on 64-bit); calloc → size=cap=0, data=null.
    char* const block = static_cast<char*>(aiml::rt::mem_alloc_zeroed(1, 8 + sizeof(AimlListRaw)));
    if (block == nullptr) { return nullptr; }
    *reinterpret_cast<int32_t*>(block) = 1;   // rc = 1
    aiml_trace_fre_log("LNEW", &block[8], 1);
    return &block[8];                          // pointer at the AimlListRaw
}
extern "C" void aiml_list_handle_incref(void* h) {
    if (h == nullptr) { return; }
    int32_t* const rc = reinterpret_cast<int32_t*>(&static_cast<char*>(h)[-8]);
    (*rc)++;
    aiml_trace_fre_log("LINC", h, *rc);
}
// decref; at rc 0 free the elements + data buffer (via aiml_list_free) and the block.
extern "C" void aiml_list_handle_release(void* h, int32_t elemKind,
                                         int64_t elemSize, void* serNodes,
                                         int32_t serNodesCount) {
    if (h == nullptr) { return; }
    int32_t* const rc = reinterpret_cast<int32_t*>(&static_cast<char*>(h)[-8]);
    aiml_trace_fre_log("LREL", h, *rc - 1);
    if (--(*rc) > 0) { return; }
    aiml_trace_fre_log("LFREE", h, *rc);
    aiml_cap_forget(h);                                               // spec/71 §5
    aiml_list_free(h, elemKind, elemSize, serNodes, serNodesCount);  // frees data + elements
    aiml::rt::mem_release(&static_cast<char*>(h)[-8]);                                  // free the handle block
}
// {copy: L} — new INDEPENDENT-spine handle: fresh data buffer, elements copied by
// value (referents shared; strings/models are pointers copied verbatim then
// incref'd by the caller per elemKind). elemSize = per-element stride in bytes.
extern "C" void* aiml_list_handle_copy(void* src, int64_t elemSize, int32_t elemKind) {
    void* const h = aiml_list_handle_new();
    if (h == nullptr || src == nullptr) { return h; }
    aiml_cap_copy(src, h);   // spec/71 F71-6
    AimlListRaw* const s = static_cast<AimlListRaw*>(src);
    AimlListRaw* const d = static_cast<AimlListRaw*>(h);
    const int32_t n = s->size;
    if (n <= 0 || s->data == nullptr) { return h; }
    d->size = n; d->capacity = n;
    d->data = static_cast<void**>(aiml::rt::mem_alloc(static_cast<size_t>(n) * static_cast<size_t>(elemSize)));
    aiml::rt::mem_copy(d->data, s->data, static_cast<size_t>(n) * static_cast<size_t>(elemSize));
    // Shallow copy: shared referents must be retained so both spines can free.
    if (elemKind == 1) {                       // list<string>: incref each shared string
        char** const e = reinterpret_cast<char**>(d->data);
        for (int32_t i = 0; i < n; ++i) { if (e[i] != nullptr) { aiml_str_incref(e[i]); } }
    } else if (elemKind == 3) {                 // list<shared/%M*>: incref each shared model
        void** const e = reinterpret_cast<void**>(d->data);
        for (int32_t i = 0; i < n; ++i) { if (e[i] != nullptr) { aiml_model_incref(e[i]); } }
    } else if (elemKind == 5) {                 // spec/61 §5.7: nested container handle — share (incref)
        // all list/map/buffer handles carry the same [i32 rc][i32 pad] header, so a generic rc
        // bump at (handle-8) co-owns the inner container regardless of its kind (shallow copy).
        void** const e = reinterpret_cast<void**>(d->data);
        for (int32_t i = 0; i < n; ++i) {
            if (e[i] != nullptr) { ++(*reinterpret_cast<int32_t*>(&static_cast<char*>(e[i])[-8])); }
        }
    } else {
        // No other case.
    }
    return h;
}

// spec/61 §5.1: after a bit-copy of inline value-model elements (shallow `copy` / `slice`), retain
// each element member-wise (strings/handles incref'd) so both lists own balanced references.
extern "C" void aiml_list_retain_elems(void* list, int64_t elemSize, const void* nodes, int32_t n_nodes) {
    if (list == nullptr || nodes == nullptr) { return; }
    AimlListRaw* const l = static_cast<AimlListRaw*>(list);
    char* const base = reinterpret_cast<char*>(l->data);
    for (int32_t i = 0; base != nullptr && i < l->size; ++i) { aiml_ser_retain(&base[static_cast<int64_t>(i) * elemSize], static_cast<const AimlTypeNode*>(nodes), n_nodes); }
}

// ── spec/61 §5 Option B (memV3): buffer as a refcounted HANDLE ────────────────
// Buffer layout (mirrors compress_runtime.h / BufferImpl): { i32 size, i32 cap, i32 read,
// i32 write, i8* data } = 24 bytes on 64-bit. Handle = [i32 rc][i32 pad][AimlBufRaw]; the stored
// pointer targets the AimlBufRaw so every BufferImpl op is unchanged. No element ownership (raw
// bytes) → release just frees the data buffer + block. memV3-only (buffer stays inline under OFF).
namespace {
struct AimlBufRaw { int32_t size; int32_t capacity; int32_t read_idx; int32_t write_idx; void* data; };
}  // namespace
extern "C" void* aiml_buffer_handle_new() {
    char* const block = static_cast<char*>(aiml::rt::mem_alloc_zeroed(1, 8 + sizeof(AimlBufRaw)));
    if (block == nullptr) { return nullptr; }
    *reinterpret_cast<int32_t*>(block) = 1;   // rc = 1
    return &block[8];
}
extern "C" void aiml_buffer_handle_incref(void* h) {
    if (h == nullptr) { return; }
    (*reinterpret_cast<int32_t*>(&static_cast<char*>(h)[-8]))++;
}
extern "C" void aiml_buffer_handle_release(void* h) {
    if (h == nullptr) { return; }
    int32_t* const rc = reinterpret_cast<int32_t*>(&static_cast<char*>(h)[-8]);
    if (--(*rc) > 0) { return; }
    AimlBufRaw* const b = static_cast<AimlBufRaw*>(h);
    aiml::rt::mem_release(b->data); b->data = nullptr;
    aiml::rt::mem_release(&static_cast<char*>(h)[-8]);
}
// {copy: B} — new INDEPENDENT buffer: fresh data block (capacity bytes) with the bytes copied.
extern "C" void* aiml_buffer_handle_copy(void* src) {
    void* const h = aiml_buffer_handle_new();
    if (h == nullptr || src == nullptr) { return h; }
    AimlBufRaw* const s = static_cast<AimlBufRaw*>(src);
    AimlBufRaw* const d = static_cast<AimlBufRaw*>(h);
    d->size = s->size; d->capacity = s->capacity;
    d->read_idx = s->read_idx; d->write_idx = s->write_idx;
    if (s->capacity > 0) {
        d->data = aiml::rt::mem_alloc(static_cast<size_t>(s->capacity));
        if (d->data != nullptr && s->data != nullptr) { aiml::rt::mem_copy(d->data, s->data, static_cast<size_t>(s->capacity)); }
    }
    return h;
}

// ── spec/61 map scope-drop primitive ────────────────────────────────────────
// Layout mirrors MapImpl (map_impl.cpp): { i32 size, i32 capacity, uint8_t* occ,
// void* keys, void* vals }.  occ[i]==1 marks slot i occupied.  Frees the occ/keys/vals
// buffers and, per occupied slot, decref's string keys/values (kind 1) and frees model
// values' heap (kind 2, via valStride + valNodes).  Same safety profile as list-drop:
// a map<K:V> value-local is a stack struct (by-ref), it does not escape by design.
namespace {
struct AimlMapRaw { int32_t size; int32_t capacity; uint8_t* occ; void* keys; void* vals; };
}  // namespace
extern "C" void aiml_map_free(void* map_ptr, int32_t keyKind, int64_t keyStride,
                              int32_t valKind, int64_t valStride,
                              void* valNodes, int32_t valNodesCount) {
    if (map_ptr == nullptr) { return; }
    AimlMapRaw* const m = static_cast<AimlMapRaw*>(map_ptr);
    // MapImpl (map_impl.cpp) is a DENSE store: put appends at keys[size]/vals[size] and bumps
    // size; get/contains/remove linear-scan [0,size). The `occ` bitmap is vestigial (never written
    // by put — walking it read past the never-grown occ buffer, the old "Invalid read of size 1").
    // Reclaim over the dense range [0,size): put OWNS its string keys/values via dup (§8), so one
    // decref per live entry balances that dup exactly.
    // Release pass whenever a key OR value kind owns something (independent of the key type).
    const bool valueNeedsRelease = (valKind == 1 || valKind == 2 || valKind == 3 || valKind == 5 || valKind == 6);
    if (keyKind == 1 || valueNeedsRelease) {
        char* const keyBase = reinterpret_cast<char*>(m->keys);
        char* const valBase = reinterpret_cast<char*>(m->vals);
        for (int32_t i = 0; i < m->size; ++i) {
            if (keyKind == 1 && keyBase != nullptr) {
                char* const k = aiml::load_unaligned<char*>(&keyBase[static_cast<int64_t>(i) * keyStride]);
                if (k != nullptr) { aiml_str_decref(k); }
            }
            if (valKind == 1 && valBase != nullptr) {
                char* const v = aiml::load_unaligned<char*>(&valBase[static_cast<int64_t>(i) * valStride]);
                if (v != nullptr) { aiml_str_decref(v); }
            } else if (valKind == 2 && valBase != nullptr && valNodes != nullptr) {
                aiml_ser_free_decoded(&valBase[static_cast<int64_t>(i) * valStride], static_cast<const AimlTypeNode*>(valNodes), valNodesCount);
            } else if (valKind == 5 && valBase != nullptr) {
                // spec/61 §6.1: owning ptr<T> box value → free fields (if any) + shell
                void* const v = aiml::load_unaligned<void*>(&valBase[static_cast<int64_t>(i) * valStride]);
                if (v != nullptr) { if (valNodes != nullptr) { aiml_ser_free_decoded(v, static_cast<const AimlTypeNode*>(valNodes), valNodesCount); } aiml::rt::mem_release(v); }
            } else if (valKind == 6 && valBase != nullptr) {
                aiml_free_iface_elem(&valBase[static_cast<int64_t>(i) * valStride], valNodesCount);   // interface fat pointer
            } else if (valKind == 3 && valBase != nullptr && valNodes != nullptr) {
                // AIML v2 P3: map<K:Model> value is a %M* reference — decref it.
                char* const v = aiml::load_unaligned<char*>(&valBase[static_cast<int64_t>(i) * valStride]);
                aiml_trace_record("map_free3", map_ptr, reinterpret_cast<unsigned long>(v), static_cast<unsigned long>(i), "valK3");
                if (v != nullptr) { aiml_model_decref(v, valNodes, valNodesCount); }
            } else {
                // No other case.
            }
        }
    }
    if (m->keys != nullptr) { aiml_trace_fre_log("MKEYS", m->keys, valKind); }
    aiml::rt::mem_release(m->occ);  m->occ  = nullptr;
    aiml::rt::mem_release(m->keys); m->keys = nullptr;
    aiml::rt::mem_release(m->vals); m->vals = nullptr;
    m->size = 0; m->capacity = 0;
}

// ── spec/61 §5 Option B (memV3): map<K:V> as a refcounted HANDLE ──────────────
// Same discipline as the list handle: a heap block [i32 rc][i32 pad][AimlMapRaw] with the
// stored pointer at the AimlMapRaw part, so every MapImpl op is unchanged. Assignment increfs
// (aliasing); scope-exit decrefs and frees at rc 0. memV3-only (map stays inline under OFF).
extern "C" void* aiml_map_handle_new() {
    char* const block = static_cast<char*>(aiml::rt::mem_alloc_zeroed(1, 8 + sizeof(AimlMapRaw)));
    if (block == nullptr) { return nullptr; }
    *reinterpret_cast<int32_t*>(block) = 1;   // rc = 1
    aiml_trace_fre_log("MNEW", &block[8], 1);
    return &block[8];
}
extern "C" void aiml_map_handle_incref(void* h) {
    if (h == nullptr) { return; }
    (*reinterpret_cast<int32_t*>(&static_cast<char*>(h)[-8]))++;
    aiml_trace_fre_log("MINC", h, *reinterpret_cast<int32_t*>(&static_cast<char*>(h)[-8]));
}
extern "C" void aiml_map_handle_release(void* h, int32_t keyKind, int64_t keyStride,
                                        int32_t valKind, int64_t valStride,
                                        void* valNodes, int32_t valNodesCount) {
    if (h == nullptr) { return; }
    int32_t* const rc = reinterpret_cast<int32_t*>(&static_cast<char*>(h)[-8]);
    aiml_trace_fre_log("MREL", h, *rc - 1);
    if (--(*rc) > 0) { return; }
    aiml_trace_fre_log("MFREE", h, *rc);
    aiml_cap_forget(h);                                               // spec/71 §5
    aiml_map_free(h, keyKind, keyStride, valKind, valStride, valNodes, valNodesCount);
    aiml::rt::mem_release(&static_cast<char*>(h)[-8]);
}
// {copy: M} — new INDEPENDENT-spine map: fresh dense arrays, entries value-copied; shared string/
// model referents incref'd (both spines can then free). keyKind/valKind: 0 scalar, 1 string, 3 %M*.
extern "C" void* aiml_map_handle_copy(void* src, int64_t keyStride, int64_t valStride,
                                      int32_t keyKind, int32_t valKind) {
    void* const h = aiml_map_handle_new();
    if (h == nullptr || src == nullptr) { return h; }
    aiml_cap_copy(src, h);   // spec/71 F71-6
    AimlMapRaw* const s = static_cast<AimlMapRaw*>(src);
    AimlMapRaw* const d = static_cast<AimlMapRaw*>(h);
    const int32_t n = s->size;
    if (n <= 0) { return h; }
    d->size = n; d->capacity = n;
    d->occ  = static_cast<uint8_t*>(aiml::rt::mem_alloc_zeroed(static_cast<size_t>(n), 1));
    d->keys = aiml::rt::mem_alloc(static_cast<size_t>(n) * static_cast<size_t>(keyStride));
    d->vals = aiml::rt::mem_alloc(static_cast<size_t>(n) * static_cast<size_t>(valStride));
    if (s->keys != nullptr) { aiml::rt::mem_copy(d->keys, s->keys, static_cast<size_t>(n) * static_cast<size_t>(keyStride)); }
    if (s->vals != nullptr) { aiml::rt::mem_copy(d->vals, s->vals, static_cast<size_t>(n) * static_cast<size_t>(valStride)); }
    if (keyKind == 1 && d->keys != nullptr) {
        char* const kb = reinterpret_cast<char*>(d->keys);
        for (int32_t i = 0; i < n; ++i) { char* const k = aiml::load_unaligned<char*>(&kb[static_cast<int64_t>(i)*keyStride]); if (k != nullptr) { aiml_str_incref(k); } }
    }
    if (valKind == 1 && d->vals != nullptr) {
        char* const vb = reinterpret_cast<char*>(d->vals);
        for (int32_t i = 0; i < n; ++i) { char* const v = aiml::load_unaligned<char*>(&vb[static_cast<int64_t>(i)*valStride]); if (v != nullptr) { aiml_str_incref(v); } }
    } else if (valKind == 3 && d->vals != nullptr) {
        char* const vb = reinterpret_cast<char*>(d->vals);
        for (int32_t i = 0; i < n; ++i) { void* const v = aiml::load_unaligned<void*>(&vb[static_cast<int64_t>(i)*valStride]); if (v != nullptr) { aiml_model_incref(v); } }
    } else if (valKind == 4 && d->vals != nullptr) {
        // spec/61 §5.7: shallow copy shares each nested container handle (rc at h-8 for list/map/buffer).
        char* const vb = reinterpret_cast<char*>(d->vals);
        for (int32_t i = 0; i < n; ++i) { void* const v = aiml::load_unaligned<void*>(&vb[static_cast<int64_t>(i)*valStride]); if (v != nullptr) { aiml_list_handle_incref(v); } }
    } else {
        // No other case.
    }
    return h;
}

// ── string.lower ─────────────────────────────────────────────────────────────
extern "C" char* aiml_str_lower(const char* s) {
    if (s == nullptr) { return aiml_str_alloc(0); }
    char* const out = aiml_str_dup(s);
    for (char* p = out; *p != 0; ++p) { *p = static_cast<char>(aiml::ascii_tolower(static_cast<unsigned char>(*p))); }
    return out;
}

// ── string.upper ─────────────────────────────────────────────────────────────
extern "C" char* aiml_str_upper(const char* s) {
    if (s == nullptr) { return aiml_str_alloc(0); }
    char* const out = aiml_str_dup(s);
    for (char* p = out; *p != 0; ++p) { *p = static_cast<char>(aiml::ascii_toupper(static_cast<unsigned char>(*p))); }
    return out;
}

// ── string.title ─────────────────────────────────────────────────────────────
// Python-style title case: uppercase first char of every whitespace-separated
// word, lowercase the rest.  Punctuation (including `_` and `-`) is NOT
// treated as a word break — it stays in place and only character casing
// changes.  For snake_case → display labels chain with `.replace`:
//     - decl: [pretty, string, { call: [{ call: [s.replace, "_", " "] }.title] }]
// Examples:
//   "hello world"  → "Hello World"
//   "WORKOUT"      → "Workout"
//   "foo_bar"      → "Foo_bar"   (no separator-replace; use .replace first)
extern "C" char* aiml_str_title(const char* s) {
    if (s == nullptr) { return aiml_str_alloc(0); }
    char* const out = aiml_str_dup(s);
    bool at_word_start = true;
    for (char* p = out; *p != 0; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (aiml::ascii_isspace(c) != 0) {
            at_word_start = true;
        } else if (at_word_start) {
            *p = static_cast<char>(aiml::ascii_toupper(c));
            at_word_start = false;
        } else {
            *p = static_cast<char>(aiml::ascii_tolower(c));
        }
    }
    return out;
}

// ── string.trim ──────────────────────────────────────────────────────────────
extern "C" char* aiml_str_trim(const char* s) {
    if (s == nullptr) { return aiml_str_alloc(0); }
    // skip leading whitespace
    while (*s != 0 && aiml::ascii_isspace(static_cast<unsigned char>(*s)) != 0) { ++s; }
    if (*s == '\0') { return aiml_str_alloc(0); }
    // find last non-whitespace
    const char* end = s + aiml::rt::str_length(s) - 1;
    while (end > s && aiml::ascii_isspace(static_cast<unsigned char>(*end)) != 0) { --end; }
    const size_t len = static_cast<size_t>((end - s + 1));
    return aiml_str_ndup(s, len);
}

// ── string.replace ───────────────────────────────────────────────────────────
extern "C" char* aiml_str_replace(const char* s, const char* old_str, const char* new_str) {
    if (s == nullptr) { return aiml_str_alloc(0); }
    if (old_str == nullptr || old_str[0] == '\0') { return aiml_str_dup(s); }
    if (new_str == nullptr) { new_str = ""; }

    const size_t old_len = aiml::rt::str_length(old_str);
    const size_t new_len = aiml::rt::str_length(new_str);

    // Count occurrences to pre-allocate
    size_t count = 0;
    const char* p = s;
    for (p = aiml::rt::str_find(p, old_str); p != nullptr; p = aiml::rt::str_find(&p[old_len], old_str)) { ++count; }

    if (count == 0) { return aiml_str_dup(s); }

    const size_t src_len = aiml::rt::str_length(s);
    const size_t out_len = src_len + count * (new_len - old_len);
    char* const out = aiml_str_alloc(out_len);
    if (out == nullptr) { return aiml_str_dup(s); }

    char* dst = out;
    p = s;
    while (*p != 0) {
        const char* const hit = aiml::rt::str_find(p, old_str);
        if (hit == nullptr) {
            aiml::rt::str_copy(dst, p);
            break;
        }
        const size_t chunk = static_cast<size_t>((hit - p));
        aiml::rt::mem_copy(dst, p, chunk);
        dst = &dst[chunk];
        aiml::rt::mem_copy(dst, new_str, new_len);
        dst = &dst[new_len];
        p = &hit[old_len];
    }
    // aiml_str_alloc already writes the trailing \0 at out[out_len].
    return out;
}

// ── runtime-built list<string> ───────────────────────────────────────────────
// One growth path for fill functions (regex, glob): an owned copy per element.
// Out of memory aborts like every other runtime allocation (checked_alloc.h),
// so there is no result to check; a null list is a no-op.
extern "C" void aiml_list_push_str_copy(void* list_ptr, const char* s, size_t len) {
    AimlListRaw* const list = static_cast<AimlListRaw*>(list_ptr);
    if (list == nullptr) { return; }
    if (list->size >= list->capacity) {
        const int32_t cap = list->capacity > 0 ? list->capacity * 2 : 8;
        list->data = static_cast<void**>(aiml_xrealloc(list->data, static_cast<size_t>(cap) * sizeof(void*)));
        list->capacity = cap;
    }
    const size_t n = (s != nullptr) ? len : 0;
    char* const copy = aiml_str_ndup(s != nullptr ? s : "", n);
    if (copy == nullptr) { aiml_alloc_failed(n + 1); }
    list->data[list->size] = copy; ++list->size;
}

// spec/10: the message of an IndexOutOfBoundsException ("index 5 of 1"), managed.
extern "C" char* aiml_index_message(int32_t index, int32_t len) {
    std::array<char, 64> buf{};
    aiml::rt::text_write(buf.data(), buf.size(), "index %d of %d", index, len);
    return aiml_str_dup(buf.data());
}

// ── string.split ─────────────────────────────────────────────────────────────
// Fills an AimlListRaw (same layout as GenericList) with refcounted parts.
extern "C" int32_t aiml_str_split_fill(const char* s, const char* delim, void* list_ptr) {
    AimlListRaw* const list = static_cast<AimlListRaw*>(list_ptr);
    if (s == nullptr || delim == nullptr || list == nullptr) { return 0; }

    const size_t delim_len = aiml::rt::str_length(delim);
    if (delim_len == 0) {
        // Split into individual characters
        const size_t slen = aiml::rt::str_length(s);
        for (size_t i = 0; i < slen; ++i) {
            if (list->size >= list->capacity) {
                const int32_t newCap = list->capacity > 0 ? list->capacity * 2 : 8;
                void** const newData = static_cast<void**>(aiml::rt::mem_resize(list->data, static_cast<size_t>(newCap) * sizeof(void*)));
                if (newData == nullptr) { return list->size; }
                list->data = newData;
                list->capacity = newCap;
            }
            list->data[list->size] = aiml_str_ndup(&s[i], 1); ++list->size;
        }
        return list->size;
    }

    const char* p = s;
    int32_t count = 0;
    while (true) {
        const char* const hit = aiml::rt::str_find(p, delim);
        const size_t part_len = hit != nullptr ? static_cast<size_t>((hit - p)) : aiml::rt::str_length(p);

        // Grow if needed
        if (list->size >= list->capacity) {
            const int32_t newCap = list->capacity > 0 ? list->capacity * 2 : 8;
            void** const newData = static_cast<void**>(aiml::rt::mem_resize(list->data, static_cast<size_t>(newCap) * sizeof(void*)));
            if (newData == nullptr) { return count; }
            list->data = newData;
            list->capacity = newCap;
        }
        list->data[list->size] = aiml_str_ndup(p, part_len); ++list->size;
        ++count;

        if (hit == nullptr) { break; }
        p = &hit[delim_len];
    }
    return count;
}

// ── string.parse_i32 ────────────────────────────────────────────────────────
extern "C" int32_t aiml_str_parse_i32(const char* s) {
    if (s == nullptr || *s == 0) { return 0; }
    return static_cast<int32_t>(aiml::rt::text_to_long(s, nullptr, 10));
}

// ── string.parse_f32 ────────────────────────────────────────────────────────
extern "C" float32_t aiml_str_parse_f32(const char* s) {
    if (s == nullptr || *s == 0) { return 0.0F; }
    return aiml::rt::text_to_float(s, nullptr);
}

// ── sys.format_fixed(value, decimals) → string ──────────────────────────────
// spec/23 F23-78: a real with a FIXED number of decimals.  Interpolation prints an f64 with up
// to 15 digits and an f32 with 6, so a column of numbers never lined up and callers rounded by
// hand over whole thousandths.  `decimals` is clamped to 0..17 (an f64 carries no more digits);
// the result is an aiml-MANAGED string (spec/61 §4), so the caller's drop can read its header.
extern "C" char* aiml_sys_format_fixed(float64_t value, int32_t decimals) {
    if (decimals < 0)  { decimals = 0; }
    if (decimals > 17) { decimals = 17; }
    std::array<char, 512> buf{};
    const int32_t n = aiml::rt::text_format(buf.data(), buf.size(), "%.*f", static_cast<int>(decimals), value);
    if (n < 0) { return aiml_str_dup(""); }
    if (static_cast<size_t>(n) < buf.size()) { return aiml_str_dup(buf.data()); }
    // a huge magnitude needs more room than the stack buffer
    char* const big = static_cast<char*>(aiml::rt::mem_alloc(static_cast<size_t>(n) + 1));
    if (big == nullptr) { return aiml_str_dup(""); }
    aiml::rt::text_write(big, static_cast<size_t>(n) + 1, "%.*f", static_cast<int>(decimals), value);
    char* const out = aiml_str_dup(big);
    aiml::rt::mem_release(big);
    return out;
}

// ── string.parse_f64 ────────────────────────────────────────────────────────
// spec/09: the f64 counterpart of parse_f32.  Going through parse_f32 + cast kept only f32
// precision ("0.123456789" -> 0.123456791043282), because the digits were already gone before
// the widening; strtod reads them all.
extern "C" float64_t aiml_str_parse_f64(const char* s) {
    if (s == nullptr || *s == 0) { return 0.0; }
    return aiml::rt::text_to_double(s, nullptr);
}
