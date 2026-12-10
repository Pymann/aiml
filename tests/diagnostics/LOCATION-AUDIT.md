# Diagnostic source-location audit (spec/49 F49-100)

Every aiml diagnostic must name a location in the **user's `.aiml` source** with a
file, a line **and** a column. A diagnostic must never present a compiler `.cpp`
as the source location.

`audit_locations.sh` sweeps the whole `.aiml` corpus through `aiml --check` and
groups two location defects by `origin` (the compiler call site that raised the
finding — the stable per-check id). Baseline, measured on the released
**v2.0.0.14** binary over `tests/*.aiml`:

```
scanned 724 files, 3056 diagnostics, 95 distinct checks
col==0:        593
line==EOF:     29
.cpp-as-file:  0     ← good: the source location is always the .aiml file
```

So the `.cpp` never leaks into the **source-location** field. Where the compiler
origin was still shown is the human log line (`[src/core/….cpp:NNN]`), suppressed
separately in `logger.h` (default off, `AIML_DIAG_CPP=1` to restore). What remains
are **incomplete/incorrect locations**: 593 findings with no column, 29 that point
at end-of-file.

## Roadmap — col==0 by call site (top offenders)

| count | origin (v2.0.0.14) | diagnostic | status |
|------:|--------------------|------------|--------|
| 456 | `compiler.cpp:1776` | "enum member 'X.y' is never referenced" | **open** — the enum decl location (`ast_compiler.cpp:6043`, `enumDeclLoc[...] = fmtLoc(enm->sourceNode)`) drops the column for enums folded across modules; the single-module path is fine (keeps the column). Needs the enum node's column carried through the module fold. |
| 18 | `ast_compiler.cpp:421` | "variable 'X' is compared against a string literal" | **fixed in this branch** — now `fmtLoc(fn->sourceNode, fn->sourceLine, fn->sourceColumn)`; also clears its 16 line==EOF cases. |
| 15 | `ast_compiler_call.cpp:5221` | (call-site check) | open |
| 11 | `builtin_registry.cpp:10185` | (builtin arg check) | open |
| 9 | `context.h:1675` | (context check) | open |
| 6 | `ast_compiler_stmt.cpp:5101` | open |
| 6 | `ast_compiler.cpp:6091` | open |
| … | 55 further call sites, 1–3 each | | open |

62 distinct call sites emit col==0; full list from `audit_locations.sh`.

## Roadmap — line==EOF by call site

| count | origin | status |
|------:|--------|--------|
| 16 | `ast_compiler.cpp:421` | **fixed in this branch** (fallback line/column) |
| 2 | `ast_compiler_stmt.cpp:5894` | open |
| 2 | `ast_compiler.cpp:885` | open |
| 2 | `ast_compiler.cpp:568` | open |
| 2 | `ast_compiler.cpp:1764` | open |
| … | 5 more, 1 each | open |

## The fix pattern

Most are one of two shapes:

1. **`fmtLoc(node)` on a post-parse AST node without a YAML Mark** → falls back to
   `currentLine` (EOF) and no column. Fix: pass the node's recorded
   `sourceLine`/`sourceColumn` via the 3-arg `fmtLoc(node, line, col)` overload
   (exactly what `ast_compiler.cpp:421` now does).
2. **A precomputed location string built without the column** (e.g. the enum decl
   loc folded across modules). Fix: build it with the column and carry it through
   the fold.

## How to work through it

Run the audit with a built `aiml` (or the released binary):

```
AIML=out/aiml/aiml tests/diagnostics/audit_locations.sh
```

Pick a call site, read the two shapes above, apply the fix, rebuild, re-run — the
site drops out of the list. The suite's `strict/` probes pin individual messages
to their exact `# <<HERE` line/column; this audit is the breadth complement that
keeps the whole corpus honest.

## Update — central column fixes landed

Two central changes now give the column to the bulk of the col==0 findings without
touching each call site:

- `CompilerContext::currentColumn`, set per statement next to `currentLine`, and emitted
  by the no-argument `fmtLoc()` — covers the ~205 no-arg diagnostics.
- the 1-arg `fmtLoc(node)` fallback (node without a YAML Mark) now also appends
  `currentColumn` — covers the single-arg sites that fell back to a column-less line.

Plus the per-site fixes already landed: enum-unused (456) and the string-switch lint (34,
which also cleared its 16 line==EOF cases). Remaining: a small set of single-arg
`fmtLoc(X->sourceNode)` whose node carries neither a Mark nor a usable currentLine at the
time of the finding — convert those to the 3-arg `fmtLoc(node, X->sourceLine, X->sourceColumn)`
form, per the pattern above. Re-run `audit_locations.sh` against a built aiml to confirm.

## Measured result — v2.0.0.15 (fixes #91 + #92)

Swept the corpus with the released v2.0.0.15 binary (724 files, 3056 diagnostics,
95 distinct checks) via `audit_locations.sh`:

| metric        | baseline | v2.0.0.15 | change        |
|---------------|---------:|----------:|---------------|
| col==0        |      593 |        21 | -572 (-96%)   |
| line==EOF     |       29 |        13 | -16 (-55%)    |
| .cpp-as-file  |        0 |         0 | 0 (required)  |

The hard requirement — the source-location `file` is never a compiler `.cpp` — holds at 0.
Column completeness went from essentially absent to a small, now-localized residual.

### Residual (heterogeneous long tail — each needs its own fix, not a batch)

col==0 origins: ast_compiler.cpp:6102 (6; cascade 'unknown type' is logged as a bare
string with no fmtLoc prefix), ast_compiler.cpp:961 & :1371 (use the `locOf(call)` helper,
not fmtLoc), compiler.cpp:466/334/181/1246, context.h:1682, borrow_check.cpp:97,
ast_compiler.cpp:7352/7319/2561/1132.

line==EOF origins: ast_compiler_stmt.cpp:5929 & ast_compiler.cpp:889/572/1768 (2 each),
statement_builder.cpp:262, ast_compiler_stmt.cpp:3973, ast_compiler_call.cpp:5878/395,
ast_compiler.cpp:559. Note :1768 is already 3-arg but the builder never captured the line
for that module-global decl; :5929 is a no-arg fmtLoc() with a stale currentLine; :889 reads
a stored loc node with no Mark. These are driven by measurement, one site at a time.
