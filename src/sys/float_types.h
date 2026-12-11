#pragma once
/*
 * float_types.h — floating-point types with a stated size (OC-0248).
 *
 * float32_t and float64_t are plain typedefs of float and double, so the
 * generated code is the same as with the basic types.  The checks below make
 * a target where float or double is not IEEE-754 binary32 / binary64 fail
 * to build instead of computing with a different format.
 * (C++23 std::float32_t from <stdfloat> is a distinct type; these are not it.)
 */
#include <float.h>
#ifdef __cplusplus
#include <limits>
#endif

typedef float  float32_t;
typedef double float64_t;

#ifdef __cplusplus
static_assert(sizeof(float32_t) == 4 && std::numeric_limits<float32_t>::is_iec559 && std::numeric_limits<float32_t>::digits == 24,
              "float32_t must be IEEE-754 binary32");
static_assert(sizeof(float64_t) == 8 && std::numeric_limits<float64_t>::is_iec559 && std::numeric_limits<float64_t>::digits == 53,
              "float64_t must be IEEE-754 binary64");
#else
_Static_assert(sizeof(float32_t) == 4 && FLT_MANT_DIG == 24, "float32_t must be IEEE-754 binary32");
_Static_assert(sizeof(float64_t) == 8 && DBL_MANT_DIG == 53, "float64_t must be IEEE-754 binary64");
#endif
