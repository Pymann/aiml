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

class ControlFlowBuilder : public StateHandler {
    std::string type;
    int32_t capturedLine = -1;
    int32_t capturedColumn = -1;  // spec/49 F49-100
    std::unique_ptr<Expr> condition;
    std::unique_ptr<BlockStmt> thenBranch;
    std::unique_ptr<BlockStmt> elseBranch; 
    std::unique_ptr<BlockStmt> body;
    
    std::string currentKey;
    bool expectingKey = false;
    // The short form `if: [cond, true]` / `while: [cond]` (spec/05): inside that list,
    // element 0 is the condition (a scalar or a map), the rest is the placeholder.
    bool inCondList = false;
    int32_t condListIndex = 0;
    bool condListError = false;
    std::unique_ptr<Expr> scalarExpr(const std::string& value, const std::string& tag) const;
public:
    ControlFlowBuilder(Builder* b, std::string t) : StateHandler(b), type(t), capturedLine(b->currentLine), capturedColumn(b->currentColumn) {}
    bool OnMapStart() override;
    bool OnMapEnd() override;
    bool OnScalar(const std::string& value, const std::string& tag) override;
    bool OnSequenceStart() override;
    bool OnSequenceEnd() override;
    void receiveChildNode(std::unique_ptr<Node> node) override;
    std::unique_ptr<Node> finish() override;
};

} // namespace AST
} // namespace AIML
