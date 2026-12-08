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

class ClassBuilder : public StateHandler {
    std::unique_ptr<ClassDecl> classNode;
    std::string currentKey;
    bool expectingKey = false;
    bool insideMembers = false;
    bool insideMethods = false;
    bool insideModels = false;
    bool insideImplements = false;
    bool insideRules = false;   // function-cascade `rules:` (spec/57)
    bool insideRpc = false;     // mirror `rpc: [method, …]` (spec/44_5 §7.1)
    int32_t mapDepth = 0; // Start at 0
    int32_t sequenceDepth = 0;
    int32_t memberAttrIndex = 0; // Tracks which column [name, type, default, modifiers]
    
    // State for parsing member sequence entry
    std::string currentField;
    std::string currentType;
    std::unique_ptr<Expr> currentInitValue;
    uint64_t currentVersion = 1;
    std::string currentAccess = "public";
    int32_t currentLevel = -1;                 // spec/65 F65-33; -1 = absent
    bool currentConst = false;
    bool currentVolatile = false;
    // spec/15 F15-40: a `list<T>` member only takes `[]` as a default.  A
    // filled default was silently discarded here (the ExpressionBuilder built
    // an expression that initClassContainerMembers never looks at for list fields)
    // → the field existed and was empty at runtime.  The ModelBuilder
    // had the check, the ClassBuilder did not.
    int32_t  defaultSeqDepth = 0;
    bool defaultSeqItems = false;
public:
    ClassBuilder(Builder* b) : StateHandler(b) { classNode = std::make_unique<ClassDecl>(); }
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
