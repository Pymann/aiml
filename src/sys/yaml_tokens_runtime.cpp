// yaml_tokens_runtime.cpp — spec/60 §... `yaml.tokens`, separate from
// yaml_runtime.cpp.
//
// Reason for the separate compilation unit: the lexer needs **no**
// yaml-cpp, the rest of the namespace does.  That way exactly this
// part can be built for WASM as well — and it had to be, because the cosmos UI
// does its pipeline highlighting with it and the client otherwise does not link with
// `undefined symbol: aiml_yaml_tokens` (measured 2026-10-12).
#include "yaml_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"

#include <array>
#include <cstdint>
#include <string>

/* ── spec/60: yaml.tokens — error-tolerant lexer for highlighting ─────────────
 *
 * Deliberately NOT a parser: while typing the text is almost always invalid, and exactly
 * then the highlighting is needed.  A parser delivers nothing at all there and
 * also discards comments, which have to be coloured.
 *
 * Contract (spec/60): never a failure, byte offsets, non-overlapping and
 * in order, line-local (no token spans a \n), no semantics —
 * `key` means "scalar before a ':'", not "valid mapping key". */
namespace {
struct AimlI32ListRaw { int32_t size; int32_t capacity; int32_t* data; };

void tok_push(AimlI32ListRaw* l, int32_t v) {
    if (l == nullptr) { return; }
    if (l->size >= l->capacity) {
        const int32_t cap = l->capacity > 0 ? l->capacity * 2 : 16;
        int32_t* const nd = static_cast<int32_t*>(aiml::rt::mem_resize(l->data, static_cast<size_t>(cap) * sizeof(int32_t)));
        if (nd == nullptr) { return; }
        l->data = nd; l->capacity = cap;
    }
    l->data[l->size] = v; ++l->size;
}
void emit(AimlI32ListRaw* l, int32_t start, int32_t len, int32_t kind) {
    if (!(len <= 0)) {
        tok_push(l, start); tok_push(l, len); tok_push(l, kind);
    }
}

enum class YamlTokKind : int32_t {
    kTokText = 0, kTokComment = 1, kTokKey = 2, kTokString = 3, kTokNumber = 4,
    kTokKeyword = 5, kTokPunct = 6, kTokAnchor = 7, kTokTag = 8, kTokDirective = 9
};

bool is_punct(char c) {
    return c == '-' || c == ':' || c == ',' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '?';
}
bool scalar_is_number(const std::string& s) {
    if (s.empty()) { return false; }
    size_t i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    if (i >= s.size()) { return false; }
    bool digit = false;
    bool dot = false;
    for (; i < s.size(); ++i) {
        if (s[i] >= '0' && s[i] <= '9') { digit = true; continue; }
        if (s[i] == '.' && !dot) { dot = true; continue; }
        return false;
    }
    return digit;
}
bool scalar_is_keyword(const std::string& s) {
    static std::array<const char*, 14> kw = {"true","false","null","~","yes","no","on","off",
                               "True","False","Null","TRUE","FALSE","NULL"};
    for (const char* k : kw) { if (s == k) { return true; } }
    return false;
}
/* A scalar [st, e) of the line: a key when it is the line's first scalar and a ':'
   follows (colon_follows).  An empty one emits nothing. */
void emit_scalar(AimlI32ListRaw* out, const std::string& src, int32_t st, int32_t e,
                 bool colon_follows, bool& key_done) {
    if (e > st) {
        const std::string word = src.substr(static_cast<size_t>(st), static_cast<size_t>((e - st)));
        int32_t kind = static_cast<int32_t>(YamlTokKind::kTokText);
        if (!key_done && colon_follows) { kind = static_cast<int32_t>(YamlTokKind::kTokKey); }
        else if (scalar_is_number(word))  { kind = static_cast<int32_t>(YamlTokKind::kTokNumber); }
        else if (scalar_is_keyword(word)) { kind = static_cast<int32_t>(YamlTokKind::kTokKeyword); } else {
            // No other case.
        }
        emit(out, st, e - st, kind);
        key_done = true;
    }
}
} // namespace

extern "C" int32_t aiml_yaml_tokens(const char* text, void* out_list) {
    AimlI32ListRaw* const out = static_cast<AimlI32ListRaw*>(out_list);
    if (text == nullptr || out == nullptr) { return 0; }
    const std::string src(text);
    const int32_t n = static_cast<int32_t>(src.size());
    int32_t i = 0;
    while (i < n) {
        /* One line at a time — that way no token can span a \n. */
        int32_t line_end = i;
        while (line_end < n && src[static_cast<size_t>(line_end)] != '\n') { ++line_end; }
        int32_t p = i;
        bool key_done = false;   /* the first scalar of the line can be a key */

        /* Directives and document markers apply to the whole line. */
        int32_t ws = p;
        while (ws < line_end && (src[static_cast<size_t>(ws)] == ' ' || src[static_cast<size_t>(ws)] == '\t')) { ++ws; }
        const bool directive = ws < line_end && (src[static_cast<size_t>(ws)] == '%' ||
                                                 src.compare(static_cast<size_t>(ws), 3, "---") == 0 ||
                                                 src.compare(static_cast<size_t>(ws), 3, "...") == 0);
        if (directive) {
            emit(out, ws, line_end - ws, static_cast<int32_t>(YamlTokKind::kTokDirective));
        }

        while (!directive && p < line_end) {
            const char c = src[static_cast<size_t>(p)];
            /* A '-' directly before a digit belongs to the number, not to the dash. */
            const bool neg = c == '-' && p + 1 < line_end &&
                             src[static_cast<size_t>(p)+1] >= '0' && src[static_cast<size_t>(p)+1] <= '9';
            if (c == ' ' || c == '\t') {
                ++p;
            } else if (c == '#') {
                emit(out, p, line_end - p, static_cast<int32_t>(YamlTokKind::kTokComment));
                break;
            } else if (c == '\'' || c == '"') {
                const char q = c; const int32_t st = p; ++p;
                while (p < line_end) {
                    if (src[static_cast<size_t>(p)] == '\\' && q == '"') { p += 2; }
                    else if (src[static_cast<size_t>(p)] == q) { ++p; break; }
                    else { ++p; }
                }
                if (p > line_end) { p = line_end; }   /* an open string ends at the line */
                emit(out, st, p - st, static_cast<int32_t>(YamlTokKind::kTokString));
                key_done = true;
            } else if (c == '&' || c == '*') {
                const int32_t st = p; ++p;
                while (p < line_end && !is_punct(src[static_cast<size_t>(p)]) &&
                       src[static_cast<size_t>(p)] != ' ' && src[static_cast<size_t>(p)] != '\t') { ++p; }
                emit(out, st, p - st, static_cast<int32_t>(YamlTokKind::kTokAnchor));
                key_done = true;
            } else if (c == '!') {
                const int32_t st = p; ++p;
                while (p < line_end && src[static_cast<size_t>(p)] != ' ' && src[static_cast<size_t>(p)] != '\t' &&
                       !is_punct(src[static_cast<size_t>(p)])) { ++p; }
                emit(out, st, p - st, static_cast<int32_t>(YamlTokKind::kTokTag));
                key_done = true;
            } else if (is_punct(c) && !neg) {
                emit(out, p, 1, static_cast<int32_t>(YamlTokKind::kTokPunct));
                ++p;
            } else {
                /* Scalar up to the next separator.  The leading '-' of a negative
                   number is taken along — otherwise the loop stalls (it is punctuation)
                   and the outer loop reads the same character again forever. */
                const int32_t st = p;
                if (neg) { ++p; }
                while (p < line_end && !is_punct(src[static_cast<size_t>(p)]) && src[static_cast<size_t>(p)] != '#') { ++p; }
                int32_t e = p;
                while (e > st && (src[static_cast<size_t>(e)-1] == ' ' || src[static_cast<size_t>(e)-1] == '\t')) { --e; }
                const bool colon_follows = p < line_end && src[static_cast<size_t>(p)] == ':';
                emit_scalar(out, src, st, e, colon_follows, key_done);
            }
        }
        i = line_end + 1;
    }
    return out->size / 3;
}
