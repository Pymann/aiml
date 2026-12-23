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

class ModelBuilder : public StateHandler {
    std::unique_ptr<ModelDecl> modelNode;
    std::string currentKey;
    bool expectingKey = false;
    bool insideFields = false;
    bool insideSync   = false;
    bool insideRpc    = false;
    int32_t mapDepth = 0; // Start at 0

    // State for parsing member sequence entry
    std::string currentField;
    std::string currentType;
    int32_t memberAttrIndex = 0; // [name, type, default, {modifiers}]
    std::unique_ptr<Expr> currentInitValue;
    std::string currentAccess = "public";
    // A `[..]` default in the value position (`[tags, list<string>, []]`): its events
    // belong to the default, not to the field list.  Only the empty list is accepted.
    int32_t  defaultSeqDepth = 0;
    bool defaultSeqItems = false;

    // State for parsing the 4th-position modifier dict (db_indexed etc.)
    bool insideModifier = false;
    bool modifierExpectingKey = true;
    std::string modifierKey;
    // Captured modifier values applied to StructMember in OnSequenceEnd.
    bool curDbIndexed = false;
    std::string curDbIndexedMode;
    bool curDbIndexedUnique = false;
    bool curDbIndexedSkipEmpty = false;
    int32_t  curLevel = -1;            // spec/65 F65-33: Mitglieds-Level; -1 = absent
    uint64_t curVersion = 1;           // spec/31 §7: { version: N } of a field
    std::string curAlias;          // spec/15: externer Feldname (Serialisierung)
public:
    ModelBuilder(Builder* b) : StateHandler(b) { modelNode = std::make_unique<ModelDecl>(); }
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
