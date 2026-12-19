#!/usr/bin/env bash
# package_release.sh — aiml's release package: `aiml package` (spec/68 §15) packs what
# aiml.tool.json declares, this script proves the result before anybody gets it: a program run
# from the unpacked package, and a wasm32 program linked against the packaged runtime (F68-93).
#
# Usage: tools/ci/package_release.sh <version> [outdir]     (after the three `aiml build`s)
set -euo pipefail

VERSION="${1:?version}"
OUT="${2:-dist}"
NAME="aiml-${VERSION}-linux-x86_64"
mkdir -p "$OUT"
out/aiml/aiml package --version "$VERSION" -o "$OUT/$NAME.tar.gz"

WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
tar -xzf "$OUT/$NAME.tar.gz" -C "$WORK"
STAGE="$WORK/$NAME"
ls "$STAGE/lib"

# Run the bundle away from the checkout, so neither the relative cache rpaths
# nor out/ can help it.
probe="$(mktemp -d)"
cp tests/test.aiml "$probe/"
missing="$(cd "$probe" && ldd "$STAGE/bin/aiml" | grep 'not found' || true)"
if [ -n "$missing" ]; then echo "unresolved libraries:"; echo "$missing"; exit 1; fi
set +e
(cd "$probe" && "$STAGE/bin/aiml" test.aiml)
rc=$?
set -e
echo "bundle smoke test exit code $rc"
[ "$rc" -eq 42 ]   # tests/test.aiml ends in sys.exit(42)

# The wasm32 runtime and the emsdk it was built with (F68-90/91).
EXO="${EXODUS_CACHE:-${AIML_VENV:+$AIML_VENV/__exodus_cache}}"; [ -d "${EXO:-}" ] || EXO="__exodus_cache"   # exodus' cache (spec/68 F68-2)
EMSDK_VERSION="$(cat "$STAGE/lib/wasm32/emsdk.version")"
EMSDK_ROOT="$EXO/git/emsdk/current"
# em++, not emcc: aiml's wasm output is C++-ABI and since emsdk 6.0 emcc no
# longer links C++ implicitly (spec/68 F68-88, matches build.cpp's default).
EMCC="$EMSDK_ROOT/upstream/emscripten/em++"
NODE="$(ls "$EMSDK_ROOT"/node/*/bin/node 2>/dev/null | head -1)"
[ -x "$EMCC" ] && [ -n "$NODE" ] || { echo "em++ not found at $EMSDK_ROOT"; exit 1; }
"$EMCC" --version | head -1 | grep -qF "$EMSDK_VERSION" \
    || { echo "em++ is not emsdk $EMSDK_VERSION: $("$EMCC" --version | head -1)"; exit 1; }
wprobe="$(mktemp -d)"
printf -- '- call: [sys.exit, 42]\n' > "$wprobe/exit42.aiml"
(cd "$wprobe" && "$STAGE/bin/aiml" exit42.aiml --target wasm32 --emit-main -o exit42.ll)
"$EMCC" "$wprobe/exit42.ll" -o "$wprobe/exit42.js" -L"$STAGE/lib/wasm32" -laiml_wasm \
    -fexceptions -sASYNCIFY=1 -sALLOW_MEMORY_GROWTH=1 -sENVIRONMENT=node
set +e
(cd "$wprobe" && "$NODE" exit42.js)
wrc=$?
set -e
echo "wasm32 smoke test (emsdk $EMSDK_VERSION) exit code $wrc"
[ "$wrc" -eq 42 ]

ls -l "$OUT"
