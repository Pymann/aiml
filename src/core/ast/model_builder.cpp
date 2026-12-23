#include "../clearance.h"
#include "../../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "../../../logger.h"
#include "../ast_builder.h"
#include "model_builder.h"
#include "expression_builder.h"

namespace AIML {
namespace AST {

bool ModelBuilder::OnMapStart() {
    // A map INSIDE the default literal is an element, not an expression of its own.
    bool ret_val{};
    if (defaultSeqDepth > 0) {
        defaultSeqItems = true;
        ret_val = true;
    } else {
        if (insideFields && memberAttrIndex == 2) {
            auto exprBuilder = std::make_unique<ExpressionBuilder>(builder);
            static_cast<void>(exprBuilder->OnMapStart());
            builder->pushState(std::move(exprBuilder));
            ret_val = true;
        } else {
            if (insideFields && memberAttrIndex == 3) {
                // 4th-position modifier dict: {db_indexed: true, unique: true, ...}.
                // Parsed inline here (flat single-level dict).
                insideModifier = true;
                modifierExpectingKey = true;
                ret_val = true;
            } else {
                if (mapDepth++ > 0) {
                    ret_val = true;
                } else {
                    expectingKey = true;
                    ret_val = true;
                }
            }
        }
    }
    return ret_val;
}

bool ModelBuilder::OnMapEnd() {
    bool ret_val{};
    if (insideModifier) {
        insideModifier = false;
        memberAttrIndex++;
        ret_val = true;
    } else {
        if (insideFields) {
            ret_val = true;
        } else {
            builder->popState();
            ret_val = true;
        }
    }
    return ret_val;
}

bool ModelBuilder::OnScalar(const std::string& value, const std::string& tag) {
    if (defaultSeqDepth > 0) { defaultSeqItems = true; return true; }
    if (insideModifier) {
        if (modifierExpectingKey) {
            modifierKey = value;
            modifierExpectingKey = false;
            return true;
        }
        // Apply value to the modifier slot.  Only db_indexed-family keys are
        // recognized today; unknown keys are silently ignored to allow forward
        // compatibility (other modifier families can layer on later).
        if (modifierKey == "alias") {        // spec/15: externer Name
            curAlias = value;
        } else if (modifierKey == "db_indexed") {
            if (value == "true")       { curDbIndexed = true; }
            else if (value == "lower") { curDbIndexed = true; curDbIndexedMode = "lower"; } else {
                // No other case.
            }
            // "false" leaves curDbIndexed = false (default).
        } else if (modifierKey == "unique") {
            curDbIndexedUnique = (value == "true");
        } else if (modifierKey == "level") {   // spec/65: check, do not enforce
            int32_t parsed = aiml::clearance::kAbsent;
            if (aiml::clearance::parseLevel(value, "model field " + currentField, parsed)) {
                curLevel = parsed;
            }
        } else if (modifierKey == "skip_empty") {
            curDbIndexedSkipEmpty = (value == "true");
        } else if (modifierKey == "version") {   // spec/31 §7: version the field came with
            try { curVersion = std::stoull(value); } catch (...) {
                LOG_ERROR(builder->fmtLoc() + "field '" + currentField + "': version '" + value + "' is not a number");
            }
        } else {
            // No other case.
        }
        modifierExpectingKey = true;
        return true;
    }

    if (mapDepth > 1) { return true; }

    if (expectingKey) {
        currentKey = value;
        expectingKey = false;
        return true;
    }
    
    if (currentKey == "name") { modelNode->name = value; }
    else if (currentKey == "inherits") { modelNode->parentName = value; }
    else if (currentKey == "version") {
        if (!value.empty()) {
            try { modelNode->version = std::stoull(value); } catch (...) {}
        }
    }
    else if (currentKey == "primary_key") { modelNode->primaryKey = value; }
    else if (currentKey == "level") {   // spec/65 F65-19
        int32_t parsed = aiml::clearance::kAbsent;
        if (aiml::clearance::parseLevel(value, "model " + modelNode->name, parsed)) {
            modelNode->level = parsed;
        }
    }
    else if (insideSync) {
        modelNode->syncFields.push_back(value);
        return true;
    }
    else if (insideRpc) {
        modelNode->rpcMethods.push_back(value);
        return true;
    }
    else if (insideFields) {
        if (memberAttrIndex == 0) {
            currentField = value;
            memberAttrIndex++;
            return true;
        }
        if (memberAttrIndex == 1) {
            currentType = value;
            memberAttrIndex++;
            return true;
        }
        if (memberAttrIndex == 2) {
            if (tag == "!") {
                currentInitValue = std::make_unique<LiteralExpr>(value, "string");
            } else if (value == "true" || value == "false" || (!value.empty() && (aiml::ascii_isdigit(static_cast<unsigned char>(value[0])) != 0 || value[0] == '-'))) {
                currentInitValue = std::make_unique<LiteralExpr>(value, "unknown");
            } else {
                currentInitValue = std::make_unique<VariableExpr>(value);
            }
            memberAttrIndex++;
            return true;
        }
    } else {
        // No other case.
    }

    if (!insideFields && !insideSync && !insideRpc) { expectingKey = true; }
    return true;
}

bool ModelBuilder::OnSequenceStart() {
    bool ret_val{};
    if (defaultSeqDepth > 0 || (insideFields && memberAttrIndex == 2 && !currentField.empty())) {
        // A sequence in the default literal is itself an element: `[[]]` has one
        // element and is therefore not empty, even if there is no scalar in it.
        if (defaultSeqDepth > 0) { defaultSeqItems = true; }
        ++defaultSeqDepth;               // a list literal as the field's default
        ret_val = true;
    } else {
        if (currentKey == "fields") {
            insideFields = true;
            currentKey = "";
        } else if (currentKey == "sync") {
            insideSync = true;
            currentKey = "";
        } else if (currentKey == "rpc") {
            insideRpc = true;
            currentKey = "";
        } else if (insideFields) {
            currentField = "";
            currentType = "";
            memberAttrIndex = 0;
            currentInitValue = nullptr;
            currentAccess = "public";
        } else {
            // No other case.
        }
        ret_val = true;
    }
    return ret_val;
}

bool ModelBuilder::OnSequenceEnd() {
    if (defaultSeqDepth > 0) {
        if (--defaultSeqDepth == 0) {
            // `[]` is what a list field starts as anyway; a filled default is not supported
            if (defaultSeqItems)
                LOG_ERROR(builder->fmtLoc() + "field '" + currentField + "' of model '" +
                          modelNode->name + "' has a non-empty list default — a list<T> field "
                          "only takes `[]` (the empty list it gets anyway); fill the list in "
                          "code (spec/15 F15-40)");
            defaultSeqItems = false;
            memberAttrIndex++;
        }
        return true;
    }
    if (insideSync) {
        insideSync = false;
        expectingKey = true;
        return true;
    }
    if (insideRpc) {
        insideRpc = false;
        expectingKey = true;
        return true;
    }
    if (insideFields) {
        if (!currentField.empty() && !currentType.empty()) {
            StructMember m; m.name = currentField; m.type = currentType;
            m.initialValue = std::move(currentInitValue);
            m.access = currentAccess;
            // AionDB db_indexed modifier captured from optional 4th-position dict.
            m.db_indexed            = curDbIndexed;
            m.db_indexed_mode       = curDbIndexedMode;
            m.db_indexed_unique     = curDbIndexedUnique;
            m.db_indexed_skip_empty = curDbIndexedSkipEmpty;
            m.level                 = curLevel;
            m.version               = curVersion;
            m.alias                 = curAlias;
            modelNode->fields.push_back(std::move(m));
            currentField = ""; currentType = "";
            memberAttrIndex = 0;
            currentAccess = "public";
            curDbIndexed = false; curDbIndexedMode.clear();
            curDbIndexedUnique = false; curDbIndexedSkipEmpty = false;
            curLevel = -1;   // spec/65: do not inherit to the next field
            curVersion = 1;
            curAlias.clear();  // spec/15: an alias applies to exactly one field
            return true;
        } else {
            insideFields = false;
            expectingKey = true;
        }
    }
    return true;
}

void ModelBuilder::receiveChildNode(std::unique_ptr<Node> node) {
    if (insideFields && memberAttrIndex == 2) {
        if (auto* e = dynamic_cast<Expr*>(node.get()); e != nullptr) {
            currentInitValue = std::unique_ptr<Expr>(e);
            node.release();
            memberAttrIndex++;
        }
    }
}
std::unique_ptr<Node> ModelBuilder::finish() { return std::move(modelNode); }

} // namespace AST
} // namespace AIML
