#!/usr/bin/env bash
# run.sh — `aiml venv deps fetch` (spec/68 §12): fetch the pinned apt
# packages of a venv's exodus configs — mirror first, then Launchpad's
# permanent +files archive — each verified against its sha256 pin.
#
# apt-get and dpkg-deb are faked on PATH so the test needs no real packages;
# AIML_LAUNCHPAD_BASE points the fallback at a local server (F68-156).
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"
SRV=""
cleanup() { [ -n "$SRV" ] && kill "$SRV" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT
fail=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

echo "── aiml venv deps fetch (spec/68 §12) ──"
unset AIML_VENV        # the verbs below name their venv explicitly (F68-3)

VENV="$WORK/v"
"$AIML" venv create "$VENV" >/dev/null 2>&1 \
    || { echo "  FAIL could not create the venv"; exit 1; }

# A fake .deb with a known sha256.
DEB="$WORK/fake.deb"
printf 'fake-deb-bytes' > "$DEB"
SHA=$(sha256sum "$DEB" | cut -d' ' -f1)

# Fakes on PATH.  apt-get download copies the .deb in when APT_MODE=hit, else
# fails so the Launchpad fallback is taken.  dpkg-deb -x makes the payload dir.
BIN="$WORK/bin"; mkdir -p "$BIN"
cat > "$BIN/apt-get" <<EOF
#!/bin/sh
[ "\$1" = "download" ] || exit 0
[ "\${APT_MODE:-hit}" = "hit" ] || { echo "E: not found" >&2; exit 1; }
cp "$DEB" "./\${2%%:*}_fetched.deb"
EOF
chmod +x "$BIN/apt-get"
cat > "$BIN/dpkg-deb" <<'EOF'
#!/bin/sh
[ "$1" = "-x" ] && mkdir -p "$3"
exit 0
EOF
chmod +x "$BIN/dpkg-deb"

# A local server for the Launchpad fallback (the filename is epoch-stripped).
LPDIR="$WORK/lp"; mkdir -p "$LPDIR"
cp "$DEB" "$LPDIR/libfoo_2.3-4_amd64.deb"
python3 - "$LPDIR" > "$WORK/port" 2>/dev/null <<'PY' &
import http.server, socketserver, sys, os
os.chdir(sys.argv[1])
with socketserver.TCPServer(("127.0.0.1", 0),
                            http.server.SimpleHTTPRequestHandler) as s:
    print(s.server_address[1], flush=True)
    s.serve_forever()
PY
SRV=$!
for _ in $(seq 1 50); do [ -s "$WORK/port" ] && break; sleep 0.1; done
PORT=$(cat "$WORK/port" 2>/dev/null)

# An exodus config pinning one package (epoch 1: in the version).
CFG="$WORK/exodus-test.json"
cat > "$CFG" <<EOF
{ "name": "t",
  "apt_packages": [
    { "name": "libfoo", "arch": "amd64", "version": "1:2.3-4", "digest": "$SHA" }
  ] }
EOF
CDIR="$WORK/cache/apt/libfoo/amd64/1:2.3-4"

# 1) Mirror hit: apt-get finds it, sha256 matches the pin.
rm -rf "$WORK/cache"
out=$(APT_MODE=hit PATH="$BIN:$PATH" AIML_VENV="$VENV" "$AIML" venv deps fetch \
        --config "$CFG" --cache "$WORK/cache" 2>&1); rc=$?
check "mirror hit: succeeds and extracts into the cache (F68-154/155)" \
    '[ $rc -eq 0 ] && [ -d "$CDIR/payload" ] && ls "$CDIR/_download"/*.deb >/dev/null 2>&1'
check "mirror hit: reported as a mirror fetch" 'echo "$out" | grep -q "1 mirror"'

# 2) Cache hit: a second run reuses it.
out=$(APT_MODE=hit PATH="$BIN:$PATH" AIML_VENV="$VENV" "$AIML" venv deps fetch \
        --config "$CFG" --cache "$WORK/cache" 2>&1); rc=$?
check "cache hit: second run reuses the cache" \
    '[ $rc -eq 0 ] && echo "$out" | grep -q "1 cached"'

# 3) Launchpad fallback: apt-get fails, the .deb comes from the local server,
#    the epoch is stripped from the filename, sha256 matches.
rm -rf "$WORK/cache"
out=$(APT_MODE=miss AIML_LAUNCHPAD_BASE="http://127.0.0.1:$PORT/" \
        PATH="$BIN:$PATH" AIML_VENV="$VENV" "$AIML" venv deps fetch \
        --config "$CFG" --cache "$WORK/cache" 2>&1); rc=$?
check "launchpad fallback: succeeds when the mirror misses (F68-156)" \
    '[ $rc -eq 0 ] && [ -d "$CDIR/payload" ]'
check "launchpad fallback: reported as a launchpad fetch" \
    'echo "$out" | grep -q "launchpad: libfoo=1:2.3-4"'

# 4) Digest mismatch is an error and leaves nothing in the cache.
rm -rf "$WORK/cache"
cat > "$WORK/bad.json" <<EOF
{ "name": "t",
  "apt_packages": [
    { "name": "libfoo", "arch": "amd64", "version": "2.3-4",
      "digest": "0000000000000000000000000000000000000000000000000000000000000000" }
  ] }
EOF
out=$(APT_MODE=hit PATH="$BIN:$PATH" AIML_VENV="$VENV" "$AIML" venv deps fetch \
        --config "$WORK/bad.json" --cache "$WORK/cache" 2>&1); rc=$?
check "digest mismatch: fails, names sha256, cache entry removed" \
    '[ $rc -ne 0 ] && echo "$out" | grep -qi "sha256" && [ ! -d "$WORK/cache/apt/libfoo/amd64/2.3-4" ]'

# 4b) Without --cache: the venv's own __exodus_cache, $EXODUS_CACHE notwithstanding (F68-2).
out=$(APT_MODE=hit PATH="$BIN:$PATH" EXODUS_CACHE="$WORK/elsewhere" AIML_VENV="$VENV" "$AIML" venv deps fetch \
        --config "$CFG" 2>&1); rc=$?
check "no --cache: fetched into <venv>/__exodus_cache, nowhere else (F68-2)" \
    '[ $rc -eq 0 ] && [ -d "$VENV/__exodus_cache/apt/libfoo/amd64/1:2.3-4/payload" ] && [ ! -e "$WORK/elsewhere" ]'

# 5) Grammar: `deps` with no sub, and --config on another verb, are refused.
AIML_VENV="$VENV" "$AIML" venv deps >/dev/null 2>&1; rc=$?
check "deps with no subcommand is refused" '[ $rc -ne 0 ]'
AIML_VENV="$VENV" "$AIML" venv list --config "$CFG" >/dev/null 2>&1; rc=$?
check "--config on a non-deps verb is refused" '[ $rc -ne 0 ]'

exit $fail
