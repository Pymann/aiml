#!/usr/bin/env bash
# audit_locations.sh — data-driven audit of diagnostic source locations (spec/49 F49-100).
#
# Every aiml diagnostic must point at a location in the USER's .aiml source, with a
# file, a line AND a column (F49-100). This sweeps the whole .aiml corpus through
# `aiml --check` (which prints structured  sev<TAB>file<TAB>line<TAB>col<TAB>origin<TAB>msg
# records) and flags two location defects, grouped by `origin` (the compiler call site
# that raised the finding — the only stable per-check id until spec/49 "codes" exist):
#
#   col==0            the finding names no column (the YAML Mark knew it; it was dropped)
#   line==EOF         the line equals the file's last line — the tell-tale of a
#                     post-parse pass that fell back to currentLine (end of file)
#                     because the AST node carried no Mark and no fallback line.
#
# It is a REPORT, not a hard gate (like the diagnostics `survey`): run it to see the
# current state and to find the call sites still worth fixing. A fixed call site drops
# out of the lists. `file` is always the .aiml path — a diagnostic must never name a
# .cpp as the source location (the compiler origin lives only in its own column).
#
# Usage: AIML=out/aiml/aiml tests/diagnostics/audit_locations.sh [glob ...]
set -uo pipefail
cd "$(dirname "$0")/../.."
AIML="${AIML:-out/aiml/aiml}"
globs=("$@"); [ "${#globs[@]}" -eq 0 ] && globs=(tests/*.aiml)

tmp=$(mktemp)
scanned=0
for f in "${globs[@]}"; do
    [ -f "$f" ] || continue
    scanned=$((scanned+1))
    last=$(wc -l < "$f")
    "$AIML" "$f" --check 2>/dev/null | grep -E '^(error|warning)	' | \
    while IFS=$'\t' read -r sev file line col origin msg; do
        printf '%s\t%s\t%s\t%s\t%s\n' "$line" "$col" "$last" "$origin" "$file" >> "$tmp"
    done
done

total=$(wc -l < "$tmp")
col0=$(awk -F'\t' '$2==0' "$tmp" | wc -l)
eof=$(awk -F'\t' '$1==$3 && $3>1' "$tmp" | wc -l)
cpp=$(awk -F'\t' '$5 ~ /\.cpp$|\.cpp:/' "$tmp" | wc -l)   # a .cpp in the FILE column = a real leak

echo "scanned $scanned files, $total diagnostics, $(cut -f4 "$tmp" | sort -u | wc -l) distinct checks"
echo "col==0:        $col0"
echo "line==EOF:     $eof"
echo ".cpp-as-file:  $cpp   (must be 0 — the source location is never a compiler file)"
echo
echo "── col==0 by call site (origin) ──"
awk -F'\t' '$2==0{print $4}' "$tmp" | sort | uniq -c | sort -rn
echo
echo "── line==EOF by call site (origin) ──"
awk -F'\t' '$1==$3 && $3>1{print $4}' "$tmp" | sort | uniq -c | sort -rn
rm -f "$tmp"

# Exit non-zero only on a real .cpp-as-file leak; col/EOF are reported, not gated,
# until their call sites are worked through (see LOCATION-AUDIT.md).
[ "$cpp" -eq 0 ]
