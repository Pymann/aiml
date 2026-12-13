#include "json_read_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"

#include "../core/yyjson_third_party.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
// spec/76 §1.3: the aiml kind codes a `json` node reports (ctx.enums["json"]).
enum class JsonKind : int32_t {
    kJsonNull = 0, kJsonBool = 1, kJsonInt = 2, kJsonFloat = 3,
    kJsonString = 4, kJsonArray = 5, kJsonObject = 6
};

struct JsonDocument;
struct JsonNode { JsonDocument* document; yyjson_val* value; };
struct JsonDocument {
    bool active = true;
    yyjson_doc* doc = nullptr;   // owns the parsed value arena
    yyjson_val* root = nullptr;  // borrowed into doc
    std::string error;
    std::vector<std::unique_ptr<JsonNode>> nodes;
};

static char* copyString(const std::string& value) {
    return aiml_str_ndup(value.c_str(), value.size());
}

// spec/60 §3/§8 (mirrored for json): live-handle registry — json.free really releases a
// document (spec/61 Class 4), and a use of a freed/invalid handle is diagnosed instead of
// dereferencing freed memory.
static std::mutex g_jsonMtx;
static std::unordered_set<const void*> g_liveDocs;
static std::unordered_set<const void*> g_liveNodes;
static void invalidHandle(const char* what, const void* raw) {
    aiml::rt::err_print("[aiml] json: invalid or freed %s handle %p\n", what, raw);
}
static JsonDocument* asDocument(void* raw) {
    JsonDocument* ret_val{};
    if (raw == nullptr) {
        ret_val = nullptr;
    } else {
        std::lock_guard<std::mutex> lk(g_jsonMtx);
        if (g_liveDocs.count(raw) == 0) {
            invalidHandle("json_doc", raw);
            ret_val = nullptr;
        } else {
            ret_val = static_cast<JsonDocument*>(raw);
        }
    }
    return ret_val;
}
static JsonNode* asNode(void* raw) {
    JsonNode* ret_val{};
    if (raw == nullptr) {
        ret_val = nullptr;
    } else {
        std::lock_guard<std::mutex> lk(g_jsonMtx);
        if (g_liveNodes.count(raw) == 0) {
            invalidHandle("json_node", raw);
            ret_val = nullptr;
        } else {
            ret_val = static_cast<JsonNode*>(raw);
        }
    }
    return ret_val;
}
static void* makeNode(JsonDocument* document, yyjson_val* value) {
    void* ret_val = nullptr;
    if (document != nullptr && document->active && value != nullptr) {
        auto node = std::make_unique<JsonNode>();
        node->document = document;
        node->value = value;
        void* const raw = node.get();
        document->nodes.push_back(std::move(node));
        std::lock_guard<std::mutex> lk(g_jsonMtx);
        g_liveNodes.insert(raw);
        ret_val = raw;
    }
    return ret_val;
}
static int32_t kindOf(yyjson_val* value) {
    int32_t ret_val = static_cast<int32_t>(JsonKind::kJsonNull);
    if (value == nullptr || yyjson_is_null(value)) {
        ret_val = static_cast<int32_t>(JsonKind::kJsonNull);
    } else if (yyjson_is_bool(value)) {
        ret_val = static_cast<int32_t>(JsonKind::kJsonBool);
    } else if (yyjson_is_int(value)) {
        ret_val = static_cast<int32_t>(JsonKind::kJsonInt);
    } else if (yyjson_is_real(value)) {
        ret_val = static_cast<int32_t>(JsonKind::kJsonFloat);
    } else if (yyjson_is_str(value)) {
        ret_val = static_cast<int32_t>(JsonKind::kJsonString);
    } else if (yyjson_is_arr(value)) {
        ret_val = static_cast<int32_t>(JsonKind::kJsonArray);
    } else if (yyjson_is_obj(value)) {
        ret_val = static_cast<int32_t>(JsonKind::kJsonObject);
    } else {
        // No other case.
    }
    return ret_val;
}
static bool validIndex(int32_t index, size_t size) {
    return index >= 0 && static_cast<size_t>(index) < size;
}
// String form of a scalar node (mirrors yaml.scalar: a scalar's text, else "").
static std::string scalarText(yyjson_val* value) {
    std::string ret_val;
    if (value == nullptr) {
        ret_val = "";
    } else if (yyjson_is_str(value)) {
        const char* const s = yyjson_get_str(value);
        ret_val = s != nullptr ? std::string(s, yyjson_get_len(value)) : std::string();
    } else if (yyjson_is_bool(value)) {
        ret_val = yyjson_get_bool(value) ? "true" : "false";
    } else if (yyjson_is_int(value)) {
        ret_val = yyjson_is_sint(value) ? std::to_string(yyjson_get_sint(value))
                                        : std::to_string(yyjson_get_uint(value));
    } else if (yyjson_is_real(value)) {
        ret_val = std::to_string(yyjson_get_real(value));
    } else {
        ret_val = "";
    }
    return ret_val;
}
static JsonDocument* parseDocument(const char* source, bool fromFile) {
    auto* document = new JsonDocument();
    yyjson_read_err err;
    std::memset(&err, 0, sizeof(err));
    if (fromFile) {
        document->doc = yyjson_read_file(source != nullptr ? source : "", 0, nullptr, &err);
    } else {
        const char* const text = source != nullptr ? source : "";
        document->doc = yyjson_read_opts(const_cast<char*>(text), std::strlen(text), 0, nullptr, &err);
    }
    if (document->doc == nullptr) {
        document->root = nullptr;
        document->error = err.msg != nullptr ? err.msg : "json parse error";
    } else {
        document->root = yyjson_doc_get_root(document->doc);
    }
    std::lock_guard<std::mutex> lk(g_jsonMtx);
    g_liveDocs.insert(document);
    return document;
}
} // namespace

extern "C" void* aiml_json_parse(const char* source) { return parseDocument(source, false); }
extern "C" void* aiml_json_parse_file(const char* path) { return parseDocument(path, true); }
extern "C" char* aiml_json_error(void* raw) {
    auto* const document = asDocument(raw);
    return copyString(document != nullptr && document->active ? document->error : "");
}
extern "C" void aiml_json_free(void* raw) {
    auto* const document = asDocument(raw);
    if (document == nullptr) { return; }
    {
        std::lock_guard<std::mutex> lk(g_jsonMtx);
        for (auto& n : document->nodes) { g_liveNodes.erase(n.get()); }
        g_liveDocs.erase(document);
    }
    if (document->doc != nullptr) { yyjson_doc_free(document->doc); }
    delete document;
}
extern "C" void* aiml_json_root(void* raw) {
    auto* const document = asDocument(raw);
    return document != nullptr && document->active && document->error.empty()
        ? makeNode(document, document->root) : nullptr;
}
extern "C" int32_t aiml_json_kind(void* raw) {
    auto* const node = asNode(raw);
    return node != nullptr ? kindOf(node->value) : static_cast<int32_t>(JsonKind::kJsonNull);
}
extern "C" int32_t aiml_json_size(void* raw) {
    auto* const node = asNode(raw);
    if (node == nullptr) { return 0; }
    if (yyjson_is_arr(node->value)) { return static_cast<int32_t>(yyjson_arr_size(node->value)); }
    if (yyjson_is_obj(node->value)) { return static_cast<int32_t>(yyjson_obj_size(node->value)); }
    return 0;
}
extern "C" char* aiml_json_scalar(void* raw) {
    auto* const node = asNode(raw);
    return copyString(node != nullptr ? scalarText(node->value) : "");
}
extern "C" char* aiml_json_dump(void* raw) {
    auto* const node = asNode(raw);
    if (node == nullptr || node->value == nullptr) { return copyString(""); }
    size_t len = 0;
    char* const out = yyjson_val_write(node->value, 0, &len);
    if (out == nullptr) { return copyString(""); }
    char* const owned = aiml_str_ndup(out, len);
    std::free(out);
    return owned;
}
extern "C" void* aiml_json_item(void* raw, int32_t index) {
    auto* const node = asNode(raw);
    if (node == nullptr || !yyjson_is_arr(node->value)
        || !validIndex(index, yyjson_arr_size(node->value))) { return nullptr; }
    return makeNode(node->document, yyjson_arr_get(node->value, static_cast<size_t>(index)));
}
extern "C" char* aiml_json_key(void* raw, int32_t index) {
    auto* const node = asNode(raw);
    if (node == nullptr || !yyjson_is_obj(node->value)
        || !validIndex(index, yyjson_obj_size(node->value))) { return copyString(""); }
    yyjson_obj_iter iter;
    yyjson_obj_iter_init(node->value, &iter);
    yyjson_val* key = nullptr;
    for (int32_t current = 0; current <= index; ++current) { key = yyjson_obj_iter_next(&iter); }
    if (key == nullptr || !yyjson_is_str(key)) { return copyString(""); }
    const char* const s = yyjson_get_str(key);
    return copyString(s != nullptr ? std::string(s, yyjson_get_len(key)) : std::string());
}
extern "C" void* aiml_json_value(void* raw, int32_t index) {
    auto* const node = asNode(raw);
    if (node == nullptr || !yyjson_is_obj(node->value)
        || !validIndex(index, yyjson_obj_size(node->value))) { return nullptr; }
    yyjson_obj_iter iter;
    yyjson_obj_iter_init(node->value, &iter);
    yyjson_val* key = nullptr;
    for (int32_t current = 0; current <= index; ++current) { key = yyjson_obj_iter_next(&iter); }
    if (key == nullptr) { return nullptr; }
    return makeNode(node->document, yyjson_obj_iter_get_val(key));
}
extern "C" void* aiml_json_get(void* raw, const char* key) {
    auto* const node = asNode(raw);
    if (node == nullptr || !yyjson_is_obj(node->value) || key == nullptr) { return nullptr; }
    yyjson_val* const found = yyjson_obj_get(node->value, key);
    return found != nullptr ? makeNode(node->document, found) : nullptr;
}
extern "C" int64_t aiml_json_as_int(void* raw) {
    auto* const node = asNode(raw);
    if (node == nullptr) { return 0; }
    if (yyjson_is_sint(node->value)) { return yyjson_get_sint(node->value); }
    if (yyjson_is_uint(node->value)) { return static_cast<int64_t>(yyjson_get_uint(node->value)); }
    if (yyjson_is_real(node->value)) { return static_cast<int64_t>(yyjson_get_real(node->value)); }
    if (yyjson_is_bool(node->value)) { return yyjson_get_bool(node->value) ? 1 : 0; }
    return 0;
}
extern "C" float64_t aiml_json_as_float(void* raw) {
    auto* const node = asNode(raw);
    if (node == nullptr) { return 0.0; }
    if (yyjson_is_real(node->value)) { return yyjson_get_real(node->value); }
    if (yyjson_is_sint(node->value)) { return static_cast<double>(yyjson_get_sint(node->value)); }
    if (yyjson_is_uint(node->value)) { return static_cast<double>(yyjson_get_uint(node->value)); }
    return 0.0;
}
extern "C" int32_t aiml_json_as_bool(void* raw) {
    auto* const node = asNode(raw);
    if (node == nullptr) { return 0; }
    if (yyjson_is_bool(node->value)) { return yyjson_get_bool(node->value) ? 1 : 0; }
    return 0;
}
