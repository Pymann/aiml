#include "ast_builder.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include <array>
#include <cstddef>
#include "ast/root_state.h"
#include "ast/statement_builder.h"
#include "ast/block_builder.h"
#include "ast/class_builder.h"
#include "ast/model_builder.h"
#include "ast/interface_builder.h"
#include "ast/enum_builder.h"
#include "ast/namespace_builder.h"
#include "ast/import_builder.h"
#include "ast/config_builder.h"
#include "ast/function_builder.h"
#include "ast/control_flow_builder.h"
#include "ast/expression_builder.h"
#include "ast/try_builder.h"
#include "../../logger.h"
#include <iostream>
#include <yaml-cpp/yaml.h>
#include <algorithm>
#include <unordered_set>

namespace {
bool isAllOf(const std::string& op, char c) {
    return !op.empty() && std::all_of(op.begin(), op.end(), [c](char ch) { return ch == c; });
}

bool isStrictUnaryOnlyOperator(const std::string& op) {
    bool ret_val{};
    if (op == "!" || op == "not" || op == "&") {
        ret_val = true;
    } else {
        if (isAllOf(op, '?')) {
            ret_val = true;
        } else {
            // && is ambiguous because it is also the binary logical-and spelling.
            if (op.size() > 2 && isAllOf(op, '&')) {
                ret_val = true;
            } else {
                ret_val = false;
            }
        }
    }
    return ret_val;
}

bool isKnownBinaryOperator(const std::string& op) {
    static const std::unordered_set<std::string> kBinaryOps = {
        "+", "-", "*", "/", "%", "add", "sub", "mul", "div",
        "eq", "neq", "lt", "gt", "le", "lte", "ge", "gte", "peq", "pneq",
        "and", "&&", "or", "||", "equiv", "xor"
    };
    return kBinaryOps.count(op) > 0;
}

bool isVariadicFoldBinaryOperator(const std::string& op) {
    return op == "+" || op == "*" || op == "add" || op == "mul";
}
}

namespace AIML {
namespace AST {


// The line the event parser is currently delivering (1-based, 0 = unknown).
// `parseInterpolatedString` only gets the string and otherwise has no
// location -- but in a 10,000-line module the location is half the
// message.  Thread-local, because several sources are compiled in parallel.
static thread_local int32_t g_builderLine = 0;

std::string bareOperatorKey(const std::string& text) {
    // Long forms first, otherwise `>` swallows the `>=`.
    static std::array<const char*, 15> kReserved = {">=", ">>", "||", "&&", "!=",
                                      "*", "%", ">", "|", "?", "&", "!", "~", "@", "`"};
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '{' && text[i] != ',') { continue; }
        const size_t a = text.find_first_not_of(" \t", i + 1);
        if (a == std::string::npos) { break; }
        for (const char* op : kReserved) {
            const size_t n = aiml::rt::str_length(op);
            if (text.compare(a, n, op) != 0) { continue; }
            const size_t b = text.find_first_not_of(" \t", a + n);
            if (b != std::string::npos && text[b] == ':') { return op; }
        }
    }
    return "";
}

static thread_local std::string g_parseFile;
void setCurrentParseFile(const std::string& file) { g_parseFile = file; }
std::string currentParseFile() { return g_parseFile; }

// "file:line:column: " from the YAML mark, or "line N: " without a file.
static std::string locOf(const YAML::Node& node) {
    const int32_t line = node.IsDefined() ? node.Mark().line + 1 : 0;
    const int32_t col  = node.IsDefined() ? node.Mark().column + 1 : 0;
    std::string ret_val{};
    if (g_parseFile.empty()) {
        ret_val = line > 0 ? ("line " + std::to_string(line) + ": ") : std::string();
    } else {
        std::string out = g_parseFile + ":" + std::to_string(line);
        if (col > 0) { out += ":" + std::to_string(col); }
        ret_val = out + ": ";
    }
    return ret_val;
}

static std::unique_ptr<Expr> nodeToExpr(const YAML::Node& node) {
    if (node.Mark().line >= 0) { g_builderLine = node.Mark().line + 1; }
    if (node.IsScalar()) {
        std::string val = node.as<std::string>();
        if (node.Tag() == "!") {
            if (val.find("${") != std::string::npos) { return parseInterpolatedString(val); }
            return std::make_unique<LiteralExpr>(val, "string");
        }
        if (val == "true" || val == "false" || (val.length() > 0 && aiml::ascii_isdigit(static_cast<unsigned char>(val[0])) != 0) || (val.length() > 0 && val[0] == '-')) {
            return std::make_unique<LiteralExpr>(val, "unknown");
        }
        return std::make_unique<VariableExpr>(val);
    }
    if (node.IsMap()) {
        if (node["new"]) {
            std::string className;
            if (node["new"].IsScalar()) { className = node["new"].as<std::string>(); }
            else if (node["new"].IsMap() && node["new"].begin()->first.as<std::string>() == "new") {} else {
                // No other case.
            } // Ignore
            
            auto newExpr = std::make_unique<NewExpr>(className);
            for (auto it = node.begin(); it != node.end(); ++it) {
                std::string key = it->first.as<std::string>();
                if (key != "new") {
                    newExpr->initValues[key] = nodeToExpr(it->second);
                }
            }
            return newExpr;
        }

        std::string op = node.begin()->first.as<std::string>();
        auto argsNode = node.begin()->second;
        LOG_DEBUG("nodeToExpr: Map op=" + op + " isSeq=" + std::to_string(argsNode.IsSequence()) + " size=" + std::to_string(argsNode.size()));
        
        if (op == "call" && argsNode.IsSequence() && argsNode.size() > 0) {
            std::string funcName;
            if (argsNode[0].IsScalar()) { funcName = argsNode[0].as<std::string>(); }
            else if (argsNode[0].IsMap() && argsNode[0].begin()->first.as<std::string>() == "call") {
                // Should not happen as function name
            } else {
                // No other case.
            }
            auto callExpr = std::make_unique<CallExpr>(funcName);
            callExpr->sourceNode = node; // preserve YAML Mark for source location
            for(size_t i=1; i<argsNode.size(); ++i) {
                callExpr->args.push_back(nodeToExpr(argsNode[i]));
            }
            return callExpr;
        }

        if (op == "spawn" && argsNode.IsSequence() && argsNode.size() >= 1) {
            std::string funcName = argsNode[0].IsScalar() ? argsNode[0].as<std::string>() : "unknown";
            auto spawnExpr = std::make_unique<SpawnExpr>(funcName);
            for (size_t i = 1; i < argsNode.size(); ++i) {
                spawnExpr->args.push_back(nodeToExpr(argsNode[i]));
            }
            return spawnExpr;
        }
        
        // spec/61 §5.1: { clone: x } / { copy: x } — deep / shallow copy.
        if ((op == "clone" || op == "copy") && !argsNode.IsSequence()) {
            auto call = std::make_unique<CallExpr>(op == "clone" ? "sys.clone" : "sys.copy");
            call->sourceNode = node;
            call->args.push_back(nodeToExpr(argsNode));
            return call;
        }
        if ((op == "clone" || op == "copy") && argsNode.IsSequence() && argsNode.size() == 1) {
            auto call = std::make_unique<CallExpr>(op == "clone" ? "sys.clone" : "sys.copy");
            call->sourceNode = node;
            call->args.push_back(nodeToExpr(argsNode[0]));
            return call;
        }

        // { at: [container, index..., .member...] } — element access with an optional dot-prefixed
        // trailing member path (the dash-free `c-i.field` form, also usable in interpolation).
        if (op == "at" && argsNode.IsSequence() && argsNode.size() >= 1) {
            auto atExpr = std::make_unique<AtExpr>();
            atExpr->sourceNode = node;
            atExpr->container = nodeToExpr(argsNode[0]);
            bool inMembers = false;
            for (size_t i = 1; i < argsNode.size(); ++i) {
                std::string mn;
                if (argsNode[i].IsScalar()) {
                    std::string s = argsNode[i].as<std::string>();
                    if (!s.empty() && s[0] == '.') { mn = s.substr(1); }
                }
                if (!mn.empty()) { inMembers = true; }
                if (inMembers) { if (!mn.empty()) { atExpr->memberPath.push_back(mn); } }
                else { atExpr->indices.push_back(nodeToExpr(argsNode[i])); }
            }
            return atExpr;
        }

        // Unary operators: single-argument maps like { '?': [p] }, { '&': [x] }
        if (argsNode.IsSequence() && argsNode.size() == 1) {
            return std::make_unique<UnaryExpr>(op, nodeToExpr(argsNode[0]));
        }

        if (argsNode.IsSequence() && argsNode.size() > 1 && isStrictUnaryOnlyOperator(op)) {
            LOG_ERROR(locOf(node) + "Unary operator '" + op +
                      "' expects exactly 1 operand, got " + std::to_string(argsNode.size()) + ".");
            return nullptr;
        }

        // Binary operators
        if (argsNode.IsSequence() && argsNode.size() == 2) {
             return std::make_unique<BinaryExpr>(op, nodeToExpr(argsNode[0]), nodeToExpr(argsNode[1]));
        }
        if (argsNode.IsSequence() && argsNode.size() > 2 && isKnownBinaryOperator(op)) {
            const size_t line = node.Mark().line + 1;
            if (isVariadicFoldBinaryOperator(op)) {
                auto acc = std::make_unique<BinaryExpr>(op, nodeToExpr(argsNode[0]), nodeToExpr(argsNode[1]));
                for (size_t i = 2; i < argsNode.size(); ++i) {
                    acc = std::make_unique<BinaryExpr>(op, std::move(acc), nodeToExpr(argsNode[i]));
                }
                return acc;
            }
            LOG_ERROR(locOf(node) + "Binary operator '" + op +
                      "' expects exactly 2 operands, got " + std::to_string(argsNode.size()) + ".");
            return nullptr;
        }

        // Unrecognised map (e.g. option bags like {context: true}) → DictLiteralExpr.
        // Iterate all keys; values are coerced to string.
        {
            std::map<std::string, std::string> entries;
            for (auto it = node.begin(); it != node.end(); ++it) {
                try {
                    entries[it->first.as<std::string>()] = it->second.as<std::string>();
                } catch (...) {}
            }
            if (!entries.empty()) {
                return std::make_unique<DictLiteralExpr>(std::move(entries));
            }
        }
    }
    return nullptr;
}

std::unique_ptr<Expr> parseScalarExpr(const std::string& val, const std::string& tag) {
    if (tag == "!") {
        if (val.find("${") != std::string::npos) { return parseInterpolatedString(val); }
        else { return std::make_unique<LiteralExpr>(val, "string"); }
    } else if (val == "null" || tag == "!!null") {
        return std::make_unique<LiteralExpr>("null", "null");
    } else if (val == "true" || val == "false" || aiml::ascii_isdigit(static_cast<unsigned char>(val[0])) != 0 || (val.length() > 0 && val[0] == '-')) {
        return std::make_unique<LiteralExpr>(val, "unknown");
    } else if (val.find("${") != std::string::npos) {
        return parseInterpolatedString(val);
    } else if (val.length() > 0 && (val[0] == '"' || val[0] == '\'')) {
        return std::make_unique<LiteralExpr>(val, "string");
    } else {
        return std::make_unique<VariableExpr>(val);
    }
}

std::unique_ptr<Expr> parseInterpolatedString(const std::string& input) {
    if (input.find("${") == std::string::npos) {
        return std::make_unique<LiteralExpr>(input, "string");
    }
    
    auto interp = std::make_unique<StringInterpolationExpr>();
    // The location applies to the WHOLE scalar.  It must be captured before the loop:
    // `nodeToExpr` below runs on the mini document of the expansion and sets
    // g_builderLine from ITS mark -- there everything is line 1.
    const int32_t zeile = g_builderLine;
    size_t pos = 0;
    while (pos < input.length()) {
        const size_t start = input.find("${", pos);
        if (start == std::string::npos) {
            std::string suffix = input.substr(pos);
            if (!suffix.empty()) { interp->parts.push_back(std::make_unique<LiteralExpr>(suffix, "string")); }
            break;
        }
        
        if (start > pos) {
            interp->parts.push_back(std::make_unique<LiteralExpr>(input.substr(pos, start - pos), "string"));
        }
        
        size_t end = std::string::npos;
        int32_t braceDepth = 0;
        for (size_t i = start + 2; i < input.length(); ++i) {
             if (input[i] == '{') { braceDepth++; }
             else if (input[i] == '}') {
                 if (braceDepth > 0) { braceDepth--; }
                 else {
                      end = i;
                      break;
                 }
             } else {
                 // No other case.
             }
        }
        if (end == std::string::npos) { break; } // Malformed
        
        std::string exprStr = input.substr(start + 2, end - start - 2);
        // spec/09_1 §3.5: if the body cannot be read as an expression, the
        // expansion stays literal text ("this is how you write ${...}" is prose and should stay
        // that way).  But exactly this fallback swallowed the bare
        // operator key: `${ { %: [lauf, 40] } }` is not valid YAML, `Load`
        // threw, and the text went into the string -- exit 0, no message.
        // Measured 2026-11-06 on 300,000 lines that all carried the same "value".
        // That is why the explanation hangs ON THE FAILURE, not on the body: code that runs
        // today never comes past here.
        auto alsText = [&](const char* grund) {
            std::string blank = bareOperatorKey(exprStr);
            if (!blank.empty()) {
                std::string wo = currentParseFile().empty()
                                     ? (zeile > 0 ? ("line " + std::to_string(zeile) + ": ") : std::string())
                                     : (currentParseFile() + ":" + std::to_string(zeile) + ": ");
                size_t sa = exprStr.find_first_not_of(" \t");
                size_t se = exprStr.find_last_not_of(" \t");
                std::string knapp = (sa == std::string::npos) ? exprStr
                                                              : exprStr.substr(sa, se - sa + 1);
                LOG_ERROR(wo + "operator key '" + blank + "' in an expansion must be quoted"
                          " -- a bare '" + blank + "' is a YAML indicator character, so ${ "
                          + knapp + " } " + grund + " and was silently left as text."
                          " Write ${ { \\\"" + blank + "\\\": [...] } } (spec/09_1 §3.5).");
            }
            interp->parts.push_back(std::make_unique<LiteralExpr>("${" + exprStr + "}", "string"));
        };
        try {
            YAML::Node node = YAML::Load(exprStr);
            LOG_DEBUG("parseInterpolatedString: Loaded YAML node for: " + exprStr);
            auto astExpr = nodeToExpr(node);
            if (astExpr) {
                LOG_DEBUG("parseInterpolatedString: Successfully created AST expr for: " + exprStr);
                interp->parts.push_back(std::move(astExpr));
            } else {
                alsText("is not an expression");
            }
        } catch (...) {
            alsText("is not valid YAML");
        }
        g_builderLine = zeile;
        
        pos = end + 1;
    }
    
    return interp;
}

Builder::Builder() {
    program = std::make_unique<Program>();
    stateStack.push(std::make_unique<RootState>(this));
}

std::unique_ptr<Program> Builder::takeProgram() {
    return std::move(program);
}

void Builder::addDeclaration(std::unique_ptr<Node> node) {
    if (program && node) {
        program->declarations.push_back(std::move(node));
    }
}

void Builder::pushState(std::unique_ptr<StateHandler> state) {
    LOG_DEBUG("Pushing new state into Builder stack.");
    stateStack.push(std::move(state));
}

void Builder::popState() {
    if (stateStack.size() > 1) {
        auto finishedState = std::move(stateStack.top());
        stateStack.pop();
        
        LOG_DEBUG("Popping state in Builder");
        auto finishedNode = finishedState->finish();
        if (finishedNode) {
            LOG_DEBUG("Passing finishedNode to parent state.");
            stateStack.top()->receiveChildNode(std::move(finishedNode));
        } else {
            LOG_DEBUG("Finished state returned nullptr.");
        }
    }
}

// Event Router
void Builder::OnNull(const YAML::Mark&, YAML::anchor_t) {
    LOG_DEBUG("Router OnNull");
    static_cast<void>(stateStack.top()->OnScalar("null", "null"));
}

void Builder::OnScalar(const YAML::Mark& mark, const std::string& tag, YAML::anchor_t, const std::string& value) {
    currentLine = mark.line + 1;
    currentColumn = mark.column + 1; // YAML marks are 0-based; store 1-based
    g_builderLine = currentLine;
    LOG_DEBUG("Router OnScalar: " + value);
    static_cast<void>(stateStack.top()->OnScalar(value, tag));
}

void Builder::OnSequenceStart(const YAML::Mark& mark, const std::string&, YAML::anchor_t, YAML::EmitterStyle::value) {
    currentLine = mark.line + 1;
    currentColumn = mark.column + 1;
    g_builderLine = currentLine;
    LOG_DEBUG("Router OnSequenceStart");
    static_cast<void>(stateStack.top()->OnSequenceStart());
}

void Builder::OnSequenceEnd() {
    LOG_DEBUG("Router OnSequenceEnd");
    static_cast<void>(stateStack.top()->OnSequenceEnd());
}

void Builder::OnMapStart(const YAML::Mark& mark, const std::string&, YAML::anchor_t, YAML::EmitterStyle::value) {
    currentLine = mark.line + 1;
    currentColumn = mark.column + 1;
    g_builderLine = currentLine;
    LOG_DEBUG("Router OnMapStart");
    static_cast<void>(stateStack.top()->OnMapStart());
}

void Builder::OnMapEnd() {
    LOG_DEBUG("Router OnMapEnd");
    static_cast<void>(stateStack.top()->OnMapEnd());
}


} // namespace AST
} // namespace AIML
