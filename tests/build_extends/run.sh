#!/usr/bin/env bash
# SPEC: 68_venv,72_build_defines
# run.sh — variants of one build configuration (spec/68 §7.6): `extends` merges objects key by
# key and replaces everything else, a chain is followed, a cycle is refused, an `abstract`
# configuration is never built, two configurations with one name are refused — and the
# configuration's `defines` reach the program (spec/72 F72-1).
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
LIBDIR="$ROOT/out/libaiml"
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1 AIML="$AIML"
fail=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
P="$WORK/proj"; mkdir -p "$P"
build() { OUT=$(cd "$P" && "$AIML" build "$@" 2>&1); RC=$?; }

cat > "$P/app.aiml" <<'EOT'
- decl: [edition, string, "unset"]
- def:
    name: main
    return: i32
    body:
      - print: ["app edition=${edition} check=${license_check}"]
      - return: 0
EOT
cat > "$P/other.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body:
      - print: ["other source"]
      - return: 0
EOT
cat > "$P/exodus.base.json" <<EOT
{
    "\$schema": "exodus.project.config-1.0",
    "abstract": true,
    "version": "0.1.0",
    "output_type": "executable",
    "sources": ["app.aiml"],
    "compiler": { "name": "\$AIML" },
    "linker": { "name": "g++", "libraries": ["aiml", "pthread", "dl"],
                "library_paths": ["$LIBDIR"] },
    "artifact_in_cwd": true,
    "defines": { "license_check": false, "edition": "community" }
}
EOT
cat > "$P/exodus.json" <<'EOT'
{ "$schema": "exodus.project.config-1.0", "extends": "exodus.base.json", "name": "app_free" }
EOT
cat > "$P/exodus-licensed.json" <<'EOT'
{ "$schema": "exodus.project.config-1.0", "extends": "exodus.base.json", "name": "app_licensed",
  "defines": { "license_check": true } }
EOT
mkdir -p "$P/variants"
cat > "$P/variants/pro.json" <<'EOT'
{ "$schema": "exodus.project.config-1.0", "extends": "../exodus-licensed.json", "name": "app_pro",
  "defines": { "edition": "pro" } }
EOT

build -c exodus.json
[ $RC -eq 0 ] && [ -x "$P/app_free" ] && ok "a variant builds from its base" || bad "free build (rc=$RC): $OUT"
R=$("$P/app_free" 2>&1)
[ "$R" = "app edition=community check=false" ] && ok "the base's defines reach the program" || bad "free run: $R"
build -c exodus-licensed.json
R=$("$P/app_licensed" 2>&1)
[ "$R" = "app edition=community check=true" ] && ok "an object is merged key by key" || bad "licensed run (rc=$RC): $R / $OUT"
build -c variants/pro.json
R=$("$P/app_pro" 2>&1)
[ "$R" = "app edition=pro check=true" ] && ok "a chain, relative to the file that says extends" || bad "pro run (rc=$RC): $R / $OUT"

cat > "$P/listed.json" <<'EOT'
{ "$schema": "exodus.project.config-1.0", "extends": "exodus.base.json", "name": "app_other",
  "sources": ["other.aiml"] }
EOT
build -c listed.json
R=$("$P/app_other" 2>&1)
[ "$R" = "other source" ] && ok "a list is replaced, not appended" || bad "list replace (rc=$RC): $R / $OUT"
rm "$P/listed.json"

build -c exodus.base.json
[ $RC -ne 0 ] && printf '%s' "$OUT" | grep -q "abstract" && ok "-c on an abstract configuration is an error" || bad "abstract -c (rc=$RC): $OUT"
rm -f "$P"/app_*
build --all
if [ $RC -eq 0 ] && [ -x "$P/app_free" ] && [ -x "$P/app_licensed" ] && ! printf '%s' "$OUT" | grep -q "exodus.base.json.*abstract"; then
    ok "--all builds the variants and skips the abstract base"
else bad "--all (rc=$RC): $OUT"; fi

cat > "$P/twin.json" <<'EOT'
{ "$schema": "exodus.project.config-1.0", "extends": "exodus.base.json", "name": "app_free" }
EOT
build -c exodus.json -c twin.json
[ $RC -ne 0 ] && printf '%s' "$OUT" | grep -q "app_free" && ok "two configurations with one name are refused" || bad "same name (rc=$RC): $OUT"
rm "$P/twin.json"

cat > "$P/loop_a.json" <<'EOT'
{ "$schema": "exodus.project.config-1.0", "extends": "loop_b.json", "name": "loop_one" }
EOT
cat > "$P/loop_b.json" <<'EOT'
{ "$schema": "exodus.project.config-1.0", "extends": "loop_a.json", "name": "loop_two" }
EOT
build -c loop_a.json
[ $RC -ne 0 ] && printf '%s' "$OUT" | grep -q "cycle" && ok "a cycle of extends is an error" || bad "cycle (rc=$RC): $OUT"

[ $fail -eq 0 ] && echo "build_extends: PASS" || { echo "build_extends: FAIL"; exit 1; }
