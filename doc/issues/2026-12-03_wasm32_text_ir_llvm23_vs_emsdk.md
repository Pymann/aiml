# AIML Issue: wasm32 builds fail on v2 — LLVM 23 text IR that emsdk 3.1.74 cannot read

Date: 2026-12-03
Status: fixed (way 1) — emsdk pin moved 3.1.74 → 6.0.12 (clang on LLVM 24, reads the
compiler's LLVM 23 IR), plus a CI guard (spec/68 F68-89a).  See the resolution note below.
Area: compiler / wasm32 target (spec/68 F68-88, F68-89), LLVM 18 → 23 move of masterv2
Severity: high — every `output_type: wasm` build with a v2 release fails

## Summary

For a wasm32 build, `aiml build` has the compiler write **LLVM text IR** (`.ll`,
`--target wasm32 --emit-main`, `src/core/build.cpp`) and hands it to `emcc`, which
compiles it with **emsdk's own clang**. masterv2 builds the compiler with LLVM 23;
the pinned emsdk 3.1.74 (`exodus-wasm-runtime.json`, `lib/wasm32/emsdk.version`)
ships clang 20. LLVM text IR is not backward compatible, and LLVM 23 prints
constructs that LLVM 20's parser rejects. With v1 (LLVM 18) the direction was the
other way round (older writer, newer reader), so it worked.

The CI does not run `run_wasm_tests.sh` (TEST_SUITES.md §4), so the v2 releases
up to v2.0.0.8 went out with this.

## How it shows

kontor's Web UI job and cosmos' `run_wasm_probes.sh` after the move to v2.0.0.8:

```
/tmp/tmp.dm8zxNohoa/___lib_text_aiml.ll:770:9: error: expected instruction opcode
  770 |   %10 = ptrtoaddr ptr %8 to i32
emcc: error: '.../emsdk/upstream/bin/clang -target wasm32-unknown-emscripten ... ___lib_text_aiml.ll -c ...' failed
```

## What LLVM 23 writes that clang 20 rejects

Measured on 66 `.ll` files that aiml v2.0.0.8 writes for the wasm sources of
kontor (`ui/`) and cosmos (`sources/client/main.aiml` and the three wasm probes),
each compiled with emsdk 3.1.74's clang (`clang version 20.0.0git`,
`--target=wasm32-unknown-emscripten -c -O2`):

| Construct | Example | Files |
|---|---|---|
| `ptrtoaddr` instruction | `%10 = ptrtoaddr ptr %8 to i32` | 9 |
| hex float constants in the new spelling | `store float f0x40490FDB, ptr %pi_val` | 5 |
| a `float` constant written as a decimal that `float` cannot hold exactly | `fcmp olt float %wheel_val, -1.000000e-01` | several |
| `captures(none)` instead of `nocapture` | `declare void @llvm.memset.p0.i64(ptr writeonly captures(none), ...)` | 1 |

Result: 11 of 66 files fail as written. With only `ptrtoaddr` replaced by
`ptrtoint`, 6 still fail on the other three constructs. A fix of the one
`ptrtoaddr` source alone is therefore **not enough**.

### Where the `ptrtoaddr` comes from

The only source is `string.index_of` (`src/core/ast_compiler_call.cpp`, the
`index_of` / `contains` branch): `ctx.builder.CreatePtrDiff(i8, found, strPtr)`.
Under LLVM 23, `IRBuilder::CreatePtrDiff` emits `ptrtoaddr` instead of
`ptrtoint`. All 20 `ptrtoaddr` in the files above are pairs right after a
`strstr` call.

The other three constructs are not something aiml's codegen chooses: they are
how LLVM 23's `Module::print` spells ordinary constants and the attributes of
intrinsic declarations.

## Why the CI did not see it

* `run_wasm_tests.sh` is local-only (TEST_SUITES.md §4, "What the CI still does
  not run").
* The CI does build `libaiml_wasm.a` with emsdk, but that is C++ compiled by
  emsdk's clang. No `.ll` that the LLVM 23 compiler writes ever reaches it.

## Ways out (not decided here)

1. **One LLVM on both sides:** pin an emsdk whose clang is LLVM ≥ 23 (the
   compiler's major), and make the llvm-update workflow (TEST_SUITES.md §4.2) move
   the emsdk pin together with LLVM. F68-89 then keeps the runtime and the emcc
   at the same version as before.
2. **No text IR across the boundary:** let the compiler write wasm32 object files
   with its own LLVM 23 backend and use emcc only to link. Check first that
   emsdk 3.1.74's `wasm-ld` takes objects from a newer LLVM (target features,
   relocation types).
3. **Down-level the text:** spell the IR for the reader (`ptrtoint` instead of
   `CreatePtrDiff`, exact float constants, …). This is brittle, because every
   LLVM move adds new spellings.

Whichever way is taken: a CI step that compiles a few `--target wasm32` `.ll`
files with the pinned emsdk's clang. The emsdk is already installed there for the
`libaiml_wasm.a` build, so the step costs seconds and would have caught this.

## Reproduce

```sh
aiml lib/text.aiml -o text.ll --target wasm32       # kontor's lib/text.aiml, aiml v2.0.0.8
grep -c ptrtoaddr text.ll                           # 4
emsdk install 3.1.74 && emsdk activate 3.1.74
"$EMSDK/upstream/bin/clang" --target=wasm32-unknown-emscripten -c -O2 text.ll -o /dev/null
# text.ll:...: error: expected instruction opcode   (ptrtoaddr)
```

## Affected

* kontor: CI job "Web UI (wasm32) and its tests", step "Build the UI".
* cosmos: E2E `run_wasm_probes.sh` (gridprobe, liveshape, rowids), and every
  `exodus-*.json` with `output_type: wasm` (`exodus-client.json` and others).
* ufo: no wasm target, not affected.

## Resolution (way 1)

Chosen: **one LLVM on both sides** — move the emsdk pin up to a clang that can read the
compiler's LLVM 23 IR.

A twist found while picking the version: emsdk's clang tracks llvm `main`, which is already
LLVM 24-dev, so there is no recently-released emsdk whose clang is *exactly* 23 (the "LLVM
23.1.3" in emscripten's ChangeLog is the bundled libcxxabi/compiler-rt, not the clang).  That
is fine, because the fix only needs clang **≥** the compiler's major: a newer reader parses
older text IR (the same reason v1's LLVM-18 IR compiled under emsdk 3.1.74's clang 20).  The
newest *named, installable* emsdk release, **6.0.12**, ships clang on LLVM 24, so that is the
pin — reproducible and release-blessed, not a tip-of-tree hash.

Changes:
- `exodus-wasm-runtime.json`: emsdk `install`/`activate` `3.1.74` → `6.0.12`; the doc/test
  references follow (`spec/68`, `BUILDING.md`, `tests/build/run.sh`, `tests/venv/run.sh`).
- `spec/68` **F68-89a**: the pinned emsdk's clang must be of the compiler's LLVM major or
  newer; the emsdk pin moves when the LLVM major moves.
- CI: a `wasm32 IR ↔ emsdk clang` guard emits every `tests/wasm_tests.list` entry as
  `--target wasm32` `.ll` and compiles it with the pinned emsdk's clang (`-c`, no link).  This
  is the step the finding asked for; it fails a writer/reader LLVM-major mismatch in seconds.
