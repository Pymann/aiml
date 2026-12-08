# Oculus findings — triaged issue list

Generated from `oculus-aiml.json` (84,652 findings).

## 1. Totals

| Severity | Count |
|----------|------:|
| error    | 43,412 |
| warn     | 39,366 |
| info     | 1,874 |
| **total** | **84,652** |

155 distinct rules across 201 files. "error" = mandatory standard rule, not a bug.

## 2. Where the findings are

| Findings | File | Note |
|---------:|------|------|
| 22,163 | `src/vendor/miniaudio.h` | vendored audio lib — FP |
| 5,609 | `src/sys/prefab_runtime.cpp` | own code |
| 5,047 | `compiler.cpp` | own code (tree root) |
| 3,295 | `src/core/ast_compiler.cpp` | own code |
| 3,230 | `src/core/builtin_registry.cpp` | own code |
| 3,214 | `src/core/ast_compiler_stmt.cpp` | own code |
| 2,498 | `src/core/ast_compiler_call.cpp` | own code |
| 2,426 | `src/vendor/cgltf.h` | vendored glTF lib — FP |
| 1,273 | `src/core/yyjson.h` | vendored JSON lib — FP |

The three vendored single-header libraries total **25,862 (~31%)**. Full
per-file/per-rule breakdown: `issues-by-file-rule.tsv`.

## 3. The rules that drive the volume

Top 12 (full list in `rule-catalog.tsv`):

| Count | Sev | Rule | What it wants | Bucket |
|------:|-----|------|---------------|--------|
| 10,544 | warn | OC-0108 | single return point | §4a subjective |
| 9,550 | error | OC-0109 | braces around every body | §4b adopted (fixing) |
| 8,953 | warn | OC-0260 | `const` on every unmodified var | §4a subjective |
| 7,964 | error | OC-0103 | explicit-Boolean conditions | §4a subjective |
| 7,522 | error | OC-0254 | no C-style casts | §4c idiomatic |
| 7,197 | warn | OC-0248 | fixed-width typedefs over `int` | §4a subjective |
| 3,010 | error | OC-0126 | don't ignore return values | §4d **review** |
| 2,631 | error | OC-0352 | initialise at declaration | §4d **review** |
| 2,497 | warn | OC-0262 | no global-namespace declarations | §4c idiomatic |
| 2,265 | warn | OC-0044 | upper-case literal suffixes | §4b cosmetic |
| 1,593 | error | OC-0337 | `nullptr` not `NULL`/`0` | §4b adopted |
| 1,521 | warn | OC-0133 | index arrays, don't do pointer `+` | §4c idiomatic |

## 4. Triage buckets

### 4a. Subjective house-style rules — not adopted by aiml
Single return (`OC-0108`), const-on-everything (`OC-0260`), explicit-Boolean
(`OC-0103`), fixed-width-typedef-everywhere (`OC-0248`), comment-density
(`OC-0388`), max-parameters (`OC-0384`), max-nesting (`OC-0383`),
one-declaration-per-line (`OC-0346`). A MISRA/AUTOSAR house style a
general-purpose C++17/LLVM compiler deliberately does not follow. Converting them
is massive, high-risk churn with no correctness benefit. Not fixed; see
`FALSE-POSITIVES.md §2`.

### 4b. Mechanical, safe, worth doing
Braces around single-statement bodies (`OC-0109`), `nullptr` over `NULL`
(`OC-0337`), upper-case literal suffixes (`OC-0044`). Cheap, risk-free
readability wins. **`OC-0109` is being fixed** (see `FIXED.md`); the others are
good follow-ups once a compiler is in the loop.

### 4c. Fires on idiomatic systems / LLVM C++ — mostly FP
C-style casts (`OC-0254`, LLVM uses `cast<>`/`dyn_cast<>`), downcasts
(`OC-0253`), pointer arithmetic (`OC-0133`), function-pointer casts (`OC-0078`,
dlsym/FFI), `fprintf`/stdio (`OC-0167`), `free`/`new` (`OC-0162`/`OC-0366`),
`memcpy` (`OC-0373`), `strcmp` (`OC-0364`), `getenv` (`OC-0169`), `errno`
(`OC-0325`). Legitimate in a compiler and its C-ABI runtime. See
`FALSE-POSITIVES.md §3`.

### 4d. Genuinely worth a human look (own code only)
Counts exclude vendored files:

| Count | Rule | What to check |
|------:|------|---------------|
| 488 | OC-0352 | uninitialised locals — read-before-write bugs |
| 217 | OC-0098 | side effect only on one side of `&&`/`||` |
| 120 | OC-0096 | several `++`/`--` of one object in an expression (UB) |
| 87 | OC-0107 | loop exited early by `break`/`goto` — logic review |
| 65 | OC-0043 | `0xFFFFFFFF`-style literals silently unsigned |
| 57 | OC-0421 | conversions that can't report overflow (`atoi`/`stoull`) |
| 40 | OC-0440 | implicit int→float where the float can't hold the value |
| 37 | OC-0257 | floating-point `==`/`!=` |
| 37 | OC-0424 | cast to a stricter-aligned type (misaligned access) |
| 19 | OC-0085 | cast that strips `const`/`volatile` |

None auto-fixed: each needs the surrounding logic read and a build + test cycle.
Recommended starting point for a follow-up pass once the toolchain is available.
`OC-0126` (3,010, ignored return value) also belongs here but is noisy — many are
`fprintf`/`snprintf` whose result is intentionally discarded.

## Reproducing the aggregation

```python
import json, collections
d = json.load(open('oculus-aiml.json')); f = d['findings']
rel = lambda p: p[p.find('/aiml/aiml/')+11:] if '/aiml/aiml/' in p else p
collections.Counter((x['rule'], x['severity']) for x in f)      # rule catalog
collections.Counter((rel(x['file']), x['rule']) for x in f)     # by file+rule
```
