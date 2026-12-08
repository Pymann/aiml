# Oculus findings — false positives and not-applicable rules

This file records the categories of findings that should **not** be treated as
defects in aiml, with the reasoning, so a reviewer can discount them rather than
re-triage 84k rows.

None of them is a false positive of Oculus itself: in every category the rule
fires on code that really is written the way the rule describes (the Oculus
false positives found on aiml were fixed in Oculus with tests, oculus#2 to #5).
The categories are code aiml does not maintain (§1), rules aiml does not adopt
(§2) and constructs that are deliberate in a compiler runtime (§3).

---

## 1. Vendored third-party single-header libraries — **25,862 findings (~31%)**

Upstream libraries vendored verbatim. We do not restyle them — it would make
upstream syncs impossible and introduce bugs for zero gain. Their findings are
not aiml's to fix.

| File | Findings | Upstream |
|------|---------:|----------|
| `src/vendor/miniaudio.h` | 22,163 | miniaudio (mackron) — single-header audio |
| `src/vendor/cgltf.h` | 2,426 | cgltf (jkuhlmann) — single-header glTF loader |
| `src/core/yyjson.h` | 1,273 | yyjson (ibireme) — single-header JSON |

Tell-tale markers: `OC-0081` fires on *"...via macro CGLTF_PTRFIXUP"* (cgltf's own
pointer-fixup macro); `OC-0331` (external-linkage symbol in a header, e.g.
`ma_version`) is miniaudio's single-header design.

**Done on this branch:** aiml's sources include the three libraries through
wrapper headers (`src/vendor/miniaudio_third_party.h`,
`src/vendor/cgltf_third_party.h`, `src/core/yyjson_third_party.h`) that carry
`#pragma GCC system_header`. Clang and GCC then treat the vendored header as a
system header, exactly like the pinned packages in `__exodus_cache` that the
Oculus workflow already passes as `-isystem`, and Oculus neither checks nor
reports it. The vendored files stay verbatim. Cost: one `OC-0363` (pragma) per
wrapper, a deliberate and documented deviation.

---

## 2. Subjective house-style rules aiml does not adopt — not-applicable

MISRA/AUTOSAR stylistic mandates. aiml is a general-purpose C++17 compiler on
LLVM and intentionally follows a different style. The findings are "true" (the
code is written that way) but represent **no defect** and should not be "fixed".

| Rule | Mandate | Why N/A for aiml |
|------|---------|------------------|
| OC-0108 (10,544) | one `return` per function | early-return is standard, clearer, LLVM-idiomatic |
| OC-0260 (8,953) | `const` on every unmodified local | not aiml's convention; huge churn, no correctness gain |
| OC-0103 (7,964) | explicit-Boolean conditions | `if (ptr)` / `if (!v.empty())` are idiomatic and safe |
| OC-0248 (7,197) | fixed-width typedefs instead of `int`/`size_t` | `int`/`size_t` are correct and portable here |
| OC-0262 (2,497) | nothing in the global namespace | mostly C-linkage runtime shims that must be global |
| OC-0346 | one object per declaration | cosmetic |
| OC-0388 | comment-density quota | an arbitrary ratio, not a correctness property |
| OC-0384 (114) | ≤ 6 parameters | some runtime entry points legitimately take more |
| OC-0383 (547) | ≤ 4 nesting levels | an advisory metric |
| OC-0349 | `enum class` over unscoped `enum` | changing would break intended implicit conversions |

---

## 3. Rules that fire on legitimate compiler/runtime idioms — mostly FP

aiml is a compiler with a C-ABI runtime and FFI. The constructs these rules ban
are exactly what such code is built from.

| Rule | Banned construct | Why legitimate here |
|------|------------------|---------------------|
| OC-0254 (7,522) | C-style casts | LLVM uses `cast<>`/`dyn_cast<>`; many are already correct |
| OC-0253 | base→derived downcast | the LLVM RTTI (`isa`/`cast`) idiom |
| OC-0133 (1,521) | pointer `+` arithmetic | required for buffer/codegen work |
| OC-0078 | function-pointer casts | `dlsym`/FFI trampolines |
| OC-0167 | `fprintf`/stdio | diagnostics and tooling output |
| OC-0162/0366 | `free`/`new`/`delete` | runtime allocator and C-ABI boundaries |
| OC-0373 | `memcpy` | moving POD buffers; correct and fast |
| OC-0364 | `strcmp` | parsing C strings at the ABI edge |
| OC-0169 | `getenv` | reading config/CA/token env vars by design |
| OC-0325 | `errno` | unavoidable at syscall/libc boundaries |

Worth a *spot-check* (a C-style cast can hide a real `reinterpret_cast` mistake)
but not defects as a class.

---

## 4. Rules that are **not** false positives

The bucket in `ISSUES.md §4d` (uninitialised variables, float `==`, int→float
narrowing, alignment-increasing casts, repeated mutation of one object, early
loop exits) is **not** listed here. Those can be real and deserve a human pass.
This file is only the discount list.

---

## Summary

Of 84,652 findings, roughly:

- **~31%** vendored code (§1) — not aiml's code; no longer reported.
- **~45%** subjective style not adopted by aiml (§2) — not defects.
- **~20%** idiomatic systems/compiler constructs (§3) — not defects as a class.
- **a low-single-digit %** genuinely worth reviewing (`ISSUES.md §4d`).

The actionable real-defect surface is a few hundred findings at most, not 84k.
