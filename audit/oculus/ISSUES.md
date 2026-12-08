# Oculus findings — triaged issue list

Generated from `oculus-aiml.json` (findings list, 80,223 entries).

## 1. Totals

| Severity | Count |
|----------|------:|
| error    | 39,309 |
| warn     | 39,049 |
| info     | 1,865 |
| **total** | **80,223** |

155 distinct rules across 200 files. Note that Oculus "error" severity means
"mandatory rule in the standard", **not** "bug" — e.g. the single largest
`error` rule is "put this one-statement body in braces".

## 2. Where the findings are

| Findings | File | Note |
|---------:|------|------|
| 22,130 | `src/vendor/miniaudio.h` | vendored third-party audio lib — FP |
| 5,431 | `src/sys/prefab_runtime.cpp` | own code |
| 5,003 | `compiler.cpp` | own code (tree root) |
| 3,186 | `src/core/ast_compiler.cpp` | own code |
| 2,905 | `src/core/ast_compiler_stmt.cpp` | own code |
| 2,666 | `src/core/builtin_registry.cpp` | own code |
| 2,426 | `src/vendor/cgltf.h` | vendored third-party glTF lib — FP |
| 2,311 | `src/core/ast_compiler_call.cpp` | own code |
| 2,146 | `src/sys/tensor_runtime.cpp` | own code |
| 1,273 | `src/core/yyjson.h` | vendored third-party JSON lib — FP |

`src/vendor/miniaudio.h` alone is **27.6%** of all findings. The three vendored
single-header libraries together are **32.2%** (25,829). Full per-file/per-rule
breakdown: `issues-by-file-rule.tsv`.

## 3. The rules that drive the volume

Top 15 rules (full list in `rule-catalog.tsv`):

| Count | Sev | Rule | What it wants | Bucket |
|------:|-----|------|---------------|--------|
| 10,454 | warn | OC-0108 | single return point per function | §4a subjective |
| 9,418 | error | OC-0109 | braces around every `if`/loop body | §4b adopted (fixing) |
| 8,833 | warn | OC-0260 | `const` on every never-modified variable | §4a subjective |
| 7,913 | error | OC-0103 | explicit-Boolean conditions (`x != 0`) | §4a subjective |
| 7,182 | warn | OC-0248 | fixed-width typedefs (`int32_t`) over `int` | §4a subjective |
| 5,720 | error | OC-0254 | no C-style casts | §4c idiomatic |
| 2,630 | error | OC-0352 | initialise at declaration | §4d **review** |
| 2,491 | warn | OC-0262 | no global-namespace declarations | §4c idiomatic |
| 2,263 | warn | OC-0044 | upper-case literal suffixes (`1U`) | §4b cosmetic |
| 1,577 | error | OC-0337 | `nullptr` not `NULL`/`0` | §4b adopted |
| 1,530 | error | OC-0126 | don't ignore return values | §4d **review** |
| 1,516 | warn | OC-0133 | index arrays, don't do pointer `+` | §4c idiomatic |
| 1,261 | error | OC-0078 | no casts to/from function pointers | §4c idiomatic |
| 1,189 | error | OC-0331 | no external-linkage defs in headers | §4c idiomatic (vendor) |
| 733 | error | OC-0253 | no base→derived downcasts | §4c idiomatic (LLVM RTTI) |

## 4. Triage buckets

### 4a. Subjective house-style rules — **not adopted** by aiml
Single return point (`OC-0108`), `const`-on-everything (`OC-0260`),
explicit-Boolean conditions (`OC-0103`), fixed-width-typedef-everywhere
(`OC-0248`), comment-density quotas (`OC-0388`), max-parameters (`OC-0384`),
max-nesting (`OC-0383`), one-declaration-per-line (`OC-0346`). These encode a
MISRA/AUTOSAR house style that a general-purpose C++17/LLVM compiler codebase
deliberately does not follow. Converting them would be a massive, high-risk
churn with no correctness benefit. **Not fixed; documented as not-applicable** in
`FALSE-POSITIVES.md §2`.

### 4b. Mechanical, safe, worth doing
Braces around single-statement bodies (`OC-0109`), `nullptr` over `NULL`
(`OC-0337`), upper-case literal suffixes (`OC-0044`). These are cheap, risk-free
readability wins. **`OC-0109` is being fixed on this branch** (see `FIXED.md`);
the others are good follow-ups once a compiler is in the loop.

### 4c. Fires on idiomatic systems / LLVM C++ — mostly FP
C-style casts (`OC-0254`) where LLVM uses `cast<>`/`dyn_cast<>`; polymorphic
downcasts (`OC-0253`) which are LLVM RTTI idioms; pointer arithmetic
(`OC-0133`); function-pointer casts (`OC-0078`) for dlsym/FFI; `fprintf`/stdio
(`OC-0167`), `free`/`new` (`OC-0162`/`OC-0366`), `memcpy` (`OC-0373`), `strcmp`
(`OC-0364`), `getenv` (`OC-0169`), `errno` (`OC-0325`). Legitimate in a compiler
and its runtime. Reviewed as **not-applicable**; see `FALSE-POSITIVES.md §3`.

### 4d. Genuinely worth a human look (own code only)
These *can* hide real defects. Counts exclude vendored files:

| Count | Rule | What to check |
|------:|------|---------------|
| 487 | OC-0352 | uninitialised locals — read-before-write bugs |
| 215 | OC-0098 | side effect only on one side of `&&`/`||` |
| 116 | OC-0096 | several `++`/`--` of the same object in one expression (UB) |
| 87 | OC-0107 | loop exited early by `break`/`goto` — logic review |
| 65 | OC-0043 | `0xFFFFFFFF`-style literals silently unsigned |
| 57 | OC-0421 | `atoi`/`stoull`-style conversions that can't report overflow |
| 40 | OC-0440 | implicit int→float where the float can't hold the value |
| 37 | OC-0257 | floating-point `==`/`!=` |
| 36 | OC-0424 | casts to a stricter-aligned type (potential misaligned access) |
| 19 | OC-0085 | cast that strips `const`/`volatile` |

None of these were auto-fixed: each needs the surrounding logic read and, ideally,
a build + test cycle to confirm. They are the recommended starting point for a
follow-up pass once the toolchain is available.

## Reproducing the aggregation

```python
import json, collections
d = json.load(open('oculus-aiml.json')); f = d['findings']
rel = lambda p: p[p.find('/aiml/aiml/')+11:] if '/aiml/aiml/' in p else p
collections.Counter((x['rule'], x['severity']) for x in f)          # rule catalog
collections.Counter((rel(x['file']), x['rule']) for x in f)         # by file+rule
```
