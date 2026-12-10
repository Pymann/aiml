#include "../clearance.h"
#include "../../../logger.h"
#include "../ast_builder.h"
#include "enum_builder.h"

namespace AIML {
namespace AST {

bool EnumBuilder::OnMapStart() {
    bool ret_val{};
    if (currentKey == "labels" && !insideValues && !insideLabels) {
        insideLabels = true;
        expectingKey = true;
        ret_val = true;
    } else {
        if (insideLabels) {
            // Nested map inside labels — not supported; treat as no-op.
            expectingKey = true;
            ret_val = true;
        } else {
            if (insideValues) {
                // A value-item map begins.  Could be legacy override `{Name: id}`
                // or full form `{id: N, name: X, label: L}`.  We don't know yet
                // which — dispatch based on the first key we see.
                fullValueDepth++;
                activeValueName = "";
                overrideValue = -1;
                inFullValueMap = false;
                fullValueId = -1;
                fullValueName.clear();
                fullValueLabel.clear();
                fullValueKey.clear();
                expectingKey = true;
                ret_val = true;
            } else {
                expectingKey = true;
                ret_val = true;
            }
        }
    }
    return ret_val;
}
bool EnumBuilder::OnMapEnd() {
    if (insideLabels) {
        insideLabels = false;
        expectingKey = true;
        return true;
    }
    if (insideValues) {
        fullValueDepth--;
        if (inFullValueMap) {
            // Full form: commit {id, name, label} triple
            if (!fullValueName.empty() && fullValueId >= 0) {
                enumNode->values.push_back({fullValueName, fullValueId});
                if (!fullValueLabel.empty()) {
                    enumNode->labels[fullValueId] = fullValueLabel;
                }
            }
            inFullValueMap = false;
            return true;
        }
        // Legacy override form: `{Name: id}` — activeValueName + overrideValue
        if (!activeValueName.empty() && overrideValue != -1) {
             enumNode->values.push_back({activeValueName, overrideValue});
        }
        activeValueName = ""; overrideValue = -1;
        return true;
    }
    builder->popState();
    return true;
}
bool EnumBuilder::OnScalar(const std::string& value, const std::string& tag) {
    if (insideLabels) {
        if (expectingKey) {
            currentLabelKey = value;
            expectingKey = false;
        } else {
            try {
                int32_t id = std::stoi(currentLabelKey);
                enumNode->labels[id] = value;
            } catch (...) {
                LOG_ERROR(builder->fmtLoc() + "enum labels: expected integer id key, got '" + currentLabelKey + "' (spec/14)");
            }
            currentLabelKey.clear();
            expectingKey = true;
        }
        return true;
    }
    if (expectingKey) {
        currentKey = value;
        expectingKey = false;
        if (insideValues) {
            // Ambiguity: this key inside a value-item map might be a legacy
            // name (Green, Red) or a full-form key (id, name, label).
            if (value == "id" || value == "name" || value == "label") {
                inFullValueMap = true;
                fullValueKey = value;
            } else {
                activeValueName = value;
            }
            expectingKey = false;
        }
        return true;
    }
    if (currentKey == "name" && !insideValues) { enumNode->name = value; }
    // spec/49 §18.2a: `wire: true` — the vocabulary crosses a boundary.
    else if (currentKey == "wire" && !insideValues) {
        enumNode->wire = (value == "true" || value == "1");
    }
    else if (currentKey == "level" && !insideValues) {   // spec/65 F65-19
        int32_t parsed = aiml::clearance::kAbsent;
        if (aiml::clearance::parseLevel(value, "enum " + enumNode->name, parsed)) {
            enumNode->level = parsed;
        }
    }
    else if (insideValues) {
        if (inFullValueMap) {
            if (fullValueKey == "id") {
                try { fullValueId = std::stoi(value); }
                catch (...) { LOG_ERROR(builder->fmtLoc() + "enum full-form: expected numeric id (spec/14)"); }
            } else if (fullValueKey == "name") {
                fullValueName = value;
            } else if (fullValueKey == "label") {
                fullValueLabel = value;
            } else {
                // no other case
            }
            fullValueKey.clear();
        } else if (!activeValueName.empty()) {
            try { overrideValue = std::stoi(value); }
            catch (...) { LOG_ERROR(builder->fmtLoc() + "enum legacy-override: expected numeric id (spec/14)"); }
        } else {
            enumNode->values.push_back({value, -1});
        }
    } else {
        // no other case
    }
    if (!insideValues) { expectingKey = true; }
    else if (inFullValueMap) { expectingKey = true; } else { /* no other case */ }
    return true;
}
bool EnumBuilder::OnSequenceStart() {
    if (currentKey == "values") { insideValues = true; }
    return true;
}
bool EnumBuilder::OnSequenceEnd() {
    if (insideValues) { insideValues = false; expectingKey = true; }
    return true;
}
std::unique_ptr<Node> EnumBuilder::finish() {
    // Fix implicit values (auto-numbering from 1 for entries that had no id).
    // Legacy behaviour: `values: [red, green]` gets red=0, green=1.  We
    // preserve that for backwards-compat.
    int32_t current = 0;
    for (auto& pair : enumNode->values) {
         if (pair.second != -1) { current = pair.second; }
         else { pair.second = current; }
         current++;
    }
    // Carry the block's source position (spec/49 F49-100) so diagnostics about this
    // enum — e.g. the unused-enumerator warning raised in the whole-build pass, where
    // the YAML Mark is gone — can still name its line and column.
    enumNode->sourceLine = capturedLine;
    enumNode->sourceColumn = capturedColumn;
    return std::move(enumNode);
}

// Handle top-level `labels:` key by transitioning state.  Called from OnScalar
// when currentKey becomes "labels" at top level and the next event is
// OnMapStart.  We enter LabelsMap mode there.
// (Implemented in-line above via the currentKey check when OnMapStart fires
// and currentKey == "labels".)

} // namespace AST
} // namespace AIML
