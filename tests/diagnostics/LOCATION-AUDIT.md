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
