#!/usr/bin/env bash
# spec/78 Slice 1a — union declaration static checks (F78-1 / F78-2 / F78-8).
# Checked with --check: the diagnostic matters, not a program run.
set -uo pipefail
cd "$(dirname "$0")/../.."
BIN="${AIML:-./out/aiml/aiml}"
DIR="tests/union_static"
fails=0
want() {
    local file="$1" needle="$2" out rc
    out=$("$BIN" --check "$DIR/$file" 2>&1); rc=$?
    if [ "$rc" -ne 0 ] && printf '%s\n' "$out" | grep -qiF -- "$needle"; then
        echo "  ok   $file: rejected, names '$needle'"
    else
        echo "  FAIL $file: expected a compile error naming '$needle' (rc=$rc)"
        printf '%s\n' "$out" | grep -iE "error|union" | sed 's/^/        /' | head -3
        fails=$((fails+1))
    fi
}
want no_type_enum.aiml        "type_enum"
want scalar_member.aiml       "scalar"
want member_not_in_enum.aiml  "no matching member"
want too_few.aiml             "at least two"
want enum_count_mismatch.aiml "exactly one"
want visitor_incomplete.aiml  "no rule for union member"
want cast_unguarded.aiml      "only allowed directly inside"
want cast_wrong_guard.aiml    "only allowed directly inside"
if [ "$fails" -ne 0 ]; then echo "union_static FAIL ($fails)"; exit 1; fi
echo "union_static PASS"
