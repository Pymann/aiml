#pragma once
#include <cstdint>
// ascii_ctype.h — character classes and case mapping for ASCII (OC-0372).
//
// The <cctype> functions depend on the current locale and are undefined for
// values that are neither EOF nor representable as unsigned char.  aiml never
// calls setlocale, so the runtime and the compiler always run in the "C"
// locale, where these classes are exactly the ASCII ones below; the helpers
// give the same results without the locale and accept any int.
// They return int (0 or 1) like their <cctype> counterparts, so a call site
// keeps its `!= 0` test.  int32_t is int on every target aiml builds for.

namespace aiml {

inline int32_t ascii_isdigit(int32_t c) { return (c >= '0' && c <= '9') ? 1 : 0; }
inline int32_t ascii_isupper(int32_t c) { return (c >= 'A' && c <= 'Z') ? 1 : 0; }
inline int32_t ascii_islower(int32_t c) { return (c >= 'a' && c <= 'z') ? 1 : 0; }
inline int32_t ascii_isalpha(int32_t c) { return (ascii_isupper(c) != 0 || ascii_islower(c) != 0) ? 1 : 0; }
inline int32_t ascii_isalnum(int32_t c) { return (ascii_isalpha(c) != 0 || ascii_isdigit(c) != 0) ? 1 : 0; }
inline int32_t ascii_isxdigit(int32_t c) {
    return (ascii_isdigit(c) != 0 || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) ? 1 : 0;
}
// ' ', '\t', '\n', '\v', '\f', '\r'
inline int32_t ascii_isspace(int32_t c) { return (c == ' ' || (c >= '\t' && c <= '\r')) ? 1 : 0; }
inline int32_t ascii_tolower(int32_t c) { return ascii_isupper(c) != 0 ? c + ('a' - 'A') : c; }
inline int32_t ascii_toupper(int32_t c) { return ascii_islower(c) != 0 ? c - ('a' - 'A') : c; }

}  // namespace aiml
