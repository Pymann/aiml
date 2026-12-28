#!/usr/bin/env bash
# Builds and runs everything with each compiler given (default: g++ clang++).
set -u
cd "$(dirname "$0")"
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
flags="-Wall -Wextra -Wpedantic -Wshadow -Werror -Iinclude"
san="-g -fsanitize=address,undefined -fno-sanitize-recover=all"
bad=0
ok()   { echo "  ok   $1"; }
fail() { echo "  FAIL $1"; bad=1; }
for cxx in "${@:-g++ clang++}"; do for c in $cxx; do
    echo "== $($c --version | head -1)"
    for mode in "-O0 $san" "-O2"; do
        if $c -std=c++20 $flags $mode tests/basic.cpp -o "$out/basic" && "$out/basic" >"$out/log"; then
            ok "basic ($mode)"; else fail "basic ($mode)"; fi
        if $c -std=c++20 $flags $mode -Iexample example/main.cpp example/runtime.cpp -o "$out/ex" &&
           "$out/ex" | diff - example/expected.txt; then
            ok "example ($mode)"; else fail "example ($mode)"; fi
    done
    "$out/ex" --dot | diff - example/expected.dot && ok "graph" || fail "graph"
    if echo 'struct S{int f(this S&);};' | $c -std=c++23 -Werror -fsyntax-only -xc++ - 2>/dev/null; then
        $c -std=c++23 $flags tests/deducing_this.cpp -o "$out/dt" && "$out/dt" >"$out/log" &&
            ok "deducing_this (C++23)" || fail "deducing_this"
    else echo "  skip deducing_this: compiler lacks C++23 explicit object parameters"; fi
    n=0
    for f in tests/fail/*.cpp; do
        want=$(sed -n '1s,^// EXPECT: ,,p' "$f")
        if $c -std=c++20 -Iinclude -fsyntax-only "$f" 2>"$out/err"; then fail "$f compiles"
        elif ! grep -E 'error' "$out/err" | grep -qE -- "$want"; then fail "$f: other diagnostic"; grep error "$out/err" | head -3
        else n=$((n + 1)); fi
    done
    echo "  ok   $n of $(ls tests/fail/*.cpp | wc -l) programs rejected with the expected diagnostic"
done; done
exit $bad
