# Building AIML

This document describes the build exactly as it is performed today, including
the parts that are not yet mechanised. Where a step has not been verified on a
clean machine, it says so.

---

## 1. What you need

| Requirement | Version used | Note |
| --- | --- | --- |
| OS | Ubuntu 24.04 LTS (CI) or 26.04, x86-64 | the hosts the build is verified on |
| C++ compiler | none from the host: g++ 13.3, binutils 2.42, glibc 2.39 of Ubuntu 24.04 | pinned in `apt_packages` like the libraries, see below |
| `git`, `cc`, `make`, `perl` | from the host | only to build the git package OpenSSL from source once (section 3) |
| `curl`, `sha256sum`, `tar` | from the base system | to fetch the seed compiler |
| Seed compiler | an aiml release from v2.0.0.11 on | `aiml build` is the build tool, see below |
| Toolchain and system libraries | 216 pinned apt packages | fetched by `aiml build` into `<venv>/__exodus_cache/`, **no root required** |

The dependency set is large: LLVM 18, yaml-cpp, OpenSSL, zlib/brotli/zstd/lz4/xz,
libzip, Assimp, OpenGL/GLEW/GLFW, libpng, libwebp, OpenBLAS, X11/Xtst, libssh,
OpenLDAP, GnuTLS, SASL, xmlsec1, libxml2/libxslt. Every entry is pinned by
version **and** sha256 digest in the `apt_packages` array of `exodus.json`; see
[THIRD_PARTY.md](THIRD_PARTY.md) for the licenses.

**The C++ toolchain is pinned, too** (spec/68 F68-162). `exodus.json`,
`exodus2.json` and `exodus-zim.json` name the compiler by its path in
`__exodus_cache`, and take the C, C++, kernel and ICU headers, the start files,
libstdc++ and glibc they link from the same cache; the host's g++ and `/usr/include`
are not used, so the host's versions do not matter. gcc has `/usr/bin/…-as` and
`…-ld` built in; `tools/toolchain/pinned-binutils.specs` points it at the pinned
ones instead (`$AIML_BINUTILS`, set in the configs' `env`). What the pinned
compiler still loads from the host is glibc, `libgmp.so.10`, `libz.so.1` and
`libzstd.so.1`, which every Ubuntu has. When you move the toolchain to another
version, change the pins and every path that contains the version together.
`exodus-test.json` and `exodus-asan.json` still use the host's `g++`.

macOS and Windows hosts are untested. `wasm32` is a supported *target*, not a
supported host (section 6).

## 2. Get a seed compiler

aiml builds aiml (spec/68, phase 2): a released compiler, the *seed*, builds the
checkout. No Python and no separate build tool are involved. Releases from
v2.0.0.11 on can build the current tree (#48):

```bash
TAG=v2.0.0.13; P=aiml-$TAG-linux-x86_64
curl -fsSLO https://github.com/Pymann/aiml/releases/download/$TAG/$P.tar.gz
curl -fsSLO https://github.com/Pymann/aiml/releases/download/$TAG/$P.tar.gz.sha256
sha256sum -c $P.tar.gz.sha256 && tar -xzf $P.tar.gz
$P/bin/aiml venv create ~/aiml-seed && cp --update=none $P/lib/*.so* ~/aiml-seed/lib/
. ~/aiml-seed/env                # puts the seed's `aiml` on PATH
```

Only `aiml venv create <dir>` names a directory; every other `aiml venv`
subcommand works on the active venv (`$AIML_VENV`, set by `. <venv>/env`;
spec/68 F68-3). Releases before this change still take the directory first
(`aiml venv ~/aiml-seed`, `aiml venv "$AIML_VENV" deps fetch …`).

Any existing aiml venv works as a seed, too, as long as it is new enough.

## 3. Fetch the pinned dependencies

`aiml build` fetches what a config pins by itself (mirror, then Launchpad, then
kontor; spec/68 F68-100e) and builds the git packages (OpenSSL, emsdk) from
source. `$KONTOR_TOKEN` goes only to kontor, never to the mirror or Launchpad
(F68-63); aiml before 2026-12-19 also sent it to Launchpad, so rotate a token
that was set during such a build. To fetch ahead of a build, for example for an offline machine:

```bash
aiml venv deps fetch --config exodus.json --config exodus2.json
```

Each `.deb` is checked against its pinned sha256 and unpacked into
`<venv>/__exodus_cache/apt/<package>/<arch>/<version>/payload/` — exodus' cache
lives in the venv, and only there (spec/68 F68-2): an aiml from a venv keeps both
of its caches, `__exodus_cache/` and `__aiml_cache/`, in that venv, whatever
directory it runs in, and `$EXODUS_CACHE`/`$AIML_CACHE` do not move them. A
checkout therefore carries no cache of its own. Nothing is installed system-wide and no `sudo` is needed. The
include and library search paths in `exodus.json` point into that cache, so the
build is pinned to those exact payloads. The file names `exodus*.json` and
`__exodus_cache` are kept from the former Python build tool; they are aiml's
own format now.

**Caveat:** Ubuntu mirrors drop superseded point releases. If a pinned version is
no longer on the mirror, either take it from `https://snapshot.ubuntu.com/` or
re-pin it in the config's `apt_packages`. This is the weakest link in the reproducibility
chain today.

## 4. Build

On a **fresh clone**, build the compiler and the runtime first, because the
other configs need them:

```bash
aiml build -c exodus.json -j "$(nproc)"    # the compiler  → out/aiml/aiml
aiml build -c exodus2.json -j "$(nproc)"   # the runtime   → out/libaiml/libaiml.so
```

Afterwards, and for every later change:

```bash
aiml build --all -j "$(nproc)"
```

`--all` builds every `exodus*.json` in the repository root that declares the
project schema (`exodus.project.config-1.0`). **Always use `--all`** — building a single config leaves
the other artifacts stale against the compiler you just changed. The relevant
configs are:

| Config | Artifact | What it is |
| --- | --- | --- |
| `exodus.json` | `out/aiml/aiml` | the compiler/JIT driver (`output_type: executable`) |
| `exodus2.json` | `out/libaiml/libaiml.so` | the runtime library AOT output links against |
| `exodus-wasm-runtime.json` | `out/aiml_wasm/` | the wasm32 runtime |
| `exodus-test.json` | `out-test/` | the C++ unit tests |
| `exodus-asan.json` | `out-asan/` | AddressSanitizer build for the leak gates |
| `exodus-zim.json` | `out/libaiml_zim/` | optional ZIM module — **GPL-2.0-or-later**, see [THIRD_PARTY.md](THIRD_PARTY.md) |

`--all` orders the configs by their declared `dependencies` and keeps going
after a failure, reporting one errorlevel per config. Two consequences:

* `exodus-wasm-runtime.json` needs emsdk, a git package `aiml build` builds
  from source (a large download). On a host without it, that one red entry in the
  `--all` summary is expected.
* `exodus-aot-repro.json` and `exodus-test-link-bug.json` are AOT repro
  harnesses: they use the freshly built `out/aiml/aiml` as their compiler and
  depend on `aiml` and `libaiml`.

Incremental rebuilds are the normal case; `aiml build` invalidates objects against
source and compiler mtimes itself. Do not delete `<venv>/__aiml_cache/` by hand — that
only forces an unnecessary cold rebuild.

## 5. Run a program, run the tests

```bash
out/aiml/aiml tests/test.aiml          # JIT-compile and run; exit code is the program's
out/aiml/aiml prog.aiml -o prog.o      # AOT: emit an object file (+ prog.o.deps)
out/aiml/aiml prog.aiml -O2 -o prog.o  # the same, optimized (-O0 … -O3, default -O0; spec/70 §12)
./run_all_tests.sh                     # the whole suite
./run_all_tests.sh --only lang         # only matching tests
./run_all_tests.sh --no-build          # skip the build step
./run_aot_tests.sh                     # AOT smoke tests: compile, link, run
```

Linking an AOT object by hand (what `run_aot_tests.sh` does):

```bash
g++ -o prog prog.o $(cat prog.o.deps) \
    -Lout/libaiml -laiml -lpthread -ldl -lm -lstdc++ \
    -Wl,-rpath,out/libaiml
```

Which failures are expected, which are regressions, what each runner actually
covers and what nothing covers yet: **[TEST_SUITES.md](TEST_SUITES.md)**. Do not read a
clean exit code as a clean run — `run_all_tests.sh` ends without an exit code of
its own and returns 0 even with failing tests, so read its `Test Run Summary`
block.

Display tests need an X display **and** a TTY; `script -qec` with `DISPLAY=:99`
(Xvfb) satisfies both. Without a TTY they are skipped silently.

## 6. Other targets

* **wasm32** — `aiml build -c exodus-wasm-runtime.json` plus `run_wasm_tests.sh`.
  Needs an `emsdk` installation and node; see `doc/wasm_frame_loop.md`.
* **Sanitizers / leak gates** — `exodus-asan.json` for ASan; the valgrind gates
  are `tests/run_memory_sanitizers.sh` (memory safety) and
  `tests/run_lifetime_leak_gates.sh` (leak counts, spec/61 §7), with probes under
  `tests/lifetime/` and `tests/_mem_sanitize/`. Never run a sanitizer gate and
  the normal suite at the same time; the measurements interfere. Neither gate
  runs in CI — see [TEST_SUITES.md](TEST_SUITES.md) §4.

## 7. Container build

[`Dockerfile`](Dockerfile) encodes sections 1–4 for `ubuntu:24.04`.

**This image has not been built end to end yet** — no container runtime was
available on the development machine. It is the host recipe transcribed, not a
verified artifact. Treat a successful `docker build` as the point at which
section 1–4 becomes genuinely reproducible for third parties, and until then
assume the host path is the only verified one.

```bash
docker build -t aiml:dev .
docker run --rm aiml:dev out/aiml/aiml tests/test.aiml
```

The image builds the compiler only. Graphics, audio, display and network tests
need devices and peers a plain container does not have.
