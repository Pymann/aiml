#include "../../../logger.h"
#include "../../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "../ast_builder.h"
#include "control_flow_builder.h"
#include "expression_builder.h"
#include "block_builder.h"

namespace AIML {
namespace AST {

bool ControlFlowBuilder::OnMapStart() {
    bool ret_val{};
    if (!expectingKey && (currentKey == "cond" || currentKey == "condition" || type == "ret")) {
        auto exprBuilder = std::make_unique<ExpressionBuilder>(builder);
        static_cast<void>(exprBuilder->OnMapStart());
        builder->pushState(std::move(exprBuilder));
        ret_val = true;
    } else {
        expectingKey = true;
        ret_val = true; // We are inside e.g. `if: { cond: ..., then: ... }`
    }
    return ret_val;
}

bool ControlFlowBuilder::OnMapEnd() {
    builder->popState();
    return true;
}

bool ControlFlowBuilder::OnSequenceStart() {
    bool ret_val{};
    if (type == "ret") {
        builder->pushState(std::make_unique<ExpressionBuilder>(builder));
        ret_val = true;
    } else {
    
        // An array inside an if/while map is typically a block (e.g., `then: [...]`)
        if (currentKey == "then" || currentKey == "else" || currentKey == "body") {
            builder->pushState(std::make_unique<BlockBuilder>(builder));
            ret_val = true;
        } else {
    
            // Could also be an expression `cond: { eq: [...] }` but the ExpressionBuilder handles its own sequence.
            // If we reach here, maybe `cond` itself is a direct array? Push expression builder.
            auto exprBuilder = std::make_unique<ExpressionBuilder>(builder);
            if (!expectingKey && (currentKey == "cond" || currentKey == "condition")) {
                static_cast<void>(exprBuilder->OnMapStart());
            }
            builder->pushState(std::move(exprBuilder));
            ret_val = true;
        }
    }
    return ret_val;
}

bool ControlFlowBuilder::OnScalar(const std::string& value, const std::string& tag) {
    if (expectingKey) {
        currentKey = value;
        expectingKey = false;
        return true;
    }
    
    // We are expecting a value for `cond:` or `ret:`
    // Example: `ret: 1` or `cond: true`
    if (!expectingKey) {
        if (currentKey == "cond" || currentKey == "condition" || type == "ret") {
             if (tag == "!") {
                 if (value.find("${") != std::string::npos) { condition = parseInterpolatedString(value); }
                 else { condition = std::make_unique<LiteralExpr>(value, "string"); }
             } else if (value == "true" || value == "false" || aiml::ascii_isdigit(static_cast<unsigned char>(value[0])) != 0 || (value.length() > 0 && value[0] == '-')) {
                 condition = std::make_unique<LiteralExpr>(value, "unknown");
             } else {
                 condition = std::make_unique<VariableExpr>(value);
             }
        }
        expectingKey = true;
        return true;
    }
    return false;
}

bool ControlFlowBuilder::OnSequenceEnd() {
    // After the condition array [cond, guard] ends, restore key-reading state so
    // subsequent map keys ("then", "body", "else") are correctly identified.
    expectingKey = true;
    return true;
}

void ControlFlowBuilder::receiveChildNode(std::unique_ptr<Node> node) {
    if (auto e = dynamic_cast<Expr*>(node.get()); e != nullptr) {
        e = dynamic_cast<Expr*>(node.release());
        if (type == "ret") {
            condition = std::unique_ptr<Expr>(e);
        } else if (currentKey == "cond" || currentKey == "condition" || currentKey.empty()) {
            // currentKey.empty() handles the array form: if: [condition, true]
            condition = std::unique_ptr<Expr>(e);
        } else {
            // No other case.
        }
    } else if (auto b = dynamic_cast<BlockStmt*>(node.get()); b != nullptr) {
        b = dynamic_cast<BlockStmt*>(node.release());
        if (currentKey == "then") { thenBranch = std::unique_ptr<BlockStmt>(b); }
        else if (currentKey == "else") { elseBranch = std::unique_ptr<BlockStmt>(b); }
        else if (currentKey == "body") { body = std::unique_ptr<BlockStmt>(b); } else {
            // No other case.
        }
    } else {
        // No other case.
    }
    expectingKey = true; // Prepare for next key
}

std::unique_ptr<Node> ControlFlowBuilder::finish() {
    if (type == "if") {
        auto ifStmt = std::make_unique<IfStmt>();
        ifStmt->condition = std::move(condition);
        ifStmt->thenBranch = std::move(thenBranch);
        ifStmt->elseBranch = std::move(elseBranch);
        ifStmt->sourceLine = capturedLine;
        ifStmt->sourceColumn = capturedColumn;
        return ifStmt;
    } else if (type == "while") {
        auto whileStmt = std::make_unique<WhileStmt>();
        whileStmt->condition = std::move(condition);
        whileStmt->body = std::move(body);
        whileStmt->sourceLine = capturedLine;
        whileStmt->sourceColumn = capturedColumn;
        return whileStmt;
    } else if (type == "ret") {
        auto retStmt = std::make_unique<RetStmt>();
        retStmt->value = std::move(condition);
        retStmt->sourceLine = capturedLine;
        retStmt->sourceColumn = capturedColumn;
        return retStmt;
    } else {
        // No other case.
    }
    return nullptr;
}

} // namespace AST
} // namespace AIML
