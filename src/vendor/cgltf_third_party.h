/*
 * cgltf -- third-party code (THIRD_PARTY.md), vendored verbatim in src/vendor/cgltf.h.
 *
 * AIML's own sources include the library through this header only.  The pragma marks the
 * vendored header as a system header: compilers and static analysis (Oculus,
 * .github/workflows/oculus.yml) treat it like any other third-party library and
 * do not report on code AIML does not maintain.  Implementation macros such as
 * CGLTF_IMPLEMENTATION are defined by the including file before this header.
 */
#pragma once
#pragma GCC system_header

#include "cgltf.h"
