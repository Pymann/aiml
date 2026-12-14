#!/usr/bin/env bash
# run.sh — memory-safety check of the tensor runtime (spec/50 §14).  Compiles
# src/sys/tensor_runtime.cpp with memcheck.cpp under ASan/UBSan and drives the
# lifecycle paths a tensor-runtime audit flagged (findings T1–T8):
#   mask   causal-mask cache must survive begin_graph (no use-after-free)   [T1]
#   dfree1 free an intermediate between two begin_graph (no double-free)    [T2]
#   dfree2 age-collected tensor then tensor.free (no double-free)           [T2]
#   freebeforebackward  free an input before backward (no crash)           [T2]
#   ones0  constructor with an invalid shape returns null, does not crash   [T5]
#   nullin accessor on null returns a default, does not crash               [T5]
#   mhastack  fused_mha backward at a long sequence (no stack overflow)     [T3]
#   twoloss   two backward() on one graph accumulate correctly, no stale    [T7]
#   frozen    a frozen weight is never auto-collected (no use-after-free)   [T8]
#   arenaview held state across begin_graph does not crash                  [T8]
#   viewfree  freeing a source under a live view does not dangle it
#   xthread   a cross-thread free is a no-op, not a use-after-free          [T4]
# Any AddressSanitizer / UBSan report, or a non-zero exit, fails the test.
set -uo pipefail
cd "$(dirname "$0")/../.."
HERE=tests/tensor_memcheck
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
CXX="${CXX:-g++}"
SAN="-fsanitize=address,undefined"
echo 'int main(){}' > "$WORK/probe.cpp"
"$CXX" $SAN -o "$WORK/probe" "$WORK/probe.cpp" 2>/dev/null || SAN=""
# memcheck.cpp stubs the aiondb kv entry points, so it links standalone.
if ! "$CXX" -std=c++17 -O1 -g $SAN -I"tests/tensor_gradcheck/inc" -Isrc/sys \
        -o "$WORK/memcheck" "$HERE/memcheck.cpp" src/sys/tensor_runtime.cpp -lpthread; then
    echo "FAIL tensor_memcheck: compilation failed"; exit 1
fi

fails=0
run() {  # run <mode> [arg]
    local name="$1"; shift
    local out
    out="$(ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=0 "$WORK/memcheck" "$name" "$@" 2>&1)"
    local rc=$?
    if [ $rc -ne 0 ] || printf '%s' "$out" | grep -qiE 'AddressSanitizer|runtime error:|use-after-free|double-free|SEGV'; then
        echo "FAIL tensor_memcheck/$name (rc=$rc)"; printf '%s\n' "$out" | tail -4; fails=$((fails+1))
    else
        echo "PASS tensor_memcheck/$name"
    fi
}

run mask
run dfree1
run dfree2
run freebeforebackward
run ones0
run nullin
run mhastack 1200
run twoloss
run frozen
run arenaview
run viewfree
run xthread

# twoloss also checks the numbers: two backward() on one graph must give 15, and
# the same loss twice must accumulate to 10 (audit T7).
tl="$(ASAN_OPTIONS=detect_leaks=0 "$WORK/memcheck" twoloss 2>&1)"
if ! printf '%s' "$tl" | grep -q 'grad=15 (expected 15'; then
    echo "FAIL tensor_memcheck/twoloss: two-loss gradient not 15"; printf '%s\n' "$tl"; fails=$((fails+1))
fi
if ! printf '%s' "$tl" | grep -q 'grad=10 (expected 10'; then
    echo "FAIL tensor_memcheck/twoloss: repeated-backward accumulation not 10"; printf '%s\n' "$tl"; fails=$((fails+1))
fi

if [ $fails -ne 0 ]; then echo "OK: $fails failure(s)"; exit 1; fi
echo "OK: 0 failure(s)"
