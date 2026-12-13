#include "../clearance.h"
#include "../../../logger.h"
#include "../ast_builder.h"
#include "union_builder.h"

namespace AIML {
namespace AST {

UnionBuilder::UnionBuilder(Builder* b)
    : StateHandler(b), capturedLine(b->currentLine), capturedColumn(b->currentColumn) {
    unionNode = std::make_unique<UnionDecl>();
}

bool UnionBuilder::OnMapStart() {
    if (mapDepth++ == 0) { expectingKey = true; }
    return true;
}

bool UnionBuilder::OnMapEnd() {
    if (--mapDepth <= 0) { builder->popState(); }
    return true;
}

bool UnionBuilder::OnScalar(const std::string& value, const std::string& tag) {
    static_cast<void>(tag);
    if (insideTypes) {
        if (!value.empty()) { unionNode->types.push_back(value); }
        return true;
    }
    if (expectingKey) {
        currentKey = value;
        expectingKey = false;
        return true;
    }
    if (currentKey == "name") {
        unionNode->name = value;
    } else if (currentKey == "type_enum") {
        unionNode->typeEnum = value;
    } else if (currentKey == "level") {   // spec/65 F65-19
        int32_t parsed = aiml::clearance::kAbsent;
        if (aiml::clearance::parseLevel(value, "union " + unionNode->name, parsed)) {
            unionNode->level = parsed;
        }
    } else {
        // Unknown key — ignore for forward compatibility; the whole-build pass
        // validates the required shape (name + type_enum + types).
    }
    expectingKey = true;
    return true;
}

bool UnionBuilder::OnSequenceStart() {
    if (currentKey == "types") {
        insideTypes = true;
        currentKey = "";
    }
    return true;
}

bool UnionBuilder::OnSequenceEnd() {
    if (insideTypes) {
        insideTypes = false;
        expectingKey = true;
    }
    return true;
}

std::unique_ptr<Node> UnionBuilder::finish() {
    unionNode->sourceLine = capturedLine;
    unionNode->sourceColumn = capturedColumn;
    return std::move(unionNode);
}

} // namespace AST
} // namespace AIML
