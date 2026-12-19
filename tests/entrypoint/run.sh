#!/usr/bin/env bash
# SPEC: 75_entrypoint
# run.sh — the venv entrypoint (spec/75): `aiml build --run` runs the configuration's
# entrypoint after a successful build, under the venv env, forwarding `-- args` and
# propagating its exit code; `--run` without an entrypoint is an error; a plain build
# never runs it.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1

VENV="$WORK/v"
"$AIML" venv create "$VENV" > /dev/null 2>&1 || { echo "cannot make a venv"; exit 1; }
CLEANPATH="$VENV/bin:$(dirname "$(command -v g++)")"
for p in /usr/bin /bin; do case ":$CLEANPATH:" in *":$p:"*) ;; *) CLEANPATH="$CLEANPATH:$p";; esac; done
inv() { (cd "$1" && shift && env -i HOME="$WORK" AIML_CACHE="$AIML_CACHE" AIML_MEM_V3=1 \
          PATH="$CLEANPATH" AIML_VENV="$VENV" AIML="$VENV/bin/aiml" "$VENV/bin/aiml" build "$@" 2>&1); }

P="$WORK/proj"; mkdir -p "$P"
cat > "$P/main.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body:
      - print: ["built"]
      - return: 0
EOT
# the entrypoint: echoes its forwarded args and whether the venv env was sourced
cat > "$P/launch.sh" <<'EOT'
#!/bin/sh
echo "EP args=[$*]"
[ -n "$AIML_VENV" ] && echo "EP venv_ok"
[ -x "$AIML" ] && echo "EP aiml_ok"
exit 0
EOT
chmod +x "$P/launch.sh"
cat > "$P/fail.sh" <<'EOT'
#!/bin/sh
exit 3
EOT
chmod +x "$P/fail.sh"
cfg() {  # cfg <file> <extra-json>
cat > "$P/$1" <<EOT
{
    "\$schema": "exodus.project.config-1.0",
    "name": "${2:-app}", "version": "0.1.0", "output_type": "executable",
    "sources": ["main.aiml"],
    "compiler": { "name": "\$AIML", "lang_standard": "17", "flags": [] },
    "linker": { "name": "g++", "flags": ["-Wl,-rpath,\$ORIGIN/../lib"],
                "libraries": ["aiml", "pthread", "dl"], "library_paths": ["\$AIML_VENV/lib"] },
    "artifact_in_cwd": true, "optimization": "2", "debug": false, "jobs": 4,
    "env": { "AIML_MEM_V3": "1" }${3:-}
}
EOT
}

# ── F75-3/4: --run runs the entrypoint after the build, forwards args, under the env ──
cfg exodus.json app ', "entrypoint": "launch.sh"'
out=$(inv "$P" -c exodus.json --run -- hello world); rc=$?
[ $rc -eq 0 ] && [ -x "$P/app" ] && echo "$out" | grep -q 'EP args=\[hello world\]' \
  && ok "--run runs the entrypoint after the build and forwards -- args (F75-3/4)" \
  || { bad "--run / arg forwarding (rc=$rc)"; echo "$out" | tail -4; }
echo "$out" | grep -q 'EP venv_ok' && echo "$out" | grep -q 'EP aiml_ok' \
  && ok "the entrypoint runs under the venv env (AIML_VENV/AIML set) (F75-2)" \
  || bad "entrypoint not run under the venv env"

# ── a plain build never runs it ──
out=$(inv "$P" -c exodus.json); rc=$?
[ $rc -eq 0 ] && ! echo "$out" | grep -q 'EP args=' \
  && ok "a build without --run never runs the entrypoint (F75-3)" \
  || bad "plain build ran the entrypoint"

# ── F75-4: the entrypoint's exit code becomes the command's ──
cfg exodus-fail.json appf ', "entrypoint": "fail.sh"'
out=$(inv "$P" -c exodus-fail.json --run); rc=$?
[ $rc -eq 3 ] && ok "the entrypoint's non-zero exit code is propagated (F75-4)" \
             || { bad "exit code not propagated (rc=$rc)"; echo "$out" | tail -3; }

# ── inline entrypoint string ──
cfg exodus-inline.json appi ', "entrypoint": "echo EP inline $1"'
out=$(inv "$P" -c exodus-inline.json --run -- ZZZ); rc=$?
[ $rc -eq 0 ] && echo "$out" | grep -q 'EP inline ZZZ' \
  && ok "an inline entrypoint string runs and sees forwarded args (F75-1)" \
  || { bad "inline entrypoint (rc=$rc)"; echo "$out" | tail -3; }

# ── --run with no entrypoint is a named error ──
cfg exodus-none.json appn
out=$(inv "$P" -c exodus-none.json --run); rc=$?
[ $rc -ne 0 ] && echo "$out" | grep -q 'has no entrypoint' \
  && ok "--run without an entrypoint is a named error (F75-3)" \
  || { bad "missing-entrypoint not reported (rc=$rc)"; echo "$out" | tail -3; }

[ $fail -eq 0 ] && echo "PASS entrypoint" || echo "FAIL entrypoint"
exit $fail
