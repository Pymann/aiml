#!/usr/bin/env bash
# run.sh — tools/ci/next_tag.sh, the brain of .github/workflows/tag-release.yml, against a
# throwaway repository: the next tag per line, explicit tags, and every refusal.
set -uo pipefail
cd "$(dirname "$0")/../.."
SCRIPT="$PWD/tools/ci/next_tag.sh"
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
expect() {   # expect <what> <want stdout | "!<reason substring>" (refused)> <args...>
    local what="$1" want="$2"; shift 2
    local out rc
    out=$(cd "$WORK/clone" && bash "$SCRIPT" "$@" 2>"$WORK/err"); rc=$?
    if [ "${want:0:1}" = "!" ]; then
        [ $rc -ne 0 ] && grep -qF -- "${want:1}" "$WORK/err" && ok "$what ($(cat "$WORK/err"))" \
            || bad "$what: rc=$rc out='$out' err='$(cat "$WORK/err")' (wanted the reason '${want:1}')"
    else
        [ $rc -eq 0 ] && [ "$out" = "$want" ] && ok "$what: $out" || bad "$what: rc=$rc out='$out' err='$(cat "$WORK/err")'"
    fi
}
g() { git -C "$1" -c user.name=t -c user.email=t@t "${@:2}"; }

git init -q --bare "$WORK/origin.git"
git init -q "$WORK/src"
g "$WORK/src" commit -q --allow-empty -m one
g "$WORK/src" branch -M master
g "$WORK/src" tag v1.0.2.8
g "$WORK/src" commit -q --allow-empty -m two
g "$WORK/src" tag v1.0.2.9
g "$WORK/src" checkout -q -b masterv2
g "$WORK/src" commit -q --allow-empty -m v2
g "$WORK/src" tag v2.0.0.2
g "$WORK/src" commit -q --allow-empty -m v2-new
g "$WORK/src" checkout -q master
g "$WORK/src" commit -q --allow-empty -m three
g "$WORK/src" tag v1.0.2.10-rc   # not a release tag: ignored
g "$WORK/src" remote add origin "$WORK/origin.git"
g "$WORK/src" push -q origin master masterv2 --tags 2>/dev/null
git clone -q "$WORK/origin.git" "$WORK/clone"

expect "master: the newest v1 tag counted up, numerically"   v1.0.2.10 master 1
expect "masterv2: its own line"                              v2.0.0.3  masterv2 2
expect "an explicit newer tag"                               v1.0.3.0  master 1 v1.0.3.0
expect "an explicit tag of the other major"   "!is no tag of line 1"   master 1 v2.0.1.0
expect "an explicit tag that is older"        "!is not newer than"     master 1 v1.0.2.7
expect "an explicit tag that exists"          "!exists already"        master 1 v1.0.2.9
expect "an explicit tag that is no release tag" "!is no tag of line 1" master 1 v1.0.3
expect "a line without any tag"               "!has no tag yet"        master 3
expect "a branch that is not there"           "!is not there"          nobranch 1
g "$WORK/clone" tag v1.0.2.10 origin/master
expect "a head that is tagged already"        "!nothing new to release" master 1

[ $fail -eq 0 ] && echo "ci_tag_release: PASS" || { echo "ci_tag_release: FAIL"; exit 1; }
