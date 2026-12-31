/*
 * ser_layout.cpp — see ser_layout.h and spec/31 §7.
 */
#include "ser_layout.h"
#include "rt_libc.h"  // C library access goes through aiml::rt

namespace aiml::layout {
namespace {

constexpr uint32_t kBlobMagic = 0xA1F5C0DEU;   // AIML_SER_MAGIC in ser_runtime.cpp
constexpr int32_t  kMaxNest   = 64;            // as in the decoder

// ── byte cursor ──────────────────────────────────────────────────────────────
struct Reader {
    const uint8_t* data;
    size_t         len;
    size_t         pos  = 0;
    bool           good = true;

    const uint8_t* take(size_t n) {
        if (!good || n > len - pos) { good = false; return nullptr; }
        const uint8_t* const at = &data[pos];
        pos += n;
        return at;
    }
    uint32_t u32() {
        uint32_t v = 0;
        const uint8_t* const at = take(4);
        if (at != nullptr) { aiml::rt::mem_copy(&v, at, 4); }
        return v;
    }
    uint8_t u8() {
        const uint8_t* const at = take(1);
        return at != nullptr ? *at : static_cast<uint8_t>(0);
    }
    std::string text() {
        const uint32_t n = u32();
        const uint8_t* const at = take(n);
        return at != nullptr ? std::string(reinterpret_cast<const char*>(at), n) : std::string();
    }
};

void put_u32(std::string& out, uint32_t v) { out.append(reinterpret_cast<const char*>(&v), 4); }
void put_text(std::string& out, const std::string& s) { put_u32(out, static_cast<uint32_t>(s.size())); out += s; }

// Copies n bytes from the old blob to the new one.
void pass(Reader& in, std::string& out, size_t n) {
    const uint8_t* const at = in.take(n);
    if (at != nullptr) { out.append(reinterpret_cast<const char*>(at), n); }
}

bool read_meta(Reader& in, size_t n_nodes, std::vector<FieldMeta>& meta) {
    for (size_t i = 0; i < n_nodes && in.good; i++) {
        FieldMeta m;
        m.name      = in.text();
        m.type      = in.text();
        m.construct = in.u8() != 0;
        m.def       = in.text();
        meta.push_back(std::move(m));
    }
    return in.good;
}

// Every index a walker follows must lie inside the array: a stored layout is a file.
bool sound(const std::vector<AimlTypeNode>& ns) {
    const int64_t n = static_cast<int64_t>(ns.size());
    for (const AimlTypeNode& d : ns) {
        switch (d.kind) {
        case AIML_TD_STRUCT:
        case AIML_TD_UNION:
            if (d.param1 < 0 || d.param2 < 0 || static_cast<int64_t>(d.param1) + d.param2 > n) { return false; }
            break;
        case AIML_TD_MAP:
            if (d.param1 < 0 || d.param1 >= n || d.param2 < 0 || d.param2 >= n) { return false; }
            break;
        case AIML_TD_LIST: case AIML_TD_BUFFER: case AIML_TD_PTR_STRUCT: case AIML_TD_MODEL:
        case AIML_TD_LIST_PTR: case AIML_TD_MAP_PTR: case AIML_TD_BUFFER_PTR:
            if (d.param1 < 0 || d.param1 >= n) { return false; }
            break;
        case AIML_TD_UNION_CASE:
            if (d.param2 < 0 || d.param2 >= n) { return false; }
            break;
        default: break;
        }
    }
    return n > 0;
}

// Slot size of a kind that is stored by value, 0 for all others.
int32_t scalar_size(const AimlTypeNode& n) {
    switch (n.kind) {
    case AIML_TD_I8:       return 1;
    case AIML_TD_I16:      return 2;
    case AIML_TD_I32:      return 4;
    case AIML_TD_I64:      return 8;
    case AIML_TD_RAWBYTES: return n.param1;
    default:               return 0;
    }
}

// Handles that only mean something inside the process that wrote them.
bool in_process(int32_t kind) { return kind == AIML_TD_CHAN || kind == AIML_TD_HASHMAP; }

struct Pair {
    const Layout& from;
    const Layout& to;
};

std::string field_path(const std::string& path, const std::string& name) {
    return path.empty() ? name : path + "." + name;
}

bool check(const Pair& p, int32_t si, int32_t di, const std::string& path, int32_t depth, std::string& why) {
    const AimlTypeNode& s = p.from.nodes[si];
    const AimlTypeNode& d = p.to.nodes[di];
    if (depth > kMaxNest) { why = path + " is nested too deeply"; return false; }
    if (s.kind != d.kind || scalar_size(s) != scalar_size(d)) {
        why = path + " has another type";
        return false;
    }
    switch (s.kind) {
    case AIML_TD_I8: case AIML_TD_I16: case AIML_TD_I32: case AIML_TD_I64:
        // i32, u32 and f32 share one kind
        if (p.from.meta[si].type != p.to.meta[di].type) {
            why = path + " was " + p.from.meta[si].type + " and is now " + p.to.meta[di].type;
            return false;
        }
        return true;
    case AIML_TD_STRUCT:
        for (int32_t i = 0; i < s.param1; i++) {
            const std::string& was = p.from.meta[s.param2 + i].name;
            if (i >= d.param1) { why = field_path(path, was) + " is gone"; return false; }
            const std::string& now = p.to.meta[d.param2 + i].name;
            if (was != now) {
                why = "where " + field_path(path, was) + " was, there is now " + now;
                return false;
            }
            if (!check(p, s.param2 + i, d.param2 + i, field_path(path, was), depth + 1, why)) { return false; }
        }
        for (int32_t i = s.param1; i < d.param1; i++) {
            if (in_process(p.to.nodes[d.param2 + i].kind)) {
                why = field_path(path, p.to.meta[d.param2 + i].name) + " cannot be stored";
                return false;
            }
        }
        return true;
    case AIML_TD_LIST: case AIML_TD_PTR_STRUCT: case AIML_TD_MODEL:
    case AIML_TD_LIST_PTR: case AIML_TD_MAP_PTR: case AIML_TD_BUFFER_PTR:
        return check(p, s.param1, d.param1, path, depth + 1, why);
    case AIML_TD_BUFFER:   // elements lie in the blob as plain bytes
        if (s.elem_size != d.elem_size) { why = path + " has another element type"; return false; }
        return true;
    case AIML_TD_MAP:
        return check(p, s.param1, d.param1, path, depth + 1, why)
            && check(p, s.param2, d.param2, path, depth + 1, why);
    case AIML_TD_UNION:
        for (int32_t i = 0; i < s.param1; i++) {
            const AimlTypeNode& sc = p.from.nodes[s.param2 + i];
            int32_t hit = -1;
            for (int32_t k = 0; k < d.param1; k++) {
                if (p.to.nodes[d.param2 + k].param1 == sc.param1) { hit = p.to.nodes[d.param2 + k].param2; }
            }
            if (hit < 0) { why = path + " has lost a variant"; return false; }
            if (!check(p, sc.param2, hit, path, depth + 1, why)) { return false; }
        }
        return true;
    case AIML_TD_PTR_REF:
        // the node names the type, not its layout at that time
        why = path + " refers to its own type";
        return false;
    default:
        if (in_process(s.kind)) { why = path + " cannot be stored"; return false; }
        return true;
    }
}

// Wire form of a field that the old record does not have.
void put_default(std::string& out, const Layout& to, int32_t di) {
    const AimlTypeNode& d = to.nodes[di];
    const FieldMeta&    m = to.meta[di];
    switch (d.kind) {
    case AIML_TD_I8: case AIML_TD_I16: case AIML_TD_I32: case AIML_TD_I64: case AIML_TD_RAWBYTES: {
        const size_t n = static_cast<size_t>(scalar_size(d));
        if (m.def.size() == n) { out += m.def; } else { out.append(n, '\0'); }
        break;
    }
    case AIML_TD_STRING: put_text(out, m.def); break;
    case AIML_TD_STRUCT:
        for (int32_t i = 0; i < d.param1; i++) { put_default(out, to, d.param2 + i); }
        break;
    case AIML_TD_MODEL:
        out.push_back(m.construct ? '\1' : '\0');
        if (m.construct) { put_default(out, to, d.param1); }
        break;
    case AIML_TD_LIST: case AIML_TD_MAP: case AIML_TD_BUFFER: put_u32(out, 0); break;
    // null; for a container the decoder makes an empty one of it
    case AIML_TD_PTR_STRUCT: case AIML_TD_LIST_PTR: case AIML_TD_MAP_PTR:
    case AIML_TD_BUFFER_PTR: case AIML_TD_PTR_REF: case AIML_TD_UNION:
        out.push_back('\0');
        break;
    default: break;   // not part of the wire form
    }
}

void walk(Reader& in, std::string& out, const Pair& p, int32_t si, int32_t di, int32_t depth) {
    const AimlTypeNode& s = p.from.nodes[si];
    const AimlTypeNode& d = p.to.nodes[di];
    if (depth > kMaxNest) { in.good = false; }
    if (!in.good) { return; }
    switch (s.kind) {
    case AIML_TD_I8: case AIML_TD_I16: case AIML_TD_I32: case AIML_TD_I64: case AIML_TD_RAWBYTES:
        pass(in, out, static_cast<size_t>(scalar_size(s)));
        break;
    case AIML_TD_STRING: put_text(out, in.text()); break;
    case AIML_TD_STRUCT:
        for (int32_t i = 0; i < s.param1; i++) { walk(in, out, p, s.param2 + i, d.param2 + i, depth + 1); }
        for (int32_t i = s.param1; i < d.param1; i++) { put_default(out, p.to, d.param2 + i); }
        break;
    case AIML_TD_LIST:
    case AIML_TD_MAP: {
        const uint32_t count = in.u32();
        put_u32(out, count);
        // Every element takes at least one byte: a larger count is damage.  An empty element
        // type does not occur (a type without fields has nothing to store).
        if (count > in.len - in.pos) { in.good = false; }
        for (uint32_t i = 0; i < count && in.good; i++) {
            walk(in, out, p, s.param1, d.param1, depth + 1);
            if (s.kind == AIML_TD_MAP) { walk(in, out, p, s.param2, d.param2, depth + 1); }
        }
        break;
    }
    case AIML_TD_BUFFER: {
        const uint32_t count = in.u32();
        const size_t   esz   = s.elem_size > 0 ? static_cast<size_t>(s.elem_size) : 1;
        put_u32(out, count);
        if (count > (in.len - in.pos) / esz) { in.good = false; }
        else { pass(in, out, static_cast<size_t>(count) * esz); }
        break;
    }
    case AIML_TD_PTR_STRUCT: case AIML_TD_MODEL:
    case AIML_TD_LIST_PTR: case AIML_TD_MAP_PTR: case AIML_TD_BUFFER_PTR: {
        const uint8_t marker = in.u8();
        out.push_back(static_cast<char>(marker));
        if (marker != 0) { walk(in, out, p, s.param1, d.param1, depth + 1); }
        break;
    }
    case AIML_TD_UNION: {
        const uint8_t marker = in.u8();
        out.push_back(static_cast<char>(marker));
        if (marker == 0) { break; }
        const int32_t tag = static_cast<int32_t>(in.u32());
        put_u32(out, static_cast<uint32_t>(tag));
        int32_t sv = -1;
        int32_t dv = -1;
        for (int32_t i = 0; i < s.param1; i++) {
            if (p.from.nodes[s.param2 + i].param1 == tag) { sv = p.from.nodes[s.param2 + i].param2; }
        }
        for (int32_t i = 0; i < d.param1; i++) {
            if (p.to.nodes[d.param2 + i].param1 == tag) { dv = p.to.nodes[d.param2 + i].param2; }
        }
        if (sv >= 0 && dv >= 0) { walk(in, out, p, sv, dv, depth + 1); }
        break;
    }
    default: break;   // not part of the wire form
    }
}

// Default of a field in plain struct bytes.  `out` is zeroed.
bool raw_default(const Layout& to, int32_t di, uint8_t* out) {
    const AimlTypeNode& d = to.nodes[di];
    if (d.kind == AIML_TD_STRUCT) {
        for (int32_t i = 0; i < d.param1; i++) {
            if (!raw_default(to, d.param2 + i, &out[to.nodes[d.param2 + i].offset])) { return false; }
        }
        return true;
    }
    const int32_t n = scalar_size(d);
    if (n <= 0) { return false; }
    if (to.meta[di].def.size() == static_cast<size_t>(n)) { aiml::rt::mem_copy(out, to.meta[di].def.data(), static_cast<size_t>(n)); }
    return true;
}

bool raw_walk(const Pair& p, int32_t si, int32_t di, const uint8_t* in, uint8_t* out) {
    const AimlTypeNode& s = p.from.nodes[si];
    const AimlTypeNode& d = p.to.nodes[di];
    if (s.kind == AIML_TD_STRUCT) {
        for (int32_t i = 0; i < d.param1; i++) {
            uint8_t* const at = &out[p.to.nodes[d.param2 + i].offset];
            const bool done = i < s.param1
                ? raw_walk(p, s.param2 + i, d.param2 + i, &in[p.from.nodes[s.param2 + i].offset], at)
                : raw_default(p.to, d.param2 + i, at);
            if (!done) { return false; }
        }
        return true;
    }
    const int32_t n = scalar_size(s);
    if (n <= 0) { return false; }
    aiml::rt::mem_copy(out, in, static_cast<size_t>(n));
    return true;
}

}  // namespace

bool from_compiler(const AimlTypeNode* nodes, int32_t n_nodes, const uint8_t* meta, int32_t meta_len,
                   Layout& out) {
    if (nodes == nullptr || n_nodes <= 0 || meta == nullptr || meta_len <= 0) { return false; }
    out = Layout();
    out.nodes.assign(nodes, &nodes[n_nodes]);
    out.fp = aiml_ser_schema_fingerprint(nodes, n_nodes);
    Reader in{meta, static_cast<size_t>(meta_len)};
    return read_meta(in, out.nodes.size(), out.meta) && in.pos == in.len && sound(out.nodes);
}

std::string to_bytes(const Layout& layout) {
    std::string out;
    out.push_back(layout.raw ? '\1' : '\0');
    put_u32(out, static_cast<uint32_t>(layout.nodes.size()));
    out.append(reinterpret_cast<const char*>(layout.nodes.data()), layout.nodes.size() * sizeof(AimlTypeNode));
    for (const FieldMeta& m : layout.meta) {
        put_text(out, m.name);
        put_text(out, m.type);
        out.push_back(m.construct ? '\1' : '\0');
        put_text(out, m.def);
    }
    return out;
}

bool from_bytes(const uint8_t* data, size_t len, Layout& out) {
    out = Layout();
    Reader in{data, len};
    out.raw = in.u8() != 0;
    const uint32_t n = in.u32();
    if (!in.good || n == 0 || n > (len - in.pos) / sizeof(AimlTypeNode)) { return false; }
    out.nodes.resize(n);
    const uint8_t* const at = in.take(static_cast<size_t>(n) * sizeof(AimlTypeNode));
    if (at == nullptr) { return false; }
    aiml::rt::mem_copy(out.nodes.data(), at, static_cast<size_t>(n) * sizeof(AimlTypeNode));
    if (!sound(out.nodes) || !read_meta(in, n, out.meta) || in.pos != len) { return false; }
    out.fp = aiml_ser_schema_fingerprint(out.nodes.data(), static_cast<int32_t>(n));
    return true;
}

bool compatible(const Layout& from, const Layout& to, std::string& why) {
    return check(Pair{from, to}, 0, 0, "", 0, why);
}

std::string renamed(const Layout& from, const Layout& to) {
    std::string out;
    for (size_t i = 0; i < from.meta.size() && i < to.meta.size(); i++) {
        const FieldMeta& a = from.meta[i];
        const FieldMeta& b = to.meta[i];
        const bool scalar = from.nodes[i].kind <= AIML_TD_I64;
        if (a.name == b.name && (!scalar || a.type == b.type)) { continue; }
        if (!out.empty()) { out += ", "; }
        out += a.name + " (" + a.type + ") is now " + b.name + " (" + b.type + ")";
    }
    return out;
}

uint32_t blob_fingerprint(const char* blob) {
    uint32_t len = 0;
    uint32_t magic = 0;
    uint32_t fp = 0;
    aiml::rt::mem_copy(&len, blob, 4);
    if (len < 8 || len > 0x7FFFFFFFU) { return 0; }
    aiml::rt::mem_copy(&magic, &blob[4], 4);
    if (magic != kBlobMagic) { return 0; }
    aiml::rt::mem_copy(&fp, &blob[8], 4);
    return fp;
}

bool upgrade_blob(const char* blob, const Layout& from, const Layout& to, std::string& out) {
    uint32_t len = 0;
    aiml::rt::mem_copy(&len, blob, 4);
    Reader in{reinterpret_cast<const uint8_t*>(&blob[12]), len - 8U};
    out.clear();
    put_u32(out, 0);             // length, below
    put_u32(out, kBlobMagic);
    put_u32(out, to.fp);
    walk(in, out, Pair{from, to}, 0, 0, 0);
    if (!in.good || in.pos != in.len || out.size() - 4 > 0x7FFFFFFFU) { return false; }
    const uint32_t total = static_cast<uint32_t>(out.size() - 4);
    aiml::rt::mem_copy(out.data(), &total, 4);
    return true;
}

bool upgrade_raw(const uint8_t* data, const Layout& from, const Layout& to, std::string& out) {
    out.assign(static_cast<size_t>(to.size()), '\0');
    return raw_walk(Pair{from, to}, 0, 0, data, reinterpret_cast<uint8_t*>(out.data()));
}

bool extend_raw(const uint8_t* data, size_t len, const Layout& to, std::string& out) {
    out.assign(static_cast<size_t>(to.size()), '\0');
    uint8_t* const at = reinterpret_cast<uint8_t*>(out.data());
    if (!raw_default(to, 0, at)) { return false; }
    const AimlTypeNode& root = to.nodes[0];
    for (int32_t i = 0; i < root.param1; i++) {
        const AimlTypeNode& f = to.nodes[root.param2 + i];
        const int32_t size = f.kind == AIML_TD_STRUCT ? f.elem_size : scalar_size(f);
        const size_t  off  = static_cast<size_t>(f.offset);
        if (off + static_cast<size_t>(size) <= len) { aiml::rt::mem_copy(&at[off], &data[off], static_cast<size_t>(size)); }
    }
    return true;
}

}  // namespace aiml::layout
