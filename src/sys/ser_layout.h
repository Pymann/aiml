#pragma once
/*
 * ser_layout.h — schema evolution of stored Kv records (spec/31 §7).
 *
 * A record is a flat sequence of field values without names; it can only be read with the
 * layout it was written with.  A persistent Kv therefore keeps the layout of its value type
 * next to its records.  When a type has gained fields at the END (of itself or of a nested
 * type), an old record is rewritten into the current form: old fields as they are, each
 * new field with its declared default.
 */
#include "ser_runtime.h"
#include <cstdint>
#include <string>
#include <vector>

namespace aiml::layout {

// What the compiler knows about a field and AimlTypeNode does not carry.  Parallel to the
// nodes: entry i describes node i; empty for nodes that are not a field.
struct FieldMeta {
    std::string name;
    std::string type;               // declared type of the field
    bool        construct = false;  // value-model field: exists from the start, never null
    std::string def;                // default: raw bytes of the slot, or the text of a string
};

struct Layout {
    std::vector<AimlTypeNode> nodes;
    std::vector<FieldMeta>    meta;
    uint32_t                  fp  = 0;      // aiml_ser_schema_fingerprint
    bool                      raw = false;  // records are the plain struct bytes (no heap fields)
    int32_t size() const { return nodes.empty() ? 0 : nodes[0].elem_size; }
};

// Reads the table the compiler emits at db.open_kv.  False: it does not fit the nodes.
bool from_compiler(const AimlTypeNode* nodes, int32_t n_nodes, const uint8_t* meta, int32_t meta_len,
                   Layout& out);

// Stored form.
std::string to_bytes(const Layout& layout);
bool        from_bytes(const uint8_t* data, size_t len, Layout& out);

// Can records of `from` be read as `to`?  If not, `why` names the field.
bool compatible(const Layout& from, const Layout& to, std::string& why);

// The field names and types that differ although both layouts have the same shape ("" = none).
std::string renamed(const Layout& from, const Layout& to);

// Schema fingerprint of a guarded blob ([len][magic][fp]…), 0 if it carries none.
uint32_t blob_fingerprint(const char* blob);

// Rewrites a guarded blob of `from` into one of `to` (compatible() must hold).
// False: the blob is damaged.
bool upgrade_blob(const char* blob, const Layout& from, const Layout& to, std::string& out);

// The same for plain struct bytes.  False: the layout holds a pointer.
bool upgrade_raw(const uint8_t* data, const Layout& from, const Layout& to, std::string& out);

// Plain struct bytes of an unknown older version: what lies within `len` is kept,
// fields beyond it get their default.
bool extend_raw(const uint8_t* data, size_t len, const Layout& to, std::string& out);

}  // namespace aiml::layout
