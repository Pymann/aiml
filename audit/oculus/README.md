# Oculus static-analysis audit

This directory holds the triage of an **Oculus** static-analysis run over the aiml
tree, plus the fixes applied on this branch (`audit/oculus-fixes`).

Oculus is a **high-integrity C++ coding-standard checker** (MISRA / AUTOSAR-style
rules, `OC-0xxx`). It reports **conformance deviations**, not security
vulnerabilities: the overwhelming majority of findings are stylistic (single
return point, braces around every body, explicit-Boolean conditions, fixed-width
integer typedefs, cast spelling, comment density, …). Treat the raw count as a
style-conformance score, not a bug count.

## Files

| File | What it is |
|------|------------|
| `README.md` | this overview |
| `ISSUES.md` | the triaged issue list — totals, severity split, full rule catalog, top files, and how the findings were bucketed |
| `FALSE-POSITIVES.md` | findings that are false positives or not-applicable, with the reasoning, per category |
| `FIXED.md` | the concrete fixes applied on this branch |
| `rule-catalog.tsv` | machine-readable: `count · severity · rule · description` for all 155 rules |
| `issues-by-file-rule.tsv` | machine-readable: `count · severity · rule · file` for every (file, rule) pair |

The raw 33 MB `oculus-aiml.json` / 14 MB `oculus-aiml.html` reports are **not**
committed (too large for the repo); the two TSVs above are the lossless
aggregation of them. Regenerate from a fresh report with the aggregation snippet
quoted in `ISSUES.md`.

## Headline numbers

- **80,223** findings total — 39,309 `error`, 39,049 `warn`, 1,865 `info`.
- **155** distinct rules, across **200** files.
- **~32%** (25,829) are inside **vendored third-party single-header libraries**
  (`src/vendor/miniaudio.h`, `src/vendor/cgltf.h`, `src/core/yyjson.h`) — not our
  code to restyle. See `FALSE-POSITIVES.md §1`.
- The large remainder is dominated by a handful of **subjective style rules**
  (single-return, braces, const-everywhere, fixed-width types, cast spelling)
  that a general-purpose C++/LLVM codebase deliberately does not follow.
- A **small, genuinely-reviewable** residue (uninitialised variables, float `==`,
  implicit int→float narrowing, alignment-increasing casts) is called out in
  `ISSUES.md §4` as worth a human look.

## Caveat on the fixes

aiml cannot be compiled in the environment where this triage was done (no
LLVM-23 toolchain). Every change on this branch was therefore restricted to
edits that are **provably compilation-safe and semantics-preserving by
inspection** — primarily wrapping single-statement `if` bodies in braces
(`OC-0109`). No risky "fixes" (const-propagation, cast rewrites, type changes)
were applied blind. See `FIXED.md`.
