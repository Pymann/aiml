#!/usr/bin/env bash
# spec/03a `let`: positive end-to-end. Inference from {new:T}, a free call's return type,
# a method's return type, an integer literal and string interpolation; a let-bound ptr<T>
# is scope-owned (no free) and its object stays mutable. Interpreted directly.
set -uo pipefail
cd "$(dirname "$0")/../.."
AIML=./out/aiml/aiml
DIR=tests/let_binding
fails=0

check() { if [ "$2" = "1" ]; then echo "  ok   $1"; else echo "  FAIL $1 (saw: $3)"; fails=$((fails+1)); fi; }

out=$($AIML "$DIR/probe.aiml" 2>&1); rc=$?
check "runs cleanly"                              "$([ $rc -eq 0 ] && echo 1)" "rc=$rc; $out"
check "free call inferred i32 (triple 5 -> 15)"   "$(printf '%s' "$out" | grep -q 'got=15'   && echo 1)" "$out"
check "method return inferred i32 (bump -> 16)"    "$(printf '%s' "$out" | grep -q 'total=16' && echo 1)" "$out"
check "string interpolation let"                   "$(printf '%s' "$out" | grep -q 'msg=seed=5' && echo 1)" "$out"

echo "let_binding: $([ $fails -eq 0 ] && echo PASS || echo FAIL)"
[ $fails -eq 0 ]
