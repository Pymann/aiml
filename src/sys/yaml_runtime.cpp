#include "yaml_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"

#include <yaml-cpp/yaml.h>

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
enum class YamlKind : int32_t { kYamlNull, kYamlScalar, kYamlSequence, kYamlMapping };
struct YamlDocument;
struct YamlNode { YamlDocument* document; YAML::Node value; };
struct YamlDocument {
    bool active = true;
    YAML::Node root;
    std::string error;
    std::vector<std::unique_ptr<YamlNode>> nodes;
};

static char* copyString(const std::string& value) {
    return aiml_str_ndup(value.c_str(), value.size());
}
// spec/60 §3/§8: live-handle registry — yaml.free really releases a document (spec/61 Class 4),
// and a use of a freed/invalid handle is diagnosed instead of dereferencing freed memory.
static std::mutex g_yamlMtx;
static std::unordered_set<const void*> g_liveDocs;
static std::unordered_set<const void*> g_liveNodes;
static void invalidHandle(const char* what, const void* raw) {
    aiml::rt::file_print(stderr, "[aiml] yaml: invalid or freed %s handle %p\n", what, raw);
}
static YamlDocument* asDocument(void* raw) {
    YamlDocument* ret_val{};
    if (raw == nullptr) {
        ret_val = nullptr;
    } else {
        std::lock_guard<std::mutex> lk(g_yamlMtx);
        if (g_liveDocs.count(raw) == 0) {
            invalidHandle("yaml_doc", raw);
            ret_val = nullptr;
        } else {
            ret_val = static_cast<YamlDocument*>(raw);
        }
    }
    return ret_val;
}
static YamlNode* asNode(void* raw) {
    YamlNode* ret_val{};
    if (raw == nullptr) {
        ret_val = nullptr;
    } else {
        std::lock_guard<std::mutex> lk(g_yamlMtx);
        if (g_liveNodes.count(raw) == 0) {
            invalidHandle("yaml_node", raw);
            ret_val = nullptr;
        } else {
            ret_val = static_cast<YamlNode*>(raw);
        }
    }
    return ret_val;
}
static void* makeNode(YamlDocument* document, const YAML::Node& value) {
    void* ret_val = nullptr;
    if (document != nullptr && document->active && value.IsDefined()) {
        auto node = std::make_unique<YamlNode>();
        node->document = document;
        node->value = value;
        void* const raw = node.get();
        document->nodes.push_back(std::move(node));
        std::lock_guard<std::mutex> lk(g_yamlMtx);
        g_liveNodes.insert(raw);
        ret_val = raw;
    }
    return ret_val;
}
static int32_t kindOf(const YAML::Node& node) {
    int32_t ret_val{};
    if (!node.IsDefined() || node.IsNull()) {
        ret_val = static_cast<int32_t>(YamlKind::kYamlNull);
    } else {
        if (node.IsScalar()) {
            ret_val = static_cast<int32_t>(YamlKind::kYamlScalar);
        } else {
            if (node.IsSequence()) {
                ret_val = static_cast<int32_t>(YamlKind::kYamlSequence);
            } else {
                ret_val = static_cast<int32_t>(node.IsMap() ? YamlKind::kYamlMapping : YamlKind::kYamlNull);
            }
        }
    }
    return ret_val;
}
static bool validIndex(int32_t index, size_t size) {
    return index >= 0 && static_cast<size_t>(index) < size;
}
static YAML::const_iterator entryAt(const YAML::Node& node, int32_t index) {
    auto entry = node.begin();
    for (int32_t current = 0; current < index; ++current) { ++entry; }
    return entry;
}
static YamlDocument* parseDocument(const char* source, bool fromFile) {
    auto* document = new YamlDocument();
    try {
        document->root = fromFile ? YAML::LoadFile(source != nullptr ? source : "")
                                  : YAML::Load(source != nullptr ? source : "");
    } catch (const YAML::Exception& error) {
        document->root = YAML::Node();
        document->error = error.what();
    } catch (const std::exception& error) {
        document->root = YAML::Node();
        document->error = error.what();
    }
    std::lock_guard<std::mutex> lk(g_yamlMtx);
    g_liveDocs.insert(document);
    return document;
}
} // namespace

extern "C" void* aiml_yaml_parse(const char* source) { return parseDocument(source, false); }
extern "C" void* aiml_yaml_parse_file(const char* path) { return parseDocument(path, true); }
extern "C" char* aiml_yaml_error(void* raw) {
    auto* const document = asDocument(raw);
    return copyString(document != nullptr && document->active ? document->error : "");
}
extern "C" void aiml_yaml_free(void* raw) {
    auto* const document = asDocument(raw);
    if (document == nullptr) { return; }
    {
        std::lock_guard<std::mutex> lk(g_yamlMtx);
        for (auto& n : document->nodes) { g_liveNodes.erase(n.get()); }
        g_liveDocs.erase(document);
    }
    delete document;
}
extern "C" void* aiml_yaml_root(void* raw) {
    auto* const document = asDocument(raw);
    return document != nullptr && document->active && document->error.empty()
        ? makeNode(document, document->root) : nullptr;
}
extern "C" int32_t aiml_yaml_kind(void* raw) {
    auto* const node = asNode(raw); return node != nullptr ? kindOf(node->value) : static_cast<int32_t>(YamlKind::kYamlNull);
}
extern "C" int32_t aiml_yaml_size(void* raw) {
    auto* const node = asNode(raw);
    return node != nullptr && (node->value.IsSequence() || node->value.IsMap())
        ? static_cast<int32_t>(node->value.size()) : 0;
}
extern "C" char* aiml_yaml_scalar(void* raw) {
    auto* const node = asNode(raw);
    return copyString(node != nullptr && node->value.IsScalar() ? node->value.Scalar() : "");
}
extern "C" int32_t aiml_yaml_line(void* raw) {
    auto* const node = asNode(raw); if (node == nullptr) { return 0; }
    YAML::Mark mark = node->value.Mark(); return mark.is_null() ? 0 : mark.line + 1;
}
extern "C" int32_t aiml_yaml_column(void* raw) {
    auto* const node = asNode(raw); if (node == nullptr) { return 0; }
    YAML::Mark mark = node->value.Mark(); return mark.is_null() ? 0 : mark.column + 1;
}
extern "C" char* aiml_yaml_dump(void* raw) {
    auto* const node = asNode(raw); if (node == nullptr) { return copyString(""); }
    try { return copyString(YAML::Dump(node->value)); }
    catch (const YAML::Exception&) { return copyString(""); }
}
extern "C" void* aiml_yaml_item(void* raw, int32_t index) {
    auto* const node = asNode(raw);
    if (node == nullptr || !node->value.IsSequence() || !validIndex(index, node->value.size())) { return nullptr; }
    return makeNode(node->document, node->value[static_cast<size_t>(index)]);
}
extern "C" char* aiml_yaml_key(void* raw, int32_t index) {
    auto* const node = asNode(raw);
    if (node == nullptr || !node->value.IsMap() || !validIndex(index, node->value.size())) { return copyString(""); }
    auto entry = entryAt(node->value, index);
    return entry->first.IsScalar() ? copyString(entry->first.Scalar()) : copyString("");
}
extern "C" void* aiml_yaml_value(void* raw, int32_t index) {
    auto* const node = asNode(raw);
    if (node == nullptr || !node->value.IsMap() || !validIndex(index, node->value.size())) { return nullptr; }
    return makeNode(node->document, entryAt(node->value, index)->second);
}
extern "C" void* aiml_yaml_get(void* raw, const char* key) {
    auto* const node = asNode(raw); if (node == nullptr || !node->value.IsMap() || key == nullptr) { return nullptr; }
    for (auto entry : node->value) {
        if (entry.first.IsScalar() && entry.first.Scalar() == key) {
            return makeNode(node->document, entry.second);
        }
    }
    return nullptr;
}

