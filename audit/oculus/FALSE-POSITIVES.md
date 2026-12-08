# Oculus findings — false positives and not-applicable rules

The user explicitly warned that the report contains false positives. This file
records the categories that should **not** be treated as defects, with the
reasoning, so a reviewer can discount them instead of re-triaging 80k rows.

"False positive" here is used broadly: either the tool is wrong, or the rule is a
coding-standard deviation that aiml has deliberately not adopted and that carries
no correctness meaning.

---

## 1. Vendored third-party single-header libraries — **25,829 findings (32.2%)**

These files are upstream libraries vendored verbatim. We do not restyle them;
doing so would make upstream syncs impossible and introduce bugs for zero gain.
**All findings in them are false positives for our purposes.**

| File | Findings | Upstream |
|------|---------:|----------|
| `src/vendor/miniaudio.h` | 22,130 | miniaudio (mackron) — single-header audio |
| `src/vendor/cgltf.h` | 2,426 | cgltf (jkuhlmann) — single-header glTF loader |
| `src/core/yyjson.h` | 1,273 | yyjson (ibireme) — single-header JSON |

A tell-tale marker: `OC-0081` fires 93× as *"cast between an object pointer and
an integer (via macro CGLTF_PTRFIXUP)"* — that is cgltf's own pointer-fixup
macro, not aiml code. `OC-0331` (1,189×, external-linkage symbol in a header,
e.g. `ma_version`) is miniaudio's single-header design.

**Recommended action:** add these paths to an Oculus suppression/baseline file so
they stop dominating the report. They are not in aiml's authorship.

---

## 2. Subjective house-style rules aiml does not adopt — not-applicable

These are MISRA/AUTOSAR stylistic mandates. aiml is a general-purpose C++17
compiler built on LLVM; it intentionally follows a different style. The findings
are "true" (the code really is written that way) but represent **no defect** and
should not be "fixed".

| Rule | Mandate | Why N/A for aiml |
|------|---------|------------------|
| OC-0108 (10,454) | one `return` per function | early-return is standard, clearer, and LLVM-idiomatic |
| OC-0260 (8,833) | `const` on every unmodified local | not aiml's convention; huge churn, zero correctness gain |
| OC-0103 (7,913) | explicit-Boolean conditions (`ptr != nullptr`) | `if (ptr)` / `if (!v.empty())` are idiomatic and safe |
| OC-0248 (7,182) | fixed-width typedefs instead of `int`/`size_t` | `int`/`size_t` are correct and portable here |
| OC-0262 (2,491) | nothing in the global namespace | largely C-linkage runtime shims (`AimlListRaw`) that must be global |
| OC-0346 (557) | one object per declaration | cosmetic |
| OC-0388 | comment-density quota | an arbitrary ratio, not a correctness property |
| OC-0384 (114) | ≤ 6 parameters | some runtime entry points legitimately take more |
| OC-0383 (547) | ≤ 4 nesting levels | an advisory metric |
| OC-0349 | `enum class` over unscoped `enum` | changing would break intended implicit conversions |

---

## 3. Rules that fire on legitimate compiler/runtime idioms — mostly FP

aiml is a compiler with a C-ABI runtime and FFI. The constructs these rules ban
are exactly the ones such code is built from.

| Rule | Banned construct | Why it is legitimate here |
|------|------------------|---------------------------|
| OC-0254 (5,720) | C-style casts | LLVM uses `cast<>`/`dyn_cast<>`; many are already correct |
| OC-0253 (733) | base→derived downcast | the LLVM RTTI (`isa`/`cast`) idiom |
| OC-0133 (1,516) | pointer `+` arithmetic | required for buffer/codegen work |
| OC-0078 (1,261) | function-pointer casts | `dlsym`/FFI trampolines need them |
| OC-0167 (638) | `fprintf`/stdio | diagnostics and tooling output |
| OC-0162/0366 (639) | `free`/`new`/`delete` | runtime allocator and C-ABI boundaries |
| OC-0373 (231) | `memcpy` | moving POD buffers; correct and fast |
| OC-0364 (239) | `strcmp` | parsing C strings at the ABI edge |
| OC-0169 (76) | `getenv` | reading config/CA/token env vars by design |
| OC-0325 (67) | `errno` | unavoidable at syscall/libc boundaries |

These warrant a *spot-check* (a C-style cast can hide a real `reinterpret_cast`
mistake) but are not defects as a class.

---

## 4. Rules that are **not** false positives

For completeness: the bucket in `ISSUES.md §4d` (uninitialised variables, float
`==`, int→float narrowing, alignment-increasing casts, repeated mutation of one
object, early loop exits) is **not** listed here. Those can be real and deserve a
human pass. This file is only the discount list.

---

## Summary

Of 80,223 findings, roughly:

- **~32%** vendored code (§1) — hard false positives.
- **~45%** subjective style not adopted by aiml (§2) — not defects.
- **~20%** idiomatic systems/compiler constructs (§3) — not defects as a class.
- **a low-single-digit %** genuinely worth reviewing (`ISSUES.md §4d`).

The actionable, real-defect surface is a few hundred findings at most, not 80k.
