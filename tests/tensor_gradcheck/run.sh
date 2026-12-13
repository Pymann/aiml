#!/usr/bin/env bash
# run.sh — finite-difference gradient check of the tensor runtime's autograd
# (spec/50 §14.2).  Compiles src/sys/tensor_runtime.cpp together with
# gradcheck.cpp (g++, ASan/UBSan when available) and runs it; every view/shape
# op and the tied output layer must match the numeric gradient.
set -uo pipefail
cd "$(dirname "$0")/../.."
HERE=tests/tensor_gradcheck
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
CXX="${CXX:-g++}"
SAN="-fsanitize=address,undefined"
echo 'int main(){}' > "$WORK/probe.cpp"
"$CXX" $SAN -o "$WORK/probe" "$WORK/probe.cpp" 2>/dev/null || SAN=""
if ! "$CXX" -std=c++17 -O1 -g $SAN -I"$HERE/inc" -Isrc/sys -o "$WORK/gradcheck" \
        "$HERE/gradcheck.cpp" src/sys/tensor_runtime.cpp -lpthread; then
    echo "FAIL tensor_gradcheck: compilation failed"; exit 1
fi
ASAN_OPTIONS=detect_leaks=0 "$WORK/gradcheck"
