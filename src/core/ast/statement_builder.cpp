#include "../clearance.h"
#include "../../../logger.h"
#include "../ast_builder.h"
#include "statement_builder.h"
#include <map>
#include <set>
#include "expression_builder.h"
#include <cstdlib>   // std::getenv — spec/61 §10 memV3 gate for materializing `free:`

namespace AIML {
namespace AST {

bool StatementBuilder::OnSequenceStart() {
    seqDepth++;
    // Detect inner sequence in `decl: [name, buffer<T>, [v1, v2, ...]]`
    if (seqDepth == 2 && type == "decl" && static_cast<int>(args.size()) == 2) {
        innerSeqStart = static_cast<int>(args.size());
    } // always 2, but keep it explicit
    // spec/10: the same literal on the right-hand side of `set: [target, [v1, v2, ...]]`.
    // `expectingValue` must GO here, otherwise OnScalar swallows the first element as a
    // scalar value and the rest silently fell away (SIGSEGV, backlog 13/36).
    if (seqDepth == 2 && type == "set" && static_cast<int>(args.size()) == 1) {
        innerSeqStart = static_cast<int>(args.size());
        expectingValue = false;
    }
    // spec/10: `call: [f, [v1, v2]]` — the inner sequence is ONE list argument.
    if (seqDepth == 2 && type == "call" && !pendingCallLiteral) {
        pendingCallLiteral = std::make_unique<BufferLiteralExpr>();
    }
    // spec/10: `return: [v1, v2]` is a LIST LITERAL.  Without this flag the
    // elements landed in `args`, `finish()` built no value from them, and the function
    // returned an undefined return value: `len` was garbage and the first
    // access crashed (measured 2026-11-20 in the corpus generator).
    if (seqDepth == 1 && type == "return") {
        retSeq = true;
    }
    return true;
}

bool StatementBuilder::OnSequenceEnd() {
    seqDepth--;
    if (seqDepth == 1 && pendingCallLiteral) {
        orderedCallArgs.push_back(std::move(pendingCallLiteral));
        pendingCallLiteral.reset();
    }
    if (seqDepth <= 0) {
        builder->popState();
    }
    return true;
}

bool StatementBuilder::OnMapEnd() {
    builder->popState();
    return true;
}

bool StatementBuilder::OnScalar(const std::string& value, const std::string& tag) {
    scalarCount++;
    if (expectingValue) {
        // We received the RHS of a `set: [x, value]`
        exprArg = parseScalarExpr(value, tag);
        expectingValue = false;
        return true;
    }
    
    // Collecting arguments inside the sequence `[x, i32, 5]`
    args.push_back({value, tag});

    // For call statements: redirect args after the function name to the ordered list
    // so that scalar args and nested-expr args are interleaved in YAML source order.
    if (pendingCallLiteral) {
        pendingCallLiteral->elements.push_back(parseScalarExpr(value, tag));
        args.pop_back();
        return true;
    }
    if ((type == "call" || type == "dispatch") && args.size() > 1) {
        orderedCallArgs.push_back(parseScalarExpr(value, tag));
        args.pop_back(); // keep only the function/visitor name in args
        return true;
    }

    // print: scalars and expression maps keep their source order (spec/09 §print).
    if (type == "print") {
        orderedCallArgs.push_back(parseScalarExpr(value, tag));
        args.pop_back();
        return true;
    }

    if (type == "idx" && args.size() > 1) {
        if (!value.empty() && value[0] == '.') { idxParts.push_back({value.substr(1), nullptr}); }
        else { idxParts.push_back({"", parseScalarExpr(value, tag)}); }
        args.pop_back();   // keep only the container in args
        return true;
    }

    if (type == "set" && args.size() == 1) {
        // After reading `x`, the next thing might be an expression map instead of a scalar
        expectingValue = true; 
    }
    
    if (type == "return") {
        // `return: [a, b]` -- the elements belong in the list literal (args), NOT
        // individually in exprArg: there the last one won, and a `list<i32>` function
        // returned `ret i32 9` (measured 2026-11-21).
        if (!retSeq) { exprArg = parseScalarExpr(value, tag); }
    }
    
    return true;
}

class ModifierBuilder : public StateHandler {
    bool* is_const;
    bool* is_singleton;      // spec/21 §6.2 F21-S1
    bool* is_volatile;
    bool* is_extern;
    std::string* lifetime;
    int32_t* level;                 // spec/65 F65-19: `{ level: N }` an 4. Position
    std::string where;          // location for the diagnostic
    bool expectingKey = true;
    std::string currentKey;
public:
    ModifierBuilder(Builder* b, bool* ic, bool* iv, bool* ie, std::string* lt,
                    int* lv, std::string wh, bool* sg = nullptr)
        : StateHandler(b), is_const(ic), is_singleton(sg), is_volatile(iv), is_extern(ie),
          lifetime(lt), level(lv), where(std::move(wh)) {}
    bool OnMapStart() override { expectingKey = true; return true; }
    bool OnMapEnd() override { builder->popState(); return true; }
    bool OnScalar(const std::string& value, const std::string& tag) override {
        if (expectingKey) {
            currentKey = value;
            expectingKey = false;
        } else {
            if (currentKey == "const")    { *is_const   = (value == "true" || value == "1"); }
            if (currentKey == "singleton" && is_singleton != nullptr) {
                *is_singleton = (value == "true" || value == "1");
            }
            if (currentKey == "volatile") { *is_volatile = (value == "true" || value == "1"); }
            if (currentKey == "extern")   { *is_extern   = (value == "true" || value == "1"); }
            if (currentKey == "lifetime") {  // spec/61 ownership qualifier
                if (value == "scope" || value == "persistent" || value == "consumed") {
                    if (lifetime != nullptr) { *lifetime = value; }
                } else {
                    LOG_ERROR(builder->fmtLoc() + "decl lifetime must be scope|persistent|consumed, got '" + value + "' (spec/61 §9)");
                }
            }
            if (currentKey == "level") {     // spec/65: check, do not enforce
                int32_t parsed = aiml::clearance::kAbsent;
                if (aiml::clearance::parseLevel(value, where, parsed) && level != nullptr) {
                    *level = parsed;
                }
            }
            expectingKey = true;
        }
        return true;
    }
    std::unique_ptr<Node> finish() override { return nullptr; }
};

bool StatementBuilder::OnMapStart() {
    // spec/10: inside the inner sequence of a list/buffer literal a map is an
    // ELEMENT (`["P", { call: ... }]`), never a modifier block.  Without this check
    // `args.size() >= 3` sent the element map into the ModifierBuilder, which silently
    // discards unknown keys — the element fell away without a warning.
    if (type == "decl" && args.size() >= 2 && !insideSeqLiteral()) {
        // If args size is 3, we already have Name, Type, Value. This map is Modifiers.
        // If args size is 2, it could be Value (an expr) or Modifiers.
        // We'll assume for simplicity that in AIML local var decl: [name, type, val, {modifiers}]
        // OR [name, type, {modifiers}]. Wait, we can look at `expectingValue`.
        // Actually, if we just push ModifierBuilder when args.size() >= 2, we might break default exprs.
        // Let's only push ModifierBuilder if args.size() >= 3. Wait, test_modifiers.aiml does NOT omit default value.
        // So args.size() is 3.
        // Modifier map when the value slot is already filled: either a scalar value made
        // args.size()>=3, OR a MAP value was already captured into exprArg (a map value does not
        // grow `args`, so a following map is the modifier). Fixes spec/61
        // `[name, type, {new:T}, {lifetime: persistent}]`.
        if (args.size() >= 3 || exprArg) {
            builder->pushState(std::make_unique<ModifierBuilder>(builder, &is_const, &is_volatile, &is_extern, &decl_lifetime, &decl_level,
                                   "decl " + (args.empty() ? std::string("(?)") : args[0].first), &is_singleton));
            return true;
        }
    }
    // spec/03a `let: [name, init, { modifiers }]` — like decl but with no type slot, so the
    // modifier map follows the initializer. It is the modifier (not the init) once the init is
    // already captured: as a map value in exprArg, or as a scalar that made args.size() >= 2.
    if (type == "let" && !insideSeqLiteral() && (exprArg || args.size() >= 2)) {
        builder->pushState(std::make_unique<ModifierBuilder>(builder, &is_const, &is_volatile, &is_extern, &decl_lifetime, &decl_level,
                               "let " + (args.empty() ? std::string("(?)") : args[0].first), &is_singleton));
        return true;
    }
    // A statement received a map, likely an expression like `set: [x, { add: [1, 2] }]`
    expectingValue = false;
    auto exprBuilder = std::make_unique<ExpressionBuilder>(builder);
    static_cast<void>(exprBuilder->OnMapStart());
    builder->pushState(std::move(exprBuilder));
    return true;
}

void StatementBuilder::receiveChildNode(std::unique_ptr<Node> node) {
    if (auto e = dynamic_cast<Expr*>(node.release()); e != nullptr) {
        if (type == "call" || type == "print" || type == "dispatch") {
            orderedCallArgs.push_back(std::unique_ptr<Expr>(e));
        } else if (type == "idx") {
            idxParts.push_back({"", std::unique_ptr<Expr>(e)});
        } else if (insideSeqLiteral()) {
            // Element of a list/buffer literal: keep it together with its position.  In
            // `exprArg` it would be lost (that holds the decl's initial value) — if the
            // map was at the FRONT, finish() took it as the whole initial value and wrote a string into
            // the list slot: `.len` garbage, heap damaged.
            innerSeqExprs.emplace_back(static_cast<int>(args.size()), std::unique_ptr<Expr>(e));
        } else {
            exprArg = std::unique_ptr<Expr>(e);
        }
    }
}

std::unique_ptr<BufferLiteralExpr> StatementBuilder::buildSeqLiteral(int32_t from) {
    auto lit = std::make_unique<BufferLiteralExpr>();
    size_t nextExpr = 0;
    for (int32_t i = from; i <= static_cast<int>(args.size()); ++i) {
        // All expressions that arrived BEFORE the scalar args[i] (their position is <= i).
        while (nextExpr < innerSeqExprs.size() && innerSeqExprs[nextExpr].first <= i) {
            lit->elements.push_back(std::move(innerSeqExprs[nextExpr].second)); ++nextExpr;
        }
        if (i < static_cast<int>(args.size())) {
            lit->elements.push_back(parseScalarExpr(args[i].first, args[i].second));
        }
    }
    innerSeqExprs.clear();
    return lit;
}

std::unique_ptr<Node> StatementBuilder::finish() {
    if (type == "let") {
         // spec/03a `let: [name, init]` / `let: [name, init, { modifiers }]`.
         // Lowered to a const DeclStmt with an EMPTY typeName; the compiler fills it by
         // inferring the initializer's type (visitDeclStmt → inferLetType). `let` is
         // single-assignment (is_const) and always has an initializer.
         if (args.empty()) {
             LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) +
                 "malformed 'let': expected `let: [name, value]`.");
             return nullptr;
         }
         auto decl = std::make_unique<DeclStmt>(args[0].first, "");
         if (exprArg) {
             decl->initialValue = std::move(exprArg);
         } else if (innerSeqStart >= 0) {
             // A list/buffer literal gives no decidable element type (list<i32> vs list<i64>).
             LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) +
                 "`let " + args[0].first + "`: cannot infer a type from a list literal — use "
                 "`decl: [" + args[0].first + ", list<T>, [ ... ]]` (spec/03a §3).");
             return nullptr;
         } else if (args.size() >= 2) {
             decl->initialValue = parseScalarExpr(args[1].first, args[1].second);
         } else {
             LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) +
                 "`let " + args[0].first + "` has no initializer — write `let: [" + args[0].first +
                 ", value]`, or `decl: [name, type]` for an uninitialized variable.");
             return nullptr;
         }
         decl->is_const     = true;
         decl->is_let       = true;
         decl->is_singleton = is_singleton;
         decl->is_volatile  = is_volatile;
         decl->lifetime     = decl_lifetime;
         decl->level        = decl_level;
         decl->sourceLine   = capturedLine;
         decl->sourceColumn = capturedColumn;
         return decl;
    }
    if (type == "decl" && args.size() >= 2) {
         // Rejoin type-name fragments split by YAML commas inside angle brackets.
         // e.g. args=["fp", "fn<i32", "i32:i32>"] → typeName="fn<i32, i32:i32>", initStart=2
         std::string typeName = args[1].first;
         int32_t typeEndIdx = 1;
         {
             int32_t depth = 0;
             for (char c : typeName) { if (c=='<') { ++depth; } else if (c=='>') { --depth; } else {
                 // No other case.
             } }
             while (depth > 0 && typeEndIdx + 1 < static_cast<int>(args.size())) {
                 ++typeEndIdx;
                 typeName += ", " + args[typeEndIdx].first;
                 for (char c : args[typeEndIdx].first) { if (c=='<') { ++depth; } else if (c=='>') { --depth; } else {
                     // No other case.
                 } }
             }
         }
         int32_t initStart = typeEndIdx + 1; // index of first init-value arg

         auto decl = std::make_unique<DeclStmt>(args[0].first, typeName);
         if (exprArg) {
             if (initStart == 2) {
                 if (auto* dict = dynamic_cast<DictLiteralExpr*>(exprArg.get()); dict != nullptr) {
                     bool modifierOnly = !dict->entries.empty();
                     for (const auto& [k, v] : dict->entries) {
                         if (k != "const" && k != "volatile" && k != "extern" && k != "lifetime" &&
                             k != "level" && k != "singleton") {
                             modifierOnly = false;
                             break;
                         }
                     }
                     if (modifierOnly) {
                         // spec/61 §2: the modifier map (incl. `lifetime`) is the 4th element,
                         // after the initializer. For a qualified local with no init, put the
                         // `null` literal in the 3rd (init) slot: [name, type, null, { lifetime: persistent }].
                         if (capturedLine > 0)
                             LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) + "decl modifiers must be the 4th list element: [name, type, value, { const: true }] (use null as the value when there is no initializer, e.g. [buf, T, null, { lifetime: persistent }]). A modifier map in 3rd position is invalid.");
                         else
                             LOG_ERROR("decl modifiers must be the 4th list element: [name, type, value, { const: true }] (use null as the value when there is no initializer). A modifier map in 3rd position is invalid.");
                         return nullptr;
                     }
                 }
             }
             decl->initialValue = std::move(exprArg);
         } else if (innerSeqStart >= 0
                    && (typeName.rfind("buffer<", 0) == 0 || typeName.rfind("list<", 0) == 0)
                    && typeName.back() == '>') {
             // Buffer/list literal: decl: [name, buffer<T>|list<T>, [v1, v2, ...]] (spec/10, spec/11)
             // Expand into a BufferLiteralExpr — visitDeclStmt emits write/push calls.
             decl->initialValue = buildSeqLiteral(innerSeqStart);
         } else if (initStart < static_cast<int>(args.size())) {
             decl->initialValue = parseScalarExpr(args[initStart].first, args[initStart].second);
         } else {
             // No other case.
         }

         decl->is_const    = is_const;
         decl->is_singleton = is_singleton;
         decl->is_volatile = is_volatile;
         decl->is_extern   = is_extern;
         decl->lifetime    = decl_lifetime;
         decl->level       = decl_level;
         decl->sourceLine  = capturedLine;
        decl->sourceColumn  = capturedColumn;
         return decl;
    }
    if (type == "set" && args.size() >= 1) {
         // Frequent bug magnet: `set: [list, idx, value]` as an index write.
         // set: has ONLY target + value (2 args).  Index mutation is `idx:`.
         // 3+ scalar args are therefore ALWAYS wrong — the value would be silently
         // swallowed and the index never written → runtime bug without a
         // compile hint.  We abort hard here and suggest `idx:`.
         // spec/02: EXACTLY [target, value].  The real scalars are counted — `args.size()`
         // was blind here (expectingValue takes the second scalar in advance), which is why this
         // check never fired and the third element was silently swallowed.
         if (scalarCount >= 3 && innerSeqStart < 0) {
             LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) + "set: takes EXACTLY [target, value] — for index writes use"
                       + " idx: [container, index, value] (spec/10), for the whole contents"
                       + " set: [target, [v1, v2, ...]] (spec/10). Seen: "
                       + std::to_string(scalarCount) + " scalars, target='" + args[0].first
                       + "'; everything from the third on would silently vanish.");
             return nullptr;
         }
         if (innerSeqStart >= 0) {
             // spec/10: list/buffer literal as a value — visitSetStmt resolves it into
             // `clear` + one `push` per element, exactly as for decl.
             exprArg = buildSeqLiteral(innerSeqStart);
         } else if (!exprArg && args.size() >= 2) {
             const std::string& val = args[1].first;
             const std::string& tag = args[1].second;
             exprArg = parseScalarExpr(val, tag);
         } else {
             // No other case.
         }
         auto set = std::make_unique<SetStmt>(args[0].first, std::move(exprArg));
         set->sourceLine = capturedLine;
        set->sourceColumn = capturedColumn;
         return set;
    }
    // store: [ptr_var, value, (optional)depth]
    if (type == "store" && args.size() >= 1) {
        if (args.size() < 2 && !exprArg) {
            LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) + "store: needs at least [ptr_var, value]");
            return nullptr;
        }
        std::unique_ptr<Expr> val;
        int32_t depth = 1;
        if (exprArg) {
            // store: [p, { '+': [a, b] }]  — value is a map (exprArg).
            // An optional depth then lands as the 2nd scalar in args.
            val = std::move(exprArg);
            if (args.size() >= 2) {
                try { depth = std::stoi(args[1].first); }
                catch (...) {
                    LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) + "store: depth must be an integer constant, got '"
                              + args[1].first + "'");
                    return nullptr;
                }
            }
        } else {
            // store: [p, value, (depth)]  — alles Scalars.
            val = parseScalarExpr(args[1].first, args[1].second);
            if (args.size() >= 3) {
                try { depth = std::stoi(args[2].first); }
                catch (...) {
                    LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) + "store: depth must be an integer constant, got '"
                              + args[2].first + "'");
                    return nullptr;
                }
            }
        }
        if (depth < 1) {
            LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) + "store: depth >= 1 required, got " + std::to_string(depth));
            return nullptr;
        }
        auto st = std::make_unique<StoreStmt>(args[0].first, std::move(val), depth);
        st->sourceLine = capturedLine;
        st->sourceColumn = capturedColumn;
        return st;
    }
    // idx: [container, idx1, ..., idxN, value]
    // Minimum: container + 1 index + value.  Value can be a scalar arg OR an
    // expression map captured in exprArg — the latter means args.size() is 2
    // (container + index).  Without this fallback the whole idx statement was
    // silently dropped when the value was an inline expression like
    // `idx: [list, i, { call: [...] }]`.
    // Parts after the container keep their source order, so index and value may each be a scalar
    // or an expression map: idx: [arr, { -: [i, 1] }, 42.0].
    if (type == "idx" && args.size() >= 1 && idxParts.size() >= 2) {
         auto idx = std::make_unique<IdxStmt>(args[0].first);
         // Middle parts are INDICES, then optional DOT-PREFIXED member names (.field), then the value.
         // idx: [container, i, .field, value] writes element[i].field = value (dash-free element-set).
         for (size_t i = 0; i + 1 < idxParts.size(); ++i) {
             if (idxParts[i].second) { idx->indices.push_back(std::move(idxParts[i].second)); }
             else { idx->memberPath.push_back(idxParts[i].first); }
         }
         if (!idxParts.back().second) {
             LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) + "idx: the last element must be the value");
             return nullptr;
         }
         idx->value = std::move(idxParts.back().second);
         idx->sourceLine = capturedLine;
        idx->sourceColumn = capturedColumn;
         return idx;
    }
    if (type == "call" && args.size() >= 1) {
         auto call = std::make_unique<CallExpr>(args[0].first);
         // orderedCallArgs preserves YAML source order (scalars and exprs interleaved)
         for (auto& ea : orderedCallArgs) { call->args.push_back(std::move(ea)); }
         call->sourceLine = capturedLine;
        call->sourceColumn = capturedColumn;
         auto exprStmt = std::make_unique<ExprStmt>(std::move(call));
         exprStmt->sourceLine = capturedLine;
        exprStmt->sourceColumn = capturedColumn;
         return exprStmt;
    }
    // spec/78 §8 (2c): `- dispatch: [Pool, union, carry]` as a statement — the carrier is threaded
    // and mutated for its side effect (the dispatch value, if any, is discarded).  Mirrors `call`:
    // the first scalar is the visitor/pool name (wrapped as a VariableExpr), the rest are operands.
    if (type == "dispatch" && args.size() >= 1) {
         auto call = std::make_unique<CallExpr>("dispatch");
         call->args.push_back(std::make_unique<VariableExpr>(args[0].first));
         for (auto& ea : orderedCallArgs) { call->args.push_back(std::move(ea)); }
         call->sourceLine = capturedLine;
        call->sourceColumn = capturedColumn;
         auto exprStmt = std::make_unique<ExprStmt>(std::move(call));
         exprStmt->sourceLine = capturedLine;
        exprStmt->sourceColumn = capturedColumn;
         return exprStmt;
    }
    if (type == "print" && !orderedCallArgs.empty()) {
         auto call = std::make_unique<CallExpr>("print");
         for (auto& ea : orderedCallArgs) { call->args.push_back(std::move(ea)); }
         call->sourceLine = capturedLine;
        call->sourceColumn = capturedColumn;
         auto exprStmt = std::make_unique<ExprStmt>(std::move(call));
         exprStmt->sourceLine = capturedLine;
        exprStmt->sourceColumn = capturedColumn;
         return exprStmt;
    }
    if (type == "return") {
         auto ret = std::make_unique<RetStmt>();
         if (exprArg) { ret->value = std::move(exprArg); }
         // `return: [a, b]` / `return: []` -- the elements are in args/innerSeqExprs.
         // The element type is determined by the declared return type (visitRetStmt sets
         // listLiteralArgType), which is why the empty list works too.
         else if (retSeq) { ret->value = buildSeqLiteral(0); } else {
             // No other case.
         }
         ret->sourceLine = capturedLine;
        ret->sourceColumn = capturedColumn;
         return ret;
    }
    // spec/61 §6.1/§10 (memV3 only): materialize `free: [p]` as an ExprStmt(CallExpr("free", …))
    // so the explicit release is a real AST node — enabling the §10 ownership diagnostics
    // (use-after-free / double-free, borrow_check.cpp) AND an active early-release in codegen.
    // With AIML_MEM_V3=0/off this key is left to drop to nullptr exactly as before (byte-identical:
    // `free:` has historically been a no-op, with scope-drop doing the release). Gated by the SAME
    // env read + default as CompilerContext::memV3 (context.h: default ON when unset) so parse-time
    // and compile-time agree — a mismatch here silently makes `free:` a no-op while codegen believes
    // memV3 is on, leaking every `free`d box.
    if (type == "free") {
        static const bool kMemV3 = [](){
            const char* mv = std::getenv("AIML_MEM_V3");
            if (mv == nullptr) { return true; } std::string s = mv;   // default ON, matching CompilerContext::memV3
            return !(s.empty() || s == "0" || s == "off" || s == "OFF" || s == "false" || s == "FALSE");
        }();
        if (kMemV3 && (args.size() >= 1 || !orderedCallArgs.empty())) {
            auto call = std::make_unique<CallExpr>("free");
            for (auto& ea : orderedCallArgs) { call->args.push_back(std::move(ea)); }
            for (size_t i = 0; i < args.size(); ++i) {
                call->args.push_back(parseScalarExpr(args[i].first, args[i].second));
            }
            call->sourceLine = capturedLine;
        call->sourceColumn = capturedColumn;
            auto exprStmt = std::make_unique<ExprStmt>(std::move(call));
            exprStmt->sourceLine = capturedLine;
        exprStmt->sourceColumn = capturedColumn;
            return exprStmt;
        }
        // OFF: fall through to the historical nullptr drop.
    }
    if (type == "throw") {
         if (!exprArg && !args.empty()) {   // `throw: err` — rethrow / throw an existing object (spec/22)
             exprArg = parseScalarExpr(args[0].first, args[0].second);
         }
         if (exprArg) {
             auto t = std::make_unique<ThrowStmt>(std::move(exprArg));
             t->sourceLine = capturedLine;
        t->sourceColumn = capturedColumn;
             return t;
         } else {
             LOG_ERROR(builder->fmtLoc(capturedLine, capturedColumn) + "throw statement must have a value (spec/22)");
             return nullptr;
         }
    }
    // spec/49 §2a: an unknown statement key is an ERROR, not a no-op.
    //
    // Until 2026-10-15 this fell through to a silent `return nullptr`, and
    // BlockBuilder dropped the result without a word — the statement simply
    // vanished.  The comment here claimed `exit:` was "handled on a later
    // path"; it was not.  `- exit: [1]` did nothing, in 54 places in the test
    // corpus, so every FAIL branch returned 0 and the suite reported PASS.
    // `- continue: []` (which aiml does not have) vanished the same way.
    //
    // A key that reaches this point with too FEW arguments was already
    // diagnosed above, so everything left here is an unknown key.
    {
        static const std::map<std::string, std::string> kHints = {
            {"clearance", "clearance-self-certify: the clearance is set by the HOST, not by the source (spec/65 F65-6)"},
            {"exit",     "use `call: [sys.exit, N]` (spec/23)"},
            {"continue", "aiml has no `continue`; restructure the loop body with `if:`"},
            {"break",    "aiml has no `break`; use the loop condition (spec/06)"},
            {"for",      "aiml has `while:` (spec/06)"},
            {"foreach",  "aiml has `while:` over an index, or an `iterator<T>` (spec/06)"},
            {"for_each", "aiml has `while:` over an index, or an `iterator<T>` (spec/06)"},
            {"else",     "`else:` belongs INSIDE `if:`, next to `then:` (spec/05)"},
            {"log",      "use `call: [log.info, ...]` (spec/46)"},
            {"assert",   "use `if:` with a `throw:` or `call: [sys.exit, N]`"},
            {"var",      "use `decl: [name, type, value]` or `let: [name, value]`"},
            {"spawn",    "`spawn:` is an expression: `decl: [h, thread_handle, { spawn: [fn, args] }]` (spec/26)"},
        };
        // A KNOWN key that ends up here is not unknown but
        // incomplete (`decl:` with one argument, `call:` without a name, …).
        // Mixing the two sends the reader in the wrong direction.
        static const std::set<std::string> kKnown = {
            "decl", "set", "store", "idx", "call", "print", "return", "throw"
        };
        std::string msg;
        if (kKnown.count(type) != 0) {
            msg = "malformed '" + type + "' statement: not enough arguments to build it.";
        } else if (type == "free") {
            msg = "malformed 'free' statement: expected `free: [p]` (spec/20).";
        } else {
            msg = "unknown statement '" + type + "' — not an aiml statement.";
            auto hint = kHints.find(type);
            if (hint != kHints.end()) { msg += "  " + hint->second + "."; }
            else { msg += "  Statements are: decl, let, set, store, idx, call, print, return, free,"
                        " throw, if, while, ret, try, text."; }
        }
        msg = builder->fmtLoc(capturedLine, capturedColumn) + msg;
        LOG_ERROR(msg);
    }
    return nullptr;
}

} // namespace AST
} // namespace AIML
