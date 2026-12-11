#include <array>
#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "string_runtime.h"
#include "arg_dump_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <math.h>
#include <float.h>

// spec/61 §4: string struct fields must be aiml-MANAGED strings (with an AimlStrHeader) so the
// owner's teardown (fre → aiml_str_decref) can read the rc header at (s - 8). A libc strdup'd /
// string-literal value has no header → the decref reads 8 bytes out of bounds.

// A token that is a flag: one or two dashes, then a name — a letter or '_', followed by
// letters, digits, '_' or '-' — optionally "=value".  Anything else is a value or a
// positional token: "-3" and "-0.5" (numbers), "-Flies(Tweety)" (a negated fact),
// "--5 + 1" (an expression), "-" (stdin by convention).  "--" alone is handled by the caller.
namespace {
static int32_t is_flag(const char* s) {
    int32_t ret_val{};
    bool ret_found = false;
    if (s == nullptr || s[0] != '-') {
        ret_val = 0;
    } else {
        const char* p = &s[1];
        if (*p == '-') { p++; }
        if (!(aiml::ascii_isalpha(static_cast<unsigned char>(*p)) != 0 || *p == '_')) {
            ret_val = 0;
        } else {
            for (p++; *p != 0 && *p != '='; p++) {
                if (!(aiml::ascii_isalnum(static_cast<unsigned char>(*p)) != 0 || *p == '_' || *p == '-')) { ret_val = 0; ret_found = true; break; }
            }
            if (!ret_found) {
                ret_val = 1;
            }
        }
    }
    return ret_val;
}
}  // namespace

namespace {
static void fail_value(const char* arg, const char* what, const char* got) {
    if (got != nullptr) {
        aiml::rt::err_print("InvalidArgumentException: flag '%s' expects %s, got '%s'\n", arg, what, got);
    }
    else {
        aiml::rt::err_print("InvalidArgumentException: flag '%s' expects %s\n", arg, what);
    }
    exit(1);
}

// The whole token must be a number: "12" yes; "12abc", "", " 12" and "abc" no.
static long long parse_int_or_fail(const char* arg, const char* value) {
    char* end = nullptr;
    if (*value == 0 || aiml::ascii_isspace(static_cast<unsigned char>(*value)) != 0) { fail_value(arg, "an integer", value); }
    aiml::rt::set_last_error(0);   // right before the call: any library call in between may set errno
    const long long v = aiml::rt::text_to_long_long(value, &end, 10);
    if (aiml::rt::last_error() == ERANGE || *end != 0) { fail_value(arg, "an integer", value); }
    return v;
}

// Unsigned: no sign, the full u64 range.
static unsigned long long parse_uint_or_fail(const char* arg, const char* value) {
    char* end = nullptr;
    if (*value == 0 || aiml::ascii_isspace(static_cast<unsigned char>(*value)) != 0 || *value == '-') { fail_value(arg, "a non-negative integer", value); }
    aiml::rt::set_last_error(0);
    const unsigned long long v = aiml::rt::text_to_ulong_long(value, &end, 10);
    if (aiml::rt::last_error() == ERANGE || *end != 0) { fail_value(arg, "a non-negative integer", value); }
    return v;
}

// A real: overflow is an error, underflow to a subnormal or 0 is a valid value.
static float64_t parse_real_or_fail(const char* arg, const char* value) {
    char* end = nullptr;
    if (*value == 0 || aiml::ascii_isspace(static_cast<unsigned char>(*value)) != 0) { fail_value(arg, "a number", value); }
    aiml::rt::set_last_error(0);
    const float64_t v = aiml::rt::text_to_double(value, &end);
    if ((aiml::rt::last_error() == ERANGE && (v == HUGE_VAL || v == -HUGE_VAL)) || *end != 0) { fail_value(arg, "a number", value); }
    return v;
}

// "--foo-bar=v" → name "foo_bar" in buf, *value = "v" (or NULL without '=').
static void split_flag(const char* arg, char* buf, int32_t bufsz, const char** value) {
    const char* src = &arg[1];
    if (*src == '-') { src++; }
    int32_t i = 0;
    *value = nullptr;
    while (*src != 0 && i < bufsz - 1) {
        if (*src == '=') { *value = &src[1]; break; }
        buf[i] = (*src == '-') ? '_' : *src;
        ++i;
        src++;
    }
    buf[i] = '\0';
}

static void set_int(char* field, int32_t code, long long v) {
    switch (code) {
        case ARG_I8: case ARG_BOOL: *reinterpret_cast<int8_t*>(field) = static_cast<int8_t>(v); break;
        case ARG_I16: *reinterpret_cast<int16_t*>(field) = static_cast<int16_t>(v); break;
        case ARG_I64: *reinterpret_cast<int64_t*>(field) = static_cast<int64_t>(v); break;
        default: *reinterpret_cast<int32_t*>(field) = static_cast<int32_t>(v); break;
    }
}

static void set_uint(char* field, int32_t code, unsigned long long v) {
    switch (code) {
        case ARG_U8: *reinterpret_cast<uint8_t*>(field) = static_cast<uint8_t>(v); break;
        case ARG_U16: *reinterpret_cast<uint16_t*>(field) = static_cast<uint16_t>(v); break;
        case ARG_U64: *reinterpret_cast<uint64_t*>(field) = static_cast<uint64_t>(v); break;
        default: *reinterpret_cast<uint32_t*>(field) = static_cast<uint32_t>(v); break;
    }
}

static void* list_of(char* field, int32_t code) {
    return code == ARG_LIST_HANDLE ? *reinterpret_cast<void**>(field) : static_cast<void*>(field);
}
}  // namespace

void aiml_arg_dump_impl(void*        struct_ptr,
                        const char** names,
                        const int32_t*   types,
                        const int32_t*   offsets,
                        int32_t          num_fields,
                        const char*  struct_name,
                        int32_t          argc,
                        char**       argv) {
    aiml_arg_dump_impl2(struct_ptr, names, types, offsets, num_fields, struct_name, argc, argv, nullptr);
}

void aiml_arg_dump_impl2(void*        struct_ptr,
                         const char** names,
                         const int32_t*   types,
                         const int32_t*   offsets,
                         int32_t          num_fields,
                         const char*  struct_name,
                         int32_t          argc,
                         char**       argv,
                         const char** real_names) {
    std::array<char, 512> name{};
    int32_t positional = -1;                       // field collecting positional tokens
    int32_t given = -1;                            // field collecting the names of the fields set (F23-64)
    for (int32_t fi = 0; fi < num_fields; fi++) {
        const int32_t is_list = types[fi] == ARG_LIST_HANDLE || types[fi] == ARG_LIST_INLINE;
        if (is_list != 0 && aiml::rt::str_compare(names[fi], "positional") == 0) {
            positional = fi;
        }
        if (is_list != 0 && real_names != nullptr && real_names[fi] != nullptr && aiml::rt::str_compare(real_names[fi], "given") == 0) {
            given = fi;
        }
    }
    char* const recorded = static_cast<char*>(aiml::rt::mem_alloc_zeroed(num_fields > 0 ? static_cast<size_t>(num_fields) : 1, 1));
    int32_t flags_done = 0;
    for (int32_t argi = 1; argi < argc; argi++) {
        const char* const arg = argv[argi];
        if (arg == nullptr) { continue; }
        if (flags_done == 0 && aiml::rt::str_compare(arg, "--") == 0) { flags_done = 1; continue; }
        if (flags_done != 0 || is_flag(arg) == 0) {
            if (positional >= 0) {
                char* const field = &static_cast<char*>(struct_ptr)[offsets[positional]];
                void* const list = list_of(field, types[positional]);
                if (list != nullptr) { aiml_list_push_str_copy(list, arg, aiml::rt::str_length(arg)); }
            }
            continue;
        }
        const char* inline_value = nullptr;
        split_flag(arg, name.data(), static_cast<int>(sizeof(name)), &inline_value);
        int32_t fi = 0;
        while (fi < num_fields && (types[fi] == ARG_SKIP || fi == positional || fi == given || aiml::rt::str_compare(name.data(), names[fi]) != 0)) { fi++; }
        if (fi == num_fields) {
            aiml::rt::err_print("UnknownArgumentException: unknown flag '%s'", arg);
            if (struct_name != nullptr && struct_name[0] != 0) { aiml::rt::err_print(" (expected fields of %s)", struct_name); }
            aiml::rt::err_print("\n");
            exit(1);
        }
        char* const field = &static_cast<char*>(struct_ptr)[offsets[fi]];
        const int32_t code = types[fi];
        const char* const next = (argi + 1 < argc) ? argv[argi + 1] : nullptr;
        // the value: "=v", else the next token (consumed) unless the field is a switch.
        // Only a bool is a switch; every other field needs its value — a missing one is an
        // error, never a silent 1 or "" (F23-61), so a forgotten number cannot slip through.
        const char* value = inline_value;
        // "--" is never a value: it ends the flags, so a flag right before it lacks its value
        if (value == nullptr && code != ARG_BOOL && next != nullptr && aiml::rt::str_compare(next, "--") != 0 && is_flag(next) == 0) { value = next; argi++; }
        switch (code) {
            case ARG_BOOL: {
                int32_t on = 1;
                if (value != nullptr) {
                    if (aiml::rt::str_compare(value, "1") == 0 || aiml::rt::str_compare(value, "true") == 0) { on = 1; }
                    else if (aiml::rt::str_compare(value, "0") == 0 || aiml::rt::str_compare(value, "false") == 0) { on = 0; }
                    else { fail_value(arg, "0, 1, true or false", value); }
                }
                set_int(field, code, on);
                break;
            }
            case ARG_I8: case ARG_I16: case ARG_I32: case ARG_I64: {
                if (value == nullptr) { fail_value(arg, "an integer", nullptr); }
                const long long v = parse_int_or_fail(arg, value);
                if ((code == ARG_I8  && (v < INT8_MIN  || v > INT8_MAX)) ||
                    (code == ARG_I16 && (v < INT16_MIN || v > INT16_MAX)) ||
                    (code == ARG_I32 && (v < INT32_MIN || v > INT32_MAX))) {
                    fail_value(arg, "an integer in range of the field", value);
                }
                set_int(field, code, v);
                break;
            }
            case ARG_U8: case ARG_U16: case ARG_U32: case ARG_U64: {
                if (value == nullptr) { fail_value(arg, "a non-negative integer", nullptr); }
                const unsigned long long v = parse_uint_or_fail(arg, value);
                if ((code == ARG_U8  && v > UINT8_MAX) ||
                    (code == ARG_U16 && v > UINT16_MAX) ||
                    (code == ARG_U32 && v > UINT32_MAX)) {
                    fail_value(arg, "an integer in range of the field", value);
                }
                set_uint(field, code, v);
                break;
            }
            case ARG_F32: {
                if (value == nullptr) { fail_value(arg, "a number", nullptr); }
                const float64_t v = parse_real_or_fail(arg, value);
                // finite but beyond float: an error, not inf (the cast would be undefined)
                if (isfinite(v) && fabs(v) > FLT_MAX) { fail_value(arg, "a number in range of the field", value); }
                *reinterpret_cast<float*>(field) = static_cast<float>(v);
                break;
            }
            case ARG_F64:
                if (value == nullptr) { fail_value(arg, "a number", nullptr); }
                *reinterpret_cast<double*>(field) = parse_real_or_fail(arg, value);
                break;
            case ARG_STRING:
                if (value == nullptr) { fail_value(arg, "a value", nullptr); }
                // the field holds its default (an aiml-managed string): release it first
                aiml_str_decref(*reinterpret_cast<char**>(field));
                *reinterpret_cast<char**>(field) = aiml_str_dup(value);
                break;
            case ARG_LIST_HANDLE: case ARG_LIST_INLINE: {
                if (value == nullptr) { fail_value(arg, "a value", nullptr); }
                void* const list = list_of(field, code);           // --name.data() v repeats: each v is appended
                if (list != nullptr) { aiml_list_push_str_copy(list, value, aiml::rt::str_length(value)); }
                break;
            }
            default: break;
        }
        // F23-64: the field was set from the command line (a malformed value exited above)
        if (given >= 0 && recorded != nullptr && recorded[fi] == 0) {
            recorded[fi] = 1;
            char* const gfield = &static_cast<char*>(struct_ptr)[offsets[given]];
            void* const glist = list_of(gfield, types[given]);
            const char* const real = (real_names != nullptr && real_names[fi] != nullptr) ? real_names[fi] : names[fi];
            if (glist != nullptr) { aiml_list_push_str_copy(glist, real, aiml::rt::str_length(real)); }
        }
    }
    aiml::rt::mem_release(recorded);
}
