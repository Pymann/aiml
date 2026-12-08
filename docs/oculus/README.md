# Oculus static-analysis audit

Triage of the **Oculus** static-analysis run over the aiml tree, plus the fixes
applied on this branch (`oculus/fixes-2`). Report analysed: the run of
2026-12-08 06:32 (Oculus pinned to the version with its own false positives
fixed; generated on masterv2).

Oculus is a **high-integrity C++ coding-standard checker** (MISRA / AUTOSAR-style
`OC-0xxx` rules). It reports **conformance deviations**, not security
vulnerabilities: the overwhelming majority of findings are stylistic (single
return point, braces around every body, explicit-Boolean conditions, fixed-width
integer typedefs, cast spelling, comment density…). Oculus "error" severity means
"mandatory rule", not "bug" — the single biggest `error` rule is *"put this
one-statement body in braces"*.

## Files

| File | What it is |
|------|------------|
| `README.md` | this overview |
| `ISSUES.md` | triaged issue list — totals, severity split, top rules/files, triage buckets |
| `FALSE-POSITIVES.md` | findings that are false positives / not-applicable, per category, with reasoning |
| `FIXED.md` | the concrete fixes applied |
| `rule-catalog.tsv` | machine-readable: `count · severity · rule · description`, all 155 rules |
| `issues-by-file-rule.tsv` | machine-readable: `count · severity · rule · file`, every (file, rule) pair |

The raw 36 MB `oculus-aiml.json` / 14 MB `.html` are **not** committed (too large);
the two TSVs are the lossless aggregation.

## Headline numbers

- **84,652** findings — 43,412 `error`, 39,366 `warn`, 1,874 `info`.
- **155** rules across **201** files.
- **~31% (25,862)** are inside **vendored third-party single-header libraries**
  (`src/vendor/miniaudio.h` 22,163, `src/vendor/cgltf.h` 2,426,
  `src/core/yyjson.h` 1,273) — not our code to restyle. `FALSE-POSITIVES.md §1`.
- Most of the remainder is a handful of **subjective style rules**
  (single-return, braces, const-everywhere, fixed-width types, cast spelling)
  that a general-purpose C++17/LLVM codebase deliberately does not follow.
- A small **genuinely-reviewable** residue (uninitialised variables, float `==`,
  int→float narrowing, alignment casts) is called out in `ISSUES.md §4d`.

## Caveat on the fixes

aiml cannot be compiled in the environment where this triage was done (no
LLVM-23 toolchain). Every change on this branch is therefore restricted to edits
that are **provably compilation-safe and semantics-preserving by inspection** —
wrapping single-statement `if`/`else` bodies in braces (`OC-0109`). No risky
"fixes" (const-propagation, cast rewrites, type changes) were applied blind.
See `FIXED.md`.

> The earlier Oculus triage (closed PR #60) ran against an older report on
> `master`; it was superseded by this one, which is on masterv2. The 43 OC-0109
> brace fixes from that effort already landed on masterv2 via PR #54, so this
> report (generated before that merge) still lists them; this branch fixes a
> *fresh* set in other files.
