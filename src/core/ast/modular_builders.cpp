#include "../../../logger.h"
#include "../ast_builder.h"
#include "namespace_builder.h"
#include "import_builder.h"
#include "config_builder.h"

namespace AIML {
namespace AST {

bool NamespaceBuilder::OnScalar(const std::string& value, const std::string& tag) {
    if (nsNode->name.empty()) { nsNode->name = value; }
    return true;
}
std::unique_ptr<Node> NamespaceBuilder::finish() { return std::move(nsNode); }

bool ImportBuilder::OnScalar(const std::string& value, const std::string& tag) {
    if (importNode->path.empty()) { importNode->path = value; }
    return true;
}
std::unique_ptr<Node> ImportBuilder::finish() { return std::move(importNode); }

bool ConfigBuilder::OnMapStart() {
    expectingKey = true;
    return true;
}
bool ConfigBuilder::OnMapEnd() {
    bool ret_val{};
    if (insideConfig) {
        insideConfig = false;
        ret_val = true;
    } else {
        builder->popState();
        ret_val = true;
    }
    return ret_val;
}
bool ConfigBuilder::OnScalar(const std::string& value, const std::string& tag) {
    bool ret_val{};
    if (expectingKey) {
        currentKey = value;
        expectingKey = false;
        if (currentKey == "config" && !insideConfig) {
             insideConfig = true; // The value is a map, so next event is MapStart
             expectingKey = true;
        }
        ret_val = true;
    } else {
        if (insideConfig) {
            if (currentKey == "entrypoint") { configNode->entryPoint = value; }
            else if (currentKey == "stack_size") { configNode->stackSize = std::stoull(value); }
            else if (currentKey == "heap_size") { configNode->heapSize = std::stoull(value); }
            else if (currentKey == "target") { configNode->target = value; }
            else if (currentKey == "version") { configNode->version = value; } else {
                // No other case.
            }
            expectingKey = true;
        }
        ret_val = true;
    }
    return ret_val;
}
std::unique_ptr<Node> ConfigBuilder::finish() { return std::move(configNode); }

} // namespace AST
} // namespace AIML
