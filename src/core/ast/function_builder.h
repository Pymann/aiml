#pragma once
#include <stdint.h>
#include <memory>
#include <string>
#include <vector>
#include <stack>
#include "../ast_nodes.h"

namespace AIML {
namespace AST {

class Builder;
class StateHandler;

class FunctionBuilder : public StateHandler {
    std::unique_ptr<FunctionDecl> func;
    int32_t capturedLine = -1;
    int32_t capturedColumn = -1;  // spec/49 F49-100
    std::string currentKey;
    bool expectingKey = false;
    bool expectingValue = false;
    int32_t mapDepth = 0;  // tracks nested map depth; 1 = outer function map
    // spec/61 §3.2: object-form `return: { type: T, lifetime: producer }` — a nested map after
    // the `return` key. `producer` marks the function as returning an owned value (return-
    // ownership: the caller owns + drops it). Parsed like ArgsBuilder's per-param modifier map.
    bool inReturnMap = false;
    std::string returnMapKey;
    bool returnMapExpectKey = true;
public:
    FunctionBuilder(Builder* b) : StateHandler(b), capturedLine(b->currentLine), capturedColumn(b->currentColumn) {
        func = std::make_unique<FunctionDecl>();
    }
    bool OnMapStart() override;
    bool OnMapEnd() override;
    bool OnScalar(const std::string& value, const std::string& tag) override;
    bool OnSequenceStart() override;
    void receiveChildNode(std::unique_ptr<Node> node) override;
    std::unique_ptr<Node> finish() override;
};

} // namespace AST
} // namespace AIML
