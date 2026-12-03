# aiml toolchain — version compatibility tech-sheet

How the compiler's LLVM, the wasm emsdk/clang, and OpenSSL line up across the two
release lines, and the rules that keep them in sync. Update this whenever a pin moves.

Last updated: 2026-12-03.

## The two lines

| | **v1 — `master`** | **v2 — `masterv2`** |
|---|---|---|
| tag series | `v1.0.2.x` (latest `v1.0.2.14`) | `v2.0.0.x` (latest `v2.0.0.8`; wasm fix → `v2.0.0.9`) |
| prerelease | no | yes |
| compiler LLVM | **18.1.3** (`llvm-18-dev`) | **23.1.6** (`llvm-23-dev`, apt.llvm.org snapshot 2026‑11‑16) |
| vocabulary | `put`, `contains` | `set`, `has` |

## Build outputs (per line, same three exodus configs)

| config | output | links OpenSSL | notes |
|---|---|---|---|
| `exodus.json` | `aiml` executable | yes (own link) | **skip‑worktree** — don't commit local edits |
| `exodus2.json` | `libaiml.so` runtime | yes (own link) | what compiled aiml programs link |
| `exodus-wasm-runtime.json` | `libaiml_wasm.a` (wasm32) | — | built by emsdk clang |

## Compatibility matrix

| component | v1 / `master` | v2 / `masterv2` | rule |
|---|---|---|---|
| compiler LLVM major | 18 | 23 | — |
| wasm emsdk | **3.1.74** (clang on LLVM 20) | **6.0.12** (clang on LLVM 24) | **F68‑89a:** emsdk clang major **≥** compiler LLVM major |
| OpenSSL (exe + runtime) | apt **3.0.13** | **3.5.9** from source (`git_packages`) | within‑major (3.x) ABI stable; same soname `libssl.so.3` |
| post‑quantum TLS | no (classical) | **yes** — hybrid ML‑KEM `X25519MLKEM768` default + classical fallback | OpenSSL 3.5 provides the groups; no aiml source change |

## The rules (why these pins)

### 1. wasm text IR ↔ emsdk clang  (spec/68 F68‑88 / F68‑89a)

For wasm32, the compiler emits LLVM **text IR** (`.ll`) and emcc compiles it with the
**emsdk's own clang**. Text IR is **not backward compatible**: a clang whose LLVM major is
**older** than the compiler's cannot parse what the compiler prints. A **newer** clang parses
older IR fine (auto‑upgrade).

- v1 works: compiler LLVM 18 → emsdk clang 20 (20 ≥ 18). ✓
- v2 broke with emsdk 3.1.74: compiler LLVM 23 → clang 20 (20 < 23) → rejected `ptrtoaddr`,
  the `f0x…` hex‑float spelling, `captures(none)`. ✗ (doc/issues/2026‑12‑03_…)
- v2 fixed: emsdk 6.0.12 → clang 24 (24 ≥ 23). ✓

There is no recently‑released emsdk whose clang is *exactly* 23 — emsdk's clang tracks llvm
`main`, already LLVM 24‑dev. That's fine: **≥** the compiler major is all that's required.

**CI guard:** `ci.yml` step "wasm32 IR ↔ emsdk clang guard" compiles every
`tests/wasm_tests.list` entry's `--target wasm32` `.ll` with the pinned emsdk's clang (`-c`,
no link). A writer/reader LLVM‑major mismatch fails in seconds.

### 2. runtime archive ↔ emcc  (spec/68 F68‑89)

A `libaiml_wasm.a` carries an `emsdk.version` stamp (F68‑90); at build time aiml checks the
active emcc's `--version` against it and refuses an **exact** mismatch. This couples the
*archive* to the *linking emcc* — a different axis from rule 1 (which couples the emsdk's
*clang* to the *compiler*). Both must hold.

### 3. OpenSSL

Both the `aiml` executable and `libaiml.so` link OpenSSL **directly and separately** — a line's
OpenSSL move must cover **both** `exodus.json` and `exodus2.json`. v2 uses OpenSSL 3.5.9 built
from source as a `git_packages` entry; `xmlsec1-openssl` rides the same `libcrypto.so.3` via the
shared soname + within‑major ABI stability (spec/76 F76‑4). v1 stays on apt 3.0 — nothing old
is broken.

## When a version moves

- **LLVM major** (llvm‑update workflow, TEST_SUITES.md §4.2): `llvm_bump.py` rewrites the apt
  LLVM packages. It does **not** move the emsdk pin (emsdk versions are independent). If the new
  LLVM major exceeds the emsdk's clang, the F68‑89a CI guard fails on the bump PR → raise the
  emsdk `install`/`activate` version in `exodus-wasm-runtime.json` by hand.
- **emsdk**: pin a **named, installable** release (in emsdk's `emscripten-releases-tags.json`),
  not a tip‑of‑tree hash. Its clang must be ≥ the compiler's LLVM major.
- **OpenSSL**: move `exodus.json` **and** `exodus2.json` together; keep within the same major
  unless a soname/ABI review says otherwise.
