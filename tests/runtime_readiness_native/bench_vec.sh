#!/usr/bin/env bash
# Native exact-search benchmark. Linux ru_maxrss in KiB; self-hit recall@1 is
# a sanity check, not an ANN quality evaluation. One process per configuration.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
"${CXX:-g++}" -std=c++17 -O3 -ffunction-sections -fdata-sections -pthread \
  -I"$root" -I"$root/src/sys" -I"$root/src/core" "$root/src/sys/db_runtime.cpp" \
  "$root/tests/runtime_readiness_native/vec_benchmark.cpp" -Wl,--gc-sections -o "$tmp/benchmark"
echo 'rows,dimensions,clients,queries_per_client,ingestion_ms,p50_ms,p95_ms,p99_ms,queries_per_second,peak_rss_kib,self_hit_recall1'
for cfg in "1000 64 1 32" "100000 64 1 32" "100000 256 4 16" "1000000 64 1 32" "1000000 64 4 16"; do
  read -r -a args <<< "$cfg"
  "$tmp/benchmark" "${args[@]}"
done
