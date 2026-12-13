#pragma once
#include <stdint.h>
#include <memory>
#include <string>
#include <vector>
#include "../ast_nodes.h"

namespace AIML {
namespace AST {

class Builder;
class StateHandler;

/// Parses a top-level `- union:` block (spec/78).  Form:
///
///     - union: { name: Shape, type_enum: ShapeKind, types: [Circle, Square] }
///
/// `type_enum` is mandatory — a union declared without it is a static error
/// raised later in the whole-build pass (F78-2); the builder records whatever is
/// present and lets the compiler diagnose the omission with a located message.
class UnionBuilder : public StateHandler {
    std::unique_ptr<UnionDecl> unionNode;
    std::string currentKey;
    bool expectingKey = false;
    bool insideTypes = false;
    int32_t mapDepth = 0;
    int32_t capturedLine = -1;
    int32_t capturedColumn = -1;
public:
    UnionBuilder(Builder* b);
    bool OnMapStart() override;
    bool OnMapEnd() override;
    bool OnScalar(const std::string& value, const std::string& tag) override;
    bool OnSequenceStart() override;
    bool OnSequenceEnd() override;
    std::unique_ptr<Node> finish() override;
};

} // namespace AST
} // namespace AIML
