#!/usr/bin/env bash
# Run a single AIML test through the WASM pipeline (aiml → wasm32 ll → emcc →
# node).  Prints test output, returns the test's exit code (0 = pass).
#
# Usage: tools/run_wasm_test.sh tests/test_iface_list_return.aiml
# Env:
#   AIML_BIN     — path to aiml compiler (default: ./out/aiml/aiml)
#   AIML_WASM    — path to libaiml_wasm.a's dir (default: out/aiml_wasm/aiml_wasm)
#   WASM_BUILD   — scratch dir for .ll/.wasm/.js (default: out/wasm_tests/<name>)
#   KEEP_BUILD   — keep intermediate files (default: empty = remove)
set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "Usage: $0 <test.aiml>" >&2
    exit 2
fi

TEST="$1"
NAME=$(basename "$TEST" .aiml)

AIML_BIN="${AIML_BIN:-./out/aiml/aiml}"
AIML_WASM_DIR="${AIML_WASM:-out/aiml_wasm/aiml_wasm}"
BUILD_DIR="${WASM_BUILD:-out/wasm_tests/$NAME}"

EXO="${EXODUS_CACHE:-${AIML_VENV:+$AIML_VENV/__exodus_cache}}"; [ -d "${EXO:-}" ] || EXO="__exodus_cache"   # exodus' cache (spec/68 F68-2)
EMSDK_DIR=$(ls -d "$EXO"/git/emsdk/*/upstream/emscripten 2>/dev/null | head -1)
EMCC="$EMSDK_DIR/em++"
NODE=$(ls "$EXO"/git/emsdk/*/node/*/bin/node 2>/dev/null | head -1)

if [[ -z "$EMCC" || ! -x "$EMCC" ]]; then
    echo "ERROR: emcc not found in "$EXO"/git/emsdk/*/upstream/emscripten/" >&2
    exit 3
fi
if [[ -z "$NODE" || ! -x "$NODE" ]]; then
    echo "ERROR: node not found in "$EXO"/git/emsdk/*/node/*/bin/" >&2
    exit 3
fi

mkdir -p "$BUILD_DIR"
LL="$BUILD_DIR/$NAME.ll"
JS="$BUILD_DIR/$NAME.js"
WASM="$BUILD_DIR/$NAME.wasm"

# 1. AIML → wasm32 LLVM IR with main() entry point
"$AIML_BIN" "$TEST" --target wasm32 --emit-main -o "$LL" 2>&1 >/dev/null | grep -v "^$" || true

# 2. emcc links IR + libaiml_wasm.a → .wasm + .js loader
# -fexceptions: spec/22 requires catchable exceptions, and spec/10 F10-23 throws on
# every index out of bounds.  Without the flag emcc links libc++-noexcept and
# __cxa_throw traps (RuntimeError: unreachable) instead of throwing.
#
# "signature mismatch" is NO LONGER filtered out: that is exactly what wasm-ld reports when
# the compiler declares a libc function with the wrong width (malloc(i64) on
# wasm32).  The warning was the only trace of this class of error.
EMCC_LOG="$BUILD_DIR/emcc.log"
"$EMCC" "$LL" -o "$JS" \
    -L"$AIML_WASM_DIR" -laiml_wasm \
    -fexceptions \
    -sENVIRONMENT=node -sASYNCIFY=1 -sASYNCIFY_STACK_SIZE=65536 \
    -sALLOW_MEMORY_GROWTH=1 -sASSERTIONS=2 \
    2>&1 | grep -viE "cache:INFO|system_libs:INFO" | tee "$EMCC_LOG" || true

if grep -q "signature mismatch" "$EMCC_LOG"; then
    echo "ERROR: wasm-ld reports signature mismatches (wrong size_t width in codegen):" >&2
    grep "signature mismatch" "$EMCC_LOG" >&2
    exit 4
fi

# 3. Run via node
"$NODE" "$JS"
EXIT_CODE=$?

# Cleanup
if [[ -z "${KEEP_BUILD:-}" ]]; then
    rm -rf "$BUILD_DIR"
fi

exit "$EXIT_CODE"
