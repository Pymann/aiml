#!/usr/bin/env bash
# Isolated native runtime regressions. Run from any directory with bash.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
cxx="${CXX:-g++}"
flags=(-std=c++17 -O1 -g -fsanitize=address,undefined -ffunction-sections -fdata-sections -pthread -I"$root" -I"$root/src/sys" -I"$root/src/core")
# Process-lifetime registries intentionally retain store and cache entries.
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}"
"$cxx" "${flags[@]}" "$root/src/sys/db_runtime.cpp" "$root/tests/runtime_readiness_native/vec_smoke.cpp" -Wl,--gc-sections -o "$tmp/vec_smoke"
mkdir "$tmp/vec_data"
"$tmp/vec_smoke" "$tmp/vec_data"
"$cxx" "${flags[@]}" "$root/src/sys/db_runtime.cpp" "$root/tests/runtime_readiness_native/vec_churn_smoke.cpp" -Wl,--gc-sections -o "$tmp/vec_churn_smoke"
"$tmp/vec_churn_smoke"
"$cxx" "${flags[@]}" "$root/src/sys/asset_runtime.cpp" "$root/tests/runtime_readiness_native/asset_smoke.cpp" -Wl,--gc-sections -o "$tmp/asset_smoke"
"$tmp/asset_smoke"
"$cxx" "${flags[@]}" "$root/src/sys/db_tx_journal.cpp" "$root/tests/runtime_readiness_native/tx_journal_smoke.cpp" -Wl,--wrap=write,--wrap=fsync -o "$tmp/tx_journal_smoke"
mkdir "$tmp/tx_journal_data"
"$tmp/tx_journal_smoke" "$tmp/tx_journal_data"
"$cxx" "${flags[@]}" "$root/src/sys/db_tx_journal.cpp" "$root/src/sys/db_tx_domain.cpp" "$root/tests/runtime_readiness_native/tx_domain_smoke.cpp" -Wl,--wrap=write,--wrap=fsync,--wrap=_Znwm -o "$tmp/tx_domain_smoke"
mkdir "$tmp/tx_domain_data"
"$tmp/tx_domain_smoke" "$tmp/tx_domain_data"
"$cxx" "${flags[@]}" "$root/src/sys/db_tx_journal.cpp" "$root/src/sys/db_tx_domain.cpp" "$root/src/sys/db_tx_runtime.cpp" "$root/tests/runtime_readiness_native/tx_gateway_smoke.cpp" -o "$tmp/tx_gateway_smoke"
mkdir "$tmp/tx_gateway_data"
"$tmp/tx_gateway_smoke" "$tmp/tx_gateway_data"
"$cxx" "${flags[@]}" "$root/src/sys/db_tx_journal.cpp" "$root/src/sys/db_tx_domain.cpp" "$root/src/sys/db_tx_runtime.cpp" "$root/tests/runtime_readiness_native/tx_concurrency_smoke.cpp" -Wl,--wrap=fsync -o "$tmp/tx_concurrency_smoke"
mkdir "$tmp/tx_concurrency_data"
"$tmp/tx_concurrency_smoke" "$tmp/tx_concurrency_data"
"$cxx" "${flags[@]}" "$root/src/sys/db_tx_journal.cpp" "$root/src/sys/db_tx_domain.cpp" "$root/src/sys/db_tx_runtime.cpp" "$root/tests/runtime_readiness_native/tx_read_status_smoke.cpp" -o "$tmp/tx_read_status_smoke"
mkdir "$tmp/tx_read_status_data"
"$tmp/tx_read_status_smoke" "$tmp/tx_read_status_data"
"$cxx" "${flags[@]}" "$root/src/sys/asset_lease_runtime.cpp" "$root/tests/runtime_readiness_native/asset_lease_smoke.cpp" -Wl,--gc-sections -o "$tmp/asset_lease_smoke"
"$tmp/asset_lease_smoke"
