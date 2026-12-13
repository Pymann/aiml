// build_defines.cpp — spec/72: defines, compile-time `if:`, `when:`.
#include "build_defines.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "ast_nodes.h"
#include "../../logger.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <vector>

namespace aiml {

namespace {

// ── the registry (one per process: the compilation) ─────────────────────────

std::mutex g_mu;
std::map<std::string, YAML::Node>& defines() {
    static std::map<std::string, YAML::Node> d;
    return d;
}
std::set<std::string>& readers() {
    static std::set<std::string> r;
    return r;
}

enum class Kind : int32_t { Bool, Int, Float, String, List, Map, Null };

Kind kindOf(const YAML::Node& n) {
    if (!n || n.IsNull()) { return Kind::Null; }
    if (n.IsSequence()) { return Kind::List; }
    if (n.IsMap()) { return Kind::Map; }
    if (n.Tag() == "!") { return Kind::String; }               // "quoted"
    const std::string& s = n.Scalar();
    if (s == "true" || s == "false") { return Kind::Bool; }
    if (s.empty() || s == "null" || s == "~" || s == "Null" || s == "NULL") { return Kind::Null; }
    static const std::regex intRe(R"(^[-+]?[0-9]+$)");
    static const std::regex floatRe(R"(^[-+]?([0-9]+\.[0-9]*|\.[0-9]+|[0-9]+)([eE][-+]?[0-9]+)?$)");
    if (std::regex_match(s, intRe)) { return Kind::Int; }
    if (std::regex_match(s, floatRe)) { return Kind::Float; }
    return Kind::String;                                   // a bare word, as YAML reads it
}

const char* kindName(Kind k) {
    switch (k) {
        case Kind::Bool: return "a bool";
        case Kind::Int: return "a whole number";
        case Kind::Float: return "a number with a fraction";
        case Kind::String: return "a string";
        case Kind::List: return "an array";
        case Kind::Map: return "an object";
        case Kind::Null: return "null";
    }
    return "?";
}

bool validName(const std::string& n) {
    static const std::regex re(R"(^[A-Za-z_][A-Za-z0-9_]*$)");
    return std::regex_match(n, re);
}

bool mentions(const std::string& text, const std::string& name) {
    // An empty name is not an identifier (validName("") is false) and would make find() return
    // the same position forever (at += 0) — an infinite loop. It mentions nothing.
    if (name.empty()) { return false; }
    size_t at = 0;
    auto isId = [](char c) { return aiml::ascii_isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    while ((at = text.find(name, at)) != std::string::npos) {
        const bool before = at == 0 || !isId(text[at - 1]);
        const bool after = at + name.size() >= text.size() || !isId(text[at + name.size()]);
        if (before && after) { return true; }
        at += name.size();
    }
    return false;
}

std::string quoteString(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; }
        if (c == '\n') { out += "\\n"; continue; }
        if (c == '\t') { out += "\\t"; continue; }
        out += c;
    }
    return out + "\"";
}

struct IntRange { long double lo; long double hi; };
bool intRange(const std::string& type, IntRange& r) {
    static const std::map<std::string, IntRange> m = {
        {"i8", {-128.0L, 127.0L}},       {"i16", {-32768.0L, 32767.0L}},
        {"i32", {-2147483648.0L, 2147483647.0L}},
        {"i64", {-9223372036854775808.0L, 9223372036854775807.0L}},
        {"u8", {0, 255}},                {"u16", {0, 65535}},
        {"u32", {0, 4294967295.0L}},     {"u64", {0, 18446744073709551615.0L}},
    };
    auto it = m.find(type);
    bool ret_val = false;
    if (it != m.end()) {
        r = it->second;
        ret_val = true;
    }
    return ret_val;
}

// The literal for `v` as a value of aiml type `type`, or "" and `why`.
std::string literalFor(const YAML::Node& v, const std::string& type, std::string& why) {
    const Kind k = kindOf(v);
    IntRange r{};
    if (type == "bool") {
        if (k == Kind::Bool) { return v.Scalar(); }
        why = kindName(k) + std::string(" is no bool");
        return "";
    }
    if (intRange(type, r)) {
        if (k != Kind::Int) { why = kindName(k) + std::string(" is no whole number"); return ""; }
        const long double n = aiml::rt::text_to_long_double(v.Scalar().c_str(), nullptr);
        if (n < r.lo || n > r.hi) { why = v.Scalar() + " is out of the range of " + type; return ""; }
        std::string s = v.Scalar();
        if (!s.empty() && s[0] == '+') { s.erase(0, 1); }
        return s;
    }
    if (type == "f32" || type == "f64") {
        if (k != Kind::Int && k != Kind::Float) { why = kindName(k) + std::string(" is no number"); return ""; }
        std::string s = v.Scalar();
        if (s.find_first_of(".eE") == std::string::npos) { s += ".0"; }
        return s;
    }
    if (type == "string") {
        if (k != Kind::String) { why = kindName(k) + std::string(" is no string"); return ""; }
        if (v.Scalar().find("${") != std::string::npos) {
            why = "it contains ${, which aiml would read as an interpolation";
            return "";
        }
        return quoteString(v.Scalar());
    }
    auto inner = [&](const std::string& prefix) -> std::string {
        return type.substr(prefix.size(), type.size() - prefix.size() - 1);
    };
    if (type.rfind("list<", 0) == 0 && type.back() == '>') {
        if (k != Kind::List) { why = kindName(k) + std::string(" is no array"); return ""; }
        const std::string elem = inner("list<");
        std::string out = "[";
        for (size_t i = 0; i < v.size(); ++i) {
            std::string sub = literalFor(v[i], elem, why);
            if (sub.empty()) { why = "element " + std::to_string(i) + ": " + why; return ""; }
            out += (i != 0 ? ", " : "") + sub;
        }
        return out + "]";
    }
    if (type.rfind("map<string:", 0) == 0 && type.back() == '>') {
        if (k != Kind::Map) { why = kindName(k) + std::string(" is no object"); return ""; }
        const std::string val = inner("map<string:");
        std::string out = "{";
        bool first = true;
        for (auto it = v.begin(); it != v.end(); ++it) {
            std::string sub = literalFor(it->second, val, why);
            if (sub.empty()) { why = "key '" + it->first.Scalar() + "': " + why; return ""; }
            out += std::string(first ? " " : ", ") + quoteString(it->first.Scalar()) + ": " + sub;
            first = false;
        }
        return out + (first ? "}" : " }");
    }
    why = "a define cannot set a global of type " + type;
    return "";
}

// F72-5: the type of a define nobody declared.
std::string inferType(const YAML::Node& v, std::string& why) {
    auto scalarType = [](Kind k) -> std::string {
        switch (k) {
            case Kind::Bool: return "bool";
            case Kind::Int: return "i64";
            case Kind::Float: return "f64";
            case Kind::String: return "string";
            default: return "";
        }
    };
    const Kind k = kindOf(v);
    if (k == Kind::List || k == Kind::Map) {
        std::string elem;
        std::vector<YAML::Node> vals;
        if (k == Kind::List) { for (const auto& e : v) { vals.push_back(e); } }
        else { for (auto it = v.begin(); it != v.end(); ++it) { vals.push_back(it->second); } }
        if (vals.empty()) { why = "an empty " + std::string(k == Kind::List ? "array" : "object") +
                                  " says no element type — declare the global"; return ""; }
        for (const auto& e : vals) {
            std::string t = scalarType(kindOf(e));
            if (t.empty()) { why = "its elements must be bools, numbers or strings — declare the global"; return ""; }
            if (!elem.empty() && t != elem) { why = "its elements are of mixed kinds — declare the global"; return ""; }
            elem = t;
        }
        return k == Kind::List ? "list<" + elem + ">" : "map<string:" + elem + ">";
    }
    std::string t = scalarType(k);
    if (t.empty()) { why = kindName(k) + std::string(" has no type"); }
    return t;
}

// ── compile-time values ─────────────────────────────────────────────────────

struct CVal {
    Kind kind = Kind::Null;
    std::string text;       // bool "true"/"false", number, or the string itself
};

bool truthy(const CVal& v) { return v.kind == Kind::Bool && v.text == "true"; }

bool sameValue(const CVal& a, const CVal& b, bool& comparable) {
    comparable = true;
    const bool na = a.kind == Kind::Int || a.kind == Kind::Float;
    const bool nb = b.kind == Kind::Int || b.kind == Kind::Float;
    bool ret_val{};
    if (na && nb) {
        ret_val = aiml::rt::text_to_long_double(a.text.c_str(), nullptr) == aiml::rt::text_to_long_double(b.text.c_str(), nullptr);
    } else {
        if (a.kind != b.kind) {
            comparable = false;
            ret_val = false;
        } else {
            ret_val = a.text == b.text;
        }
    }
    return ret_val;
}

CVal cvalOf(const YAML::Node& n) {
    CVal v;
    v.kind = kindOf(n);
    if (n.IsScalar()) { v.text = n.Scalar(); }
    return v;
}

struct ConstTable {
    std::map<std::string, CVal> values;     // defines and const globals with a literal value
    std::set<std::string> nonConst;         // globals that cannot decide anything
};

// F72-12: decide `cond`; false + `err` when it cannot be decided while compiling.
bool evalCond(const YAML::Node& cond, const ConstTable& tab, CVal& out, std::string& err) {
    if (!cond || cond.IsNull()) { err = "the condition is empty"; return false; }
    if (cond.IsScalar()) {
        const Kind k = kindOf(cond);
        if (cond.Tag() == "!" || k != Kind::String) { out = cvalOf(cond); return true; }
        const std::string& name = cond.Scalar();
        auto it = tab.values.find(name);
        if (it != tab.values.end()) { out = it->second; return true; }
        if (tab.nonConst.count(name) != 0) {
            err = "'" + name + "' is a global that is not const — the condition cannot be decided "
                  "while compiling (spec/72 F72-12)";
            return false;
        }
        err = "Undefined variable: " + name + " (no global, no define)";
        return false;
    }
    if (cond.IsMap() && cond.size() == 1) {
        const std::string op = cond.begin()->first.Scalar();
        const YAML::Node arg = cond.begin()->second;
        std::vector<YAML::Node> args;
        if (arg.IsSequence()) { for (const auto& a : arg) { args.push_back(a); } }
        else { args.push_back(arg); }
        if (op == "not" || op == "!") {
            if (args.size() != 1) { err = "`not` takes one operand"; return false; }
            CVal v;
            if (!evalCond(args[0], tab, v, err)) { return false; }
            if (v.kind != Kind::Bool) { err = "`not` of " + std::string(kindName(v.kind)); return false; }
            out = {Kind::Bool, truthy(v) ? "false" : "true"};
            return true;
        }
        if (op == "and" || op == "&&" || op == "or" || op == "||") {
            const bool isAnd = op == "and" || op == "&&";
            bool acc = isAnd;
            for (const auto& a : args) {
                CVal v;
                if (!evalCond(a, tab, v, err)) { return false; }
                if (v.kind != Kind::Bool) { err = "`" + op + "` of " + kindName(v.kind); return false; }
                acc = isAnd ? (acc && truthy(v)) : (acc || truthy(v));
            }
            out = {Kind::Bool, acc ? "true" : "false"};
            return true;
        }
        if (op == "eq" || op == "neq") {
            if (args.size() != 2) { err = "`" + op + "` takes two operands"; return false; }
            CVal a;
            CVal b;
            bool evaluated = evalCond(args[0], tab, a, err);
            if (evaluated) { evaluated = evalCond(args[1], tab, b, err); }
            if (!evaluated) { return false; }
            bool comparable = true;
            const bool same = sameValue(a, b, comparable);
            if (!comparable) { err = std::string("`") + op + "` of " + kindName(a.kind) + " and " +
                                     kindName(b.kind); return false; }
            out = {Kind::Bool, (same == (op == "eq")) ? "true" : "false"};
            return true;
        }
    }
    err = "the condition cannot be decided while compiling — only literals, defines and const "
          "globals with a literal value, with not/and/or/eq/neq (spec/72 F72-12)";
    return false;
}

std::vector<std::string> splitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::string cur;
    for (char c : text) {
        if (c == '\n') { lines.push_back(cur); cur.clear(); }
        else { cur += c; }
    }
    lines.push_back(cur);   // the part after the last newline (may be "")
    return lines;
}

std::string joinLines(const std::vector<std::string>& lines) {
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size()) { out += '\n'; }
    }
    return out;
}

ConstTable tableFor(const YAML::Node& doc) {
    ConstTable tab;
    {
        std::lock_guard<std::mutex> g(g_mu);
        for (const auto& [name, v] : defines()) {
            if (v.IsScalar()) { tab.values[name] = cvalOf(v); }
        }
    }
    for (const auto& item : doc) {
        if (!item.IsMap() || !item["decl"] || !item["decl"].IsSequence()) { continue; }
        const YAML::Node d = item["decl"];
        if (d.size() < 1 || !d[0].IsScalar()) { continue; }
        const std::string name = d[0].Scalar();
        if (tab.values.count(name) != 0) { continue; }               // a define wins (F72-4)
        const bool isConst = d.size() >= 4 && d[3].IsMap() && d[3]["const"] && d[3]["const"].Scalar() == "true";
        if (isConst && d.size() >= 3 && d[2].IsScalar() && kindOf(d[2]) != Kind::Null) {
            tab.values[name] = cvalOf(d[2]);
        }
        else {
            tab.nonConst.insert(name);
        }
    }
    return tab;
}

std::string loc(const std::string& where, int32_t line0) { return where + ":" + std::to_string(line0 + 1) + ": "; }

// One top-level `when:` resolved.  1 = resolved one, 0 = none left, -1 = error.
int32_t resolveOneWhen(std::vector<std::string>& lines, const std::string& where) {
    YAML::Node doc;
    try { doc = YAML::Load(joinLines(lines)); } catch (const std::exception&) { return 0; }
    if (!doc.IsSequence()) { return 0; }
    std::vector<int> starts;
    for (const auto& item : doc) { starts.push_back(item.Mark().line); }
    const int32_t nlines = static_cast<int>(lines.size());
    for (size_t i = 0; i < doc.size(); ++i) {
        const YAML::Node item = doc[i];
        if (!item.IsMap() || !item["when"]) { continue; }
        const int32_t wStart = starts[i];
        const int32_t wEnd = (i + 1 < starts.size() ? starts[i + 1] : nlines) - 1;
        const YAML::Node w = item["when"];
        if (!w.IsMap() || !w["condition"]) {
            LOG_ERROR(loc(where, wStart) + "`when:` needs `condition:` and `then:` (spec/72 F72-11)");
            return -1;
        }
        for (const char* key : {"then", "else"}) {
            const YAML::Node b = w[key];
            if (!b) { continue; }
            if (!b.IsSequence()) {
                LOG_ERROR(loc(where, wStart) + "`when:` `" + key + ":` is a list of declarations (spec/72 F72-11)");
                return -1;
            }
            if (b.size() > 0 && b.Style() == YAML::EmitterStyle::Flow) {
                LOG_ERROR(loc(where, wStart) + "`when:` `" + key + ":` must be a block list — one `- ` "
                          "per declaration, on lines of its own (spec/72 F72-13)");
                return -1;
            }
        }
        for (auto it = w.begin(); it != w.end(); ++it) {
            const std::string k = it->first.Scalar();
            if (k != "condition" && k != "then" && k != "else") {
                LOG_ERROR(loc(where, wStart) + "`when:` knows condition, then and else, not '" + k + "'");
                return -1;
            }
        }
        ConstTable tab = tableFor(doc);
        CVal res;
        std::string err;
        if (!evalCond(w["condition"], tab, res, err)) {
            LOG_ERROR(loc(where, w["condition"].Mark().line) + "`when:` " + err);
            return -1;
        }
        if (res.kind != Kind::Bool) {
            LOG_ERROR(loc(where, w["condition"].Mark().line) + "`when:` condition is " + kindName(res.kind) +
                      ", not a bool");
            return -1;
        }
        const YAML::Node chosen = truthy(res) ? w["then"] : w["else"];
        // Where an item ends: before the next item, the next key of `when:`, the next
        // top-level item.
        std::vector<int> bounds = {wEnd + 1};
        for (auto it = w.begin(); it != w.end(); ++it) { bounds.push_back(it->first.Mark().line); }
        for (const char* key : {"then", "else"}) {
            if (w[key]) { for (const auto& e : w[key]) { bounds.push_back(e.Mark().line); } }
        }
        std::sort(bounds.begin(), bounds.end());
        std::vector<std::string> next(lines.begin(), lines.end());
        for (int32_t ln = wStart; ln <= wEnd && ln < nlines; ++ln) { next[ln].clear(); }
        if (chosen) {
            for (const auto& e : chosen) {
                const int32_t s = e.Mark().line;
                const int32_t col = e.Mark().column;
                const int32_t dash = col - 2;
                if (dash < 0 || s >= nlines || static_cast<int>(lines[s].size()) <= dash || lines[s][dash] != '-') {
                    LOG_ERROR(loc(where, s) + "`when:` expects each declaration of a branch as `- <key>:` "
                              "on a line of its own (spec/72 F72-13)");
                    return -1;
                }
                int32_t e2 = wEnd;
                for (int32_t b : bounds) { if (b > s) { e2 = std::min(e2, b - 1); break; } }
                for (int32_t ln = s; ln <= e2; ++ln) {
                    const std::string& src = lines[ln];
                    size_t strip = 0;
                    while (strip < static_cast<size_t>(dash) && strip < src.size() && src[strip] == ' ') { ++strip; }
                    next[ln] = src.substr(strip);
                }
            }
        }
        lines.swap(next);
        return 1;
    }
    return 0;
}

}  // namespace

// ── public ──────────────────────────────────────────────────────────────────

bool definesAdd(const std::string& spec, std::string& err) {
    const size_t eq = spec.find('=');
    if (eq == std::string::npos || eq == 0) {
        err = "--define wants <name>=<value> (spec/72 F72-1), not '" + spec + "'";
        return false;
    }
    const std::string name = spec.substr(0, eq);
    const std::string text = spec.substr(eq + 1);
    if (!validName(name)) { err = "define '" + name + "': not an aiml identifier (spec/72 F72-2)"; return false; }
    if (name.size() < 3) {
        err = "define '" + name + "': a name shorter than 3 characters (spec/49 §23, spec/72 F72-2)";
        return false;
    }
    YAML::Node v;
    try { v = YAML::Load(text); } catch (const std::exception& e) {
        err = "define '" + name + "': the value is no JSON value (" + e.what() + ")";
        return false;
    }
    if (kindOf(v) == Kind::Null) { err = "define '" + name + "': null is no value (spec/72 F72-2)"; return false; }
    std::lock_guard<std::mutex> g(g_mu);
    defines()[name] = v;
    return true;
}

std::string definesKey() {
    std::lock_guard<std::mutex> g(g_mu);
    std::string key;
    for (const auto& [name, v] : defines()) {
        YAML::Emitter em;
        em << YAML::Flow << v;
        key += name + "=" + em.c_str() + ";";
    }
    return key;
}

void definesNoteReader(const std::string& text) {
    std::lock_guard<std::mutex> g(g_mu);
    for (const auto& [name, v] : defines()) {
        if (readers().count(name) == 0 && mentions(text, name)) { readers().insert(name); }
    }
}

void definesReportUnread() {
    std::lock_guard<std::mutex> g(g_mu);
    for (const auto& [name, v] : defines()) {
        if (readers().count(name) == 0)
            LOG_WARNING("define '" + name + "' is read by no file of this compilation — a misspelt "
                        "name? (spec/72 F72-8)");
    }
}

bool applyBuildConstants(const std::string& text, const std::string& where, std::string& out, bool& changed) {
    changed = false;
    out = text;
    bool haveDefines{};
    {
        std::lock_guard<std::mutex> g(g_mu);
        haveDefines = !defines().empty();
    }
    definesNoteReader(text);
    if (!haveDefines && text.find("when") == std::string::npos) { return true; }

    std::vector<std::string> lines = splitLines(text);
    // F72-11: every top-level `when:`, also the ones a chosen branch brings.
    for (int32_t guard = 0; guard < 256; ++guard) {
        const int32_t r = resolveOneWhen(lines, where);
        if (r < 0) { return false; }
        if (r == 0) { break; }
        changed = true;
    }
    if (haveDefines) {
        YAML::Node doc;
        try { doc = YAML::Load(joinLines(lines)); } catch (const std::exception&) { doc = YAML::Node(); }
        std::map<std::string, YAML::Node> defs;
        {
            std::lock_guard<std::mutex> g(g_mu);
            defs = defines();
        }
        const std::string current = joinLines(lines);
        std::set<std::string> declared;
        if (doc.IsSequence()) {
            std::vector<int> starts;
            for (const auto& item : doc) { starts.push_back(item.Mark().line); }
            for (size_t i = 0; i < doc.size(); ++i) {
                const YAML::Node item = doc[i];
                if (!item.IsMap() || !item["decl"] || !item["decl"].IsSequence()) { continue; }
                const YAML::Node d = item["decl"];
                if (d.size() < 2 || !d[0].IsScalar() || !d[1].IsScalar()) { continue; }
                const std::string name = d[0].Scalar();
                const std::string type = d[1].Scalar();
                auto it = defs.find(name);
                if (it == defs.end()) { continue; }
                declared.insert(name);
                std::string why;
                const std::string lit = literalFor(it->second, type, why);
                if (lit.empty()) {
                    LOG_ERROR(loc(where, starts[i]) + "define '" + name + "' does not fit the declared type " +
                              type + " of '" + name + "': " + why + " (spec/72 F72-4)");
                    return false;
                }
                // F72-4: the declaration, with the define's value, const.  Its lines stay lines.
                const int32_t s = starts[i];
                const int32_t e = (i + 1 < starts.size() ? starts[i + 1] : static_cast<int>(lines.size())) - 1;
                for (int32_t ln = s; ln <= e && ln < static_cast<int>(lines.size()); ++ln) { lines[ln].clear(); }
                lines[s] = "- decl: [" + name + ", " + type + ", " + lit + ", { const: true }]";
                changed = true;
            }
        }
        // F72-3/5: the defines this file names and does not declare, appended (no line moves).
        for (const auto& [name, v] : defs) {
            if (declared.count(name) != 0 || !mentions(current, name)) { continue; }
            std::string why;
            const std::string type = inferType(v, why);
            const std::string lit = type.empty() ? "" : literalFor(v, type, why);
            if (type.empty() || lit.empty()) {
                LOG_ERROR(where + ": define '" + name + "': " + why + " (spec/72 F72-5)");
                return false;
            }
            if (!lines.empty() && !lines.back().empty()) { lines.push_back(""); }
            lines.back() = "- decl: [" + name + ", " + type + ", " + lit + ", { const: true }]";
            lines.push_back("");
            changed = true;
        }
    }
    if (changed) { out = joinLines(lines); }
    return true;
}

// ── F72-10: `if:` decided while compiling ───────────────────────────────────

namespace {

using namespace AIML::AST;

struct AstTable { std::map<std::string, CVal> values; };

bool evalExpr(const Expr* e, const AstTable& tab, CVal& out) {
    if (e == nullptr) { return false; }
    if (auto* const lit = dynamic_cast<const LiteralExpr*>(e); lit != nullptr) {
        std::string v = lit->value;
        if (lit->type == "string") {
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') { v = v.substr(1, v.size() - 2); }
            out = {Kind::String, v};
            return true;
        }
        if (lit->type == "unknown" || lit->type.empty()) {   // a plain scalar, typed later
            YAML::Node n(v);
            const Kind k = kindOf(n);
            if (k == Kind::Null || k == Kind::String) { return false; }
            out = {k, v};
            return true;
        }
        if (lit->type == "bool") { out = {Kind::Bool, v}; return true; }
        if (lit->type == "f32" || lit->type == "f64") { out = {Kind::Float, v}; return true; }
        if (!lit->type.empty() && (lit->type[0] == 'i' || lit->type[0] == 'u')) { out = {Kind::Int, v}; return true; }
        return false;
    }
    if (auto* const var = dynamic_cast<const VariableExpr*>(e); var != nullptr) {
        auto it = tab.values.find(var->name);
        if (it == tab.values.end()) { return false; }
        out = it->second;
        return true;
    }
    if (auto* const un = dynamic_cast<const UnaryExpr*>(e); un != nullptr) {
        if (un->op != "not" && un->op != "!") { return false; }
        CVal v;
        if (!evalExpr(un->operand.get(), tab, v) || v.kind != Kind::Bool) { return false; }
        out = {Kind::Bool, truthy(v) ? "false" : "true"};
        return true;
    }
    if (auto* const bin = dynamic_cast<const BinaryExpr*>(e); bin != nullptr) {
        CVal a;
        CVal b;
        bool evaluated = evalExpr(bin->lhs.get(), tab, a);
        if (evaluated) { evaluated = evalExpr(bin->rhs.get(), tab, b); }
        if (!evaluated) { return false; }
        const std::string& op = bin->op;
        if (op == "and" || op == "&&" || op == "or" || op == "||") {
            if (a.kind != Kind::Bool || b.kind != Kind::Bool) { return false; }
            const bool r = (op == "and" || op == "&&") ? (truthy(a) && truthy(b)) : (truthy(a) || truthy(b));
            out = {Kind::Bool, r ? "true" : "false"};
            return true;
        }
        if (op == "eq" || op == "neq") {
            bool comparable = true;
            const bool same = sameValue(a, b, comparable);
            if (!comparable) { return false; }
            out = {Kind::Bool, (same == (op == "eq")) ? "true" : "false"};
            return true;
        }
    }
    return false;
}

void foldBlock(BlockStmt* blk, const AstTable& tab);

void foldStmt(Stmt* s, const AstTable& tab) {
    if (s == nullptr) { return; }
    if (auto* const is = dynamic_cast<IfStmt*>(s); is != nullptr) {
        CVal v;
        if (evalExpr(is->condition.get(), tab, v) && v.kind == Kind::Bool) {
            if (truthy(v)) { is->elseBranch.reset(); }
            else if (is->thenBranch) { is->thenBranch->statements.clear(); } else {
                // No other case.
            }
        }
        foldBlock(is->thenBranch.get(), tab);
        foldBlock(is->elseBranch.get(), tab);
        return;
    }
    if (auto* const ws = dynamic_cast<WhileStmt*>(s); ws != nullptr) { foldBlock(ws->body.get(), tab); return; }
    if (auto* const ts = dynamic_cast<TryStmt*>(s); ts != nullptr) {
        foldBlock(ts->tryBlock.get(), tab);
        for (auto* b : ts->catchBodies()) { foldBlock(b, tab); }
        return;
    }
    if (auto* const bs = dynamic_cast<BlockStmt*>(s); bs != nullptr) { foldBlock(bs, tab); }
}

void foldBlock(BlockStmt* blk, const AstTable& tab) {
    if (blk != nullptr) {
        for (auto& st : blk->statements) { foldStmt(st.get(), tab); }
    }
}

}  // namespace

void foldConstantIfs(Program* prog) {
    if (prog != nullptr) {
        AstTable tab;
        for (const auto& n : prog->declarations) {
            auto* const d = dynamic_cast<DeclStmt*>(n.get());
            if (d == nullptr || !d->is_const) { continue; }
            CVal v;
            if (evalExpr(d->initialValue.get(), AstTable{}, v)) { tab.values[d->varName] = v; }
        }
        if (!tab.values.empty()) {
            for (const auto& n : prog->declarations) {
                if (auto* const f = dynamic_cast<FunctionDecl*>(n.get()); f != nullptr) { foldBlock(f->body.get(), tab); }
                else if (auto* const c = dynamic_cast<ClassDecl*>(n.get()); c != nullptr) {
                    for (auto& m : c->methods) { foldBlock(m->body.get(), tab); }
                } else {
                    // no other case
                }
            }
        }
    }
}

}  // namespace aiml
