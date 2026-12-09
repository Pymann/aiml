#!/usr/bin/env bash
# next_tag.sh — the next release tag of one line, and whether its head may get it.
#
#   next_tag.sh <branch> <major> [<explicit tag>]
#
# <branch> is master or masterv2, <major> 1 or 2.  Prints the tag to create on the branch's
# head (origin/<branch>, which must be fetched with its tags).  Without an explicit tag it is
# the newest v<major>.* tag with its last number counted up (v1.0.2.9 → v1.0.2.10).
# Refuses (exit 1, the reason on stderr):
#   - an explicit tag that is not v<major>.<n>.<n>.<n>, exists already, or is not newer
#     than the newest tag of the line,
#   - a head that already carries a release tag (vN.N.N.N) — there is nothing new to release.
# Used by .github/workflows/tag-release.yml; tested by tests/ci_tag_release/run.sh.
set -euo pipefail
branch="${1:?branch}"
major="${2:?major}"
explicit="${3:-}"

die() { echo "next_tag: $*" >&2; exit 1; }

head=$(git rev-parse --verify --quiet "origin/$branch^{commit}") || die "origin/$branch is not there"
on_head=$(git tag --points-at "$head" | grep -E '^v[0-9]+(\.[0-9]+){3}$' | head -n 1 || true)
[ -z "$on_head" ] || die "$branch ($head) is $on_head already — nothing new to release"

latest=$(git tag -l "v${major}.*" | grep -E "^v${major}(\.[0-9]+){3}$" | sort -V | tail -n 1 || true)

if [ -n "$explicit" ]; then
    [[ "$explicit" =~ ^v${major}(\.[0-9]+){3}$ ]] || die "'$explicit' is no tag of line ${major} (v${major}.<n>.<n>.<n>)"
    git rev-parse --verify --quiet "refs/tags/$explicit" >/dev/null && die "$explicit exists already"
    if [ -n "$latest" ]; then
        newest=$(printf '%s\n%s\n' "$latest" "$explicit" | sort -V | tail -n 1)
        [ "$newest" = "$explicit" ] || die "$explicit is not newer than $latest"
    fi
    echo "$explicit"
    exit 0
fi

[ -n "$latest" ] || die "line ${major} has no tag yet — give the first one explicitly"
prefix="${latest%.*}"
last="${latest##*.}"
echo "${prefix}.$((last + 1))"
