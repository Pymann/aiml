#!/usr/bin/env bash
# run.sh — `aiml package` (spec/68 §15), `venv update --path` (F68-174), <venv>/kontor.env (§3.1) and
# `aiml venv service` (§16).  Needs no kontor and no systemd: kontor_stub.py is the first, recording
# stand-ins for systemctl and sudo are the second.  Nothing outside the work directory is touched.
set -uo pipefail
cd "$(dirname "$0")/../.."
unset AIML_VENV AIML_VENV_SHELL KONTOR_TOKEN KONTOR_URL KONTOR_CA AIML_WSS_CA SUDO_USER
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"; STUB=
trap '[ -z "$STUB" ] || kill $STUB 2>/dev/null; rm -rf "$WORK"' EXIT
export LC_ALL=C
export AIML_CACHE="$WORK/cache"
fail=0
ok()   { echo "  ok   $1"; }
bad()  { echo "  FAIL $1"; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; [ -z "${out:-}" ] || echo "$out" | tail -4; fi; }
rpath() { readelf -d "$1" 2>/dev/null | sed -n 's/.*(\(RPATH\|RUNPATH\)).*\[\(.*\)\]/\1 \2/p'; }
listing() { tar -tzf "$1" | sed 's#^[^/]*/##' | grep -v '/$' | grep -v '^$' | sort | tr '\n' ' '; }

echo "── aiml package (spec/68 §15) ──"
# A project with a program, a library of its own, and two pinned libraries: one that the program
# loads and one that only the first of them loads — without a search path, as in a distribution.
P="$WORK/proj"; CACHE="$P/__exodus_cache/apt"; mkdir -p "$P/out" "$P/lib/mod/tief" "$P/daten"
pay() { echo "$CACHE/$1/amd64/1.0/payload/usr/lib"; }
mkdir -p "$(pay libinner1)" "$(pay libouter1)"
printf 'int inner(void) { return 40; }\n' > "$WORK/inner.c"
printf 'int inner(void); int outer(void) { return inner() + 1; }\n' > "$WORK/outer.c"
printf 'int outer(void); int mine(void) { return outer() + 1; }\n' > "$WORK/mine.c"
printf 'int mine(void); int main(void) { return mine(); }\n' > "$WORK/main.c"
cc -shared -fPIC -Wl,-soname,libinner.so.1 "$WORK/inner.c" -o "$(pay libinner1)/libinner.so.1.0"
ln -s libinner.so.1.0 "$(pay libinner1)/libinner.so.1"
cc -shared -fPIC -Wl,-soname,libouter.so.1 "$WORK/outer.c" "$(pay libinner1)/libinner.so.1.0" -o "$(pay libouter1)/libouter.so.1"
LONG="$(pay libouter1):$(pay libinner1)"
cc -shared -fPIC -Wl,-soname,libmine.so "$WORK/mine.c" "$(pay libouter1)/libouter.so.1" -Wl,-rpath,"$LONG" -Wl,-rpath-link,"$LONG" -o "$P/out/libmine.so"
cc "$WORK/main.c" "$P/out/libmine.so" -Wl,-rpath,"$P/out:$LONG" -Wl,-rpath-link,"$LONG" -o "$P/out/demo"
printf 'Lizenz\n' > "$P/LICENSE"; printf 'a\n' > "$P/lib/mod/a.aiml"; printf 'b\n' > "$P/lib/mod/tief/b.aiml"
printf 'd\n' > "$P/daten/d.txt"
pins='"apt_packages": [{"name":"libinner1","version":"1.0"},{"name":"libouter1","version":"1.0"}]'
printf '{ "$schema": "exodus.project.config-1.0", "name": "demo", "license_file": "LICENSE", %s }\n' "$pins" > "$P/exodus.json"
printf '{ "$schema": "exodus.project.config-1.0", "name": "mine", "license_file": "LICENSE", %s }\n' "$pins" > "$P/exodus2.json"
manifest() { cat > "$P/aiml.tool.json" <<EOT
{ "name": "demo", "version": "0.3.0", "configs": ["exodus.json", "exodus2.json"],
  "programs": ["out/demo"], "libraries": ["out/libmine.so"],
  "files": [ { "from": "daten/d.txt" }, { "from": "lib/**/*.aiml", "to": "lib/demo-builtin" }${1:-} ] }
EOT
}
manifest
pack() { out=$(cd "$P" && "$AIML" package "$@" 2>&1); rc=$?; }
pack
A="$P/out/dist/demo-0.3.0-linux-x86_64.tar.gz"
check "packs with the version of aiml.tool.json into out/dist" '[ $rc -eq 0 ] && [ -f "$A" ]'
check "holds programs, libraries, files, the licence once, the version and the pinned libraries (F68-170/171/173)" \
  '[ "$(listing "$A")" = "LICENSE bin/demo daten/d.txt lib/demo-builtin/mod/a.aiml lib/demo-builtin/mod/tief/b.aiml lib/demo.version lib/libinner.so.1 lib/libmine.so lib/libouter.so.1 " ]'
check "everything lies in one directory <name>-<version>-linux-<arch>" \
  '[ "$(tar -tzf "$A" | cut -d/ -f1 | sort -u)" = demo-0.3.0-linux-x86_64 ]'
check "the .sha256 fits" '(cd "$P/out/dist" && sha256sum -c --quiet demo-0.3.0-linux-x86_64.tar.gz.sha256)'
mkdir "$WORK/x"; tar -xzf "$A" -C "$WORK/x"; X="$WORK/x/demo-0.3.0-linux-x86_64"
check "the search paths are the package's own, no path of the build machine is left (F68-172)" \
  '[ "$(rpath "$X/bin/demo")" = "RPATH \$ORIGIN/../lib" ] && [ "$(rpath "$X/lib/libmine.so")" = "RPATH \$ORIGIN" ] && ! grep -qF "$WORK" "$X/bin/demo" "$X/lib/libmine.so"'
mv "$P/__exodus_cache" "$WORK/weg"; mv "$P/out/libmine.so" "$WORK/weg.so"
env -i "$X/bin/demo"; rc=$?
mv "$WORK/weg" "$P/__exodus_cache"; mv "$WORK/weg.so" "$P/out/libmine.so"
check "the program runs from the package alone, the library of a library included" '[ $rc -eq 42 ]'
check "the build outputs themselves are untouched" 'rpath "$P/out/demo" | grep -qF "$P/out"'
sum=$(sha256sum < "$A"); touch "$P/daten/d.txt"; (umask 077; cd "$P"; "$AIML" package > /dev/null 2>&1)
check "packing again gives the same bytes (F68-151)" '[ "$sum" = "$(sha256sum < "$A")" ]'
pack --version v9.1 -o "$WORK/anders.tar.gz"
check "--version and -o" '[ $rc -eq 0 ] && tar -xzOf "$WORK/anders.tar.gz" demo-v9.1-linux-x86_64/lib/demo.version | grep -qx v9.1'
refused() { local want="$2"; out=$(cd "$P" && "$AIML" package -o "$WORK/nie.tar.gz" 2>&1); rc=$?
            check "$1" '[ $rc -ne 0 ] && echo "$out" | grep -qF -- "$want" && [ ! -e "$WORK/nie.tar.gz" ]'; }
mv "$P/out/demo" "$P/out/demo.weg"; refused "a program that is not built is refused, not built" "build first"; mv "$P/out/demo.weg" "$P/out/demo"
manifest ', { "from": "daten/*.nix", "to": "x" }'; refused "a pattern without a hit is refused" "matches no file"
manifest ', { "from": "daten/d.txt", "to": "bin/demo" }'; refused "two files with one target are refused, both named" "two files for bin/demo"
manifest; mkdir -p "$P/sub"; printf 'Andere\n' > "$P/sub/LICENSE"; sed -i 's#"LICENSE"#"sub/LICENSE"#' "$P/exodus2.json"
refused "two different licence files of one name are refused (F68-173)" "two different licence files"
sed -i 's#"sub/LICENSE"#"FEHLT"#' "$P/exodus2.json"; refused "a missing licence file is refused, named" "FEHLT"
sed -i 's#"FEHLT"#"LICENSE"#' "$P/exodus2.json"
cp "$P/out/demo" "$WORK/demo.gut"; cc "$WORK/main.c" "$P/out/libmine.so" -Wl,-rpath-link,"$LONG" -o "$P/out/demo"
refused "a program without a search path is refused with the flag to link it with (F68-172)" 'rpath,$ORIGIN/../lib'
cc -shared -fPIC "$WORK/inner.c" -o "$WORK/ohne.so"; printf 'int inner(void); int main(void) { return inner(); }\n' > "$WORK/m2.c"
cc "$WORK/m2.c" "$WORK/ohne.so" -Wl,-rpath,"$WORK/lang/genug" -o "$P/out/demo"
refused "a program that loads a library by a path of this machine is refused" "no soname"
cp "$WORK/demo.gut" "$P/out/demo"

echo "── update from a package file (F68-174) ──"
# Small stand-ins: what counts here is the way of the files, not the compiler in them.
G="$WORK/aimlproj"; mkdir -p "$G/out"
cc -x c - -o "$G/out/aiml" <<<'int main(void) { return 0; }'
cc -x c -shared -fPIC - -o "$G/out/libaiml.so" <<<'int x;'
printf 'neu\n' > "$G/neu.so"; printf 'Lizenz\n' > "$G/LICENSE"
printf '{ "$schema": "exodus.project.config-1.0", "name": "aiml", "license_file": "LICENSE" }\n' > "$G/exodus.json"
printf '{ "name": "aiml", "configs": ["exodus.json"], "programs": ["out/aiml"], "libraries": ["out/libaiml.so"], "files": [{ "from": "neu.so", "to": "lib/libneu.so.1" }] }\n' > "$G/aiml.tool.json"
out=$(cd "$G" && "$AIML" package 2>&1); rc=$?
check "no version anywhere is refused" '[ $rc -ne 0 ] && echo "$out" | grep -q -- "--version"'
for v in v2.0.0.5 v2.0.0.40 v3.0.0.1; do (cd "$G" && "$AIML" package --version $v > /dev/null 2>&1); done
pkg() { echo "$G/out/dist/aiml-$1-linux-x86_64.tar.gz"; }
V="$WORK/v"; "$AIML" venv create "$V" > /dev/null 2>&1; echo v2.0.0.4 > "$V/lib/aiml.version"
update() { out=$(AIML_VENV="$V" "$AIML" venv update "$@" 2>&1); rc=$?; }
update --path "$(pkg v2.0.0.5)" --check
check "--check says what would come, changes nothing" '[ $rc -eq 0 ] && echo "$out" | grep -q "v2.0.0.4 → v2.0.0.5" && [ "$(cat "$V/lib/aiml.version")" = v2.0.0.4 ]'
update --path "$(pkg v2.0.0.5)"
check "the venv is updated from the file" '[ $rc -eq 0 ] && [ "$(cat "$V/lib/aiml.version")" = v2.0.0.5 ] && [ -f "$V/lib/libneu.so.1" ] && grep -q "path:$(pkg v2.0.0.5)" "$V/lib/aiml/aiml.release.json"'
update --path "$(pkg v3.0.0.1)"
check "another major is refused (F68-131)" '[ $rc -ne 0 ] && echo "$out" | grep -q major && [ "$(cat "$V/lib/aiml.version")" = v2.0.0.5 ]'
update --path "$(pkg v2.0.0.40)" --version v2.0.0.41
check "--version must be the file's" '[ $rc -ne 0 ] && echo "$out" | grep -q "is v2.0.0.40, not v2.0.0.41"'
update --path "$A"
check "a package of something else is refused" '[ $rc -ne 0 ] && echo "$out" | grep -q "no package of aiml"'
cp "$(pkg v2.0.0.40)" "$WORK/kaputt.tar.gz"; echo "0000  x" > "$WORK/kaputt.tar.gz.sha256"
update --path "$WORK/kaputt.tar.gz"
check "a .sha256 next to it that does not fit is refused (F68-132)" '[ $rc -ne 0 ] && echo "$out" | grep -q "0000" && [ "$(cat "$V/lib/aiml.version")" = v2.0.0.5 ]'
mkdir "$WORK/flach"; tar -xzf "$(pkg v2.0.0.40)" -C "$WORK/flach" --strip-components=1; tar -C "$WORK/flach" -czf "$WORK/flach.tar.gz" bin lib
update --path "$WORK/flach.tar.gz"
check "the form kontor keeps, without the top directory, works too" '[ $rc -eq 0 ] && [ "$(cat "$V/lib/aiml.version")" = v2.0.0.40 ]'

if [ -x /usr/bin/python3 ]; then
echo "── kontor.env and publishing (§3.1, F68-175) ──"
    K="$WORK/kontor"; mkdir "$K"
    /usr/bin/python3 tests/package/kontor_stub.py "$K" geheim-123 "$WORK/port" & STUB=$!
    for _ in $(seq 100); do [ -f "$WORK/port" ] && break; sleep 0.1; done
    URL="http://127.0.0.1:$(cat "$WORK/port")"
    publish() { out=$(AIML_VENV="$V" "$AIML" package publish "$@" 2>&1); rc=$?; }
    publish "$(pkg v2.0.0.5)"
    check "without a kontor: refused" '[ $rc -ne 0 ] && echo "$out" | grep -q "kontor.env"'
    publish "$(pkg v2.0.0.5)" --kontor "$URL"
    check "without a token: refused" '[ $rc -ne 0 ] && echo "$out" | grep -q KONTOR_TOKEN && [ -z "$(ls -A "$K")" ]'
    printf '# kontor\nexport KONTOR_URL="%s/"\nKONTOR_TOKEN=geheim-123\n' "$URL" > "$V/kontor.env"; chmod 644 "$V/kontor.env"
    publish "$(pkg v2.0.0.5)"
    check "with kontor.env nothing else is needed (F68-181)" '[ $rc -eq 0 ]'
    check "a readable token file gets a warning" 'echo "$out" | grep -q "chmod 600"'
    chmod 600 "$V/kontor.env"
    check "the token is not printed" '! echo "$out" | grep -q geheim'
    T="$K/generic/aiml/v2.0.0.5/aiml-x86_64-linux.tar.gz"
    check "the generic store has the venv form: no top directory, the marker in env" \
      '[ "$(tar -tzf "$T" | grep -v "/$" | sort | tr "\n" " ")" = "LICENSE bin/aiml env lib/aiml.version lib/libaiml.so lib/libneu.so.1 " ] && [ "$(tar -xzOf "$T" env)" = "# aiml venv" ]'
    check "the registry has the image under the version" '[ -f "$K/oci/aiml/manifests/v2.0.0.5" ]'
    publish "$(pkg v2.0.0.5)"
    check "a published version is not replaced (F68-73)" '[ $rc -ne 0 ] && echo "$out" | grep -q "already in kontor"'
    publish "$(pkg v2.0.0.5)" --overwrite
    check "--overwrite replaces it" '[ $rc -eq 0 ]'
    publish "$(pkg v2.0.0.40)" --tag abc123 --tag v2.0.0.40
    publish "$(pkg v2.0.0.40)" --tag abc123
    check "several tags; a tag that is no version moves" '[ $rc -eq 0 ] && [ -f "$K/oci/aiml/manifests/abc123" ] && [ -f "$K/generic/aiml/v2.0.0.40/aiml-x86_64-linux.tar.gz" ]'
    publish "$A"
    check "any project's package can be published" '[ $rc -eq 0 ] && [ -f "$K/generic/demo/0.3.0/demo-x86_64-linux.tar.gz" ] && [ -f "$K/oci/demo/manifests/0.3.0" ]'
    publish "$WORK/flach.tar.gz"
    check "a file that aiml package did not make is refused" '[ $rc -ne 0 ] && echo "$out" | grep -q "aiml package"'

    echo v2.0.0.4 > "$V/lib/aiml.version"
    update
    check "update without arguments takes kontor's newest of the major, not GitHub's (F68-181)" \
      '[ $rc -eq 0 ] && [ "$(cat "$V/lib/aiml.version")" = v2.0.0.40 ] && grep -q "kontor:$URL" "$V/lib/aiml/aiml.release.json"'
    update
    check "again: up to date" '[ $rc -eq 0 ] && echo "$out" | grep -q "up to date"'
    update --kontor http://127.0.0.1:1 --version v2.0.0.5
    check "another --kontor is ignored, and said so" '[ $rc -eq 0 ] && [ "$(cat "$V/lib/aiml.version")" = v2.0.0.5 ] && echo "$out" | grep -q "is ignored"'
    out=$(KONTOR_TOKEN=falsch AIML_VENV="$V" "$AIML" venv update 2>&1); rc=$?
    check "the token of the environment does not count then" '[ $rc -eq 0 ]'
    check "kontor.env survives every update" 'grep -q geheim-123 "$V/kontor.env"'

    # F68-182: the token must not travel
    cp "$V/kontor.env" "$V/kontor.env~"; mkdir -p "$V/share/kontor.env"; echo harmlos > "$V/share/kontor.env/x"
    out=$(AIML_VENV="$V" "$AIML" venv publish --oci --repo probe --tag t1 2>&1); rc=$?
    all=$(for b in "$K"/oci/probe/blobs/*; do gzip -dc "$b" 2>/dev/null; done | tr '\0' '\n')
    check "venv publish --oci leaves kontor.env out, editor copies too (F68-182)" \
      '[ $rc -eq 0 ] && [ -n "$all" ] && ! grep -qa geheim-123 <<<"$all" && echo "$out" | grep -q "left out kontor.env"'
    check "only at the root of the venv" 'grep -qa harmlos <<<"$all"'
    rm -rf "$V/kontor.env~" "$V/share"
    sed -i /KONTOR_URL/d "$V/kontor.env"; update
    check "a kontor.env without KONTOR_URL is refused, not skipped" '[ $rc -ne 0 ] && echo "$out" | grep -q "no KONTOR_URL"'
    rm "$V/kontor.env"
else
    echo "  skip kontor.env and publishing (no /usr/bin/python3)"
fi

echo "── aiml venv service (spec/68 §16) ──"
D="$WORK/dienst"; mkdir -p "$D"; printf '#!/bin/sh\nexec sleep 1\n' > "$D/dienstd"; chmod +x "$D/dienstd"
svc() { printf '{ "name": "dienst", "version": "1.0.0", "files": [{ "from": "dienstd", "to": "bin/dienstd" }], "service": %s }\n' "$1" > "$D/aiml.tool.json"
        out=$(AIML_VENV="$V" "$AIML" venv install dienst --path "$D" 2>&1); rc=$?; }
SHIM="$WORK/shim"; mkdir "$SHIM"; LOG="$WORK/log"
printf '#!/bin/sh\necho "systemctl $*" >> "%s"\n' "$LOG" > "$SHIM/systemctl"
printf '#!/bin/sh\necho "sudo $1" >> "%s"\nexec "$@"\n' "$LOG" > "$SHIM/sudo"; chmod +x "$SHIM"/*
export AIML_SYSTEMD_DIR="$WORK/units"; mkdir "$AIML_SYSTEMD_DIR"
service() { : > "$LOG"; out=$(PATH="$SHIM:$PATH" AIML_VENV="$V" "$AIML" venv service "$@" 2>&1); rc=$?; }
svc '{ "server": { "Unit": { "After": ["network.target", "time-sync.target"] },
       "Service": { "ExecStart": "$AIML_VENV/bin/dienstd --x", "Restart": "on-failure", "RestartSec": 3,
                    "Environment": ["DB=$AIML_VENV/../db", "AIML_VENV=/falsch A=1"], "ReadWritePaths": "${AIML_VENV}/../db" },
       "lan": { "Service": { "Environment": "BIND=0.0.0.0 A=2" } } },
     "log": { "Service": { "ExecStart": "$AIML_VENV/bin/dienstd", "User": "nobody", "IPAddressDeny": "any" }, "Install": { "WantedBy": "graphical.target" } } }'
check "install keeps the declaration in the venv and names the command" '[ $rc -eq 0 ] && [ -f "$V/lib/aiml/aiml.services/dienst.json" ] && echo "$out" | grep -q "service install dienst"'
service show dienst
check "show prints both units and touches nothing" '[ $rc -eq 0 ] && echo "$out" | grep -q "dienst-server.service" && echo "$out" | grep -q "dienst-log.service" && [ ! -s "$LOG" ] && [ -z "$(ls -A "$AIML_SYSTEMD_DIR")" ]'
has() { echo "$out" | grep -qxF -- "$1"; }
check "AIML_VENV is the venv's, the wrong one is gone, the rest stays (F68-191)" 'has "Environment=AIML_VENV=$V" && has "Environment=A=1" && ! echo "$out" | grep -q falsch'
check "\$AIML_VENV is replaced and the path normalized (F68-192)" 'has "ExecStart=$V/bin/dienstd --x" && has "Environment=DB=$WORK/db" && has "ReadWritePaths=$WORK/db"'
check "lists give a line each, other keys pass through" 'has "After=network.target" && has "After=time-sync.target" && has "RestartSec=3"'
check "defaults: the calling user, this machine only, multi-user.target (F68-193)" 'has "User=$(id -un)" && has "IPAddressDeny=any" && has "IPAddressAllow=localhost" && has "WantedBy=multi-user.target"'
check "what is declared is not overruled" 'has "User=nobody" && has "WantedBy=graphical.target"'
service show dienst --lan
check "--lan lays the lan block over it and lifts the restriction (F68-194)" 'has "Environment=BIND=0.0.0.0 A=2" && ! has "Environment=A=1" && ! has "IPAddressAllow=localhost"'
service list
check "list: declared, not set up" '[ $rc -eq 0 ] && echo "$out" | grep -q "dienst-server.service  not set up"'
if command -v systemd-analyze > /dev/null; then
    service install dienst
    check "install writes, enables and starts through sudo" \
      '[ $rc -eq 0 ] && [ -f "$AIML_SYSTEMD_DIR/dienst-server.service" ] && grep -q "systemctl enable dienst-log.service dienst-server.service" "$LOG" && grep -q "systemctl restart" "$LOG" && { [ "$(id -u)" = 0 ] || grep -q "^sudo" "$LOG"; }'
    check "the data directory next to the venv is made" '[ -d "$WORK/db" ]'
    service list
    check "list: set up" 'echo "$out" | grep -q "dienst-server.service  system service"'
    V9="$WORK/v9"; "$AIML" venv create "$V9" > /dev/null 2>&1; (AIML_VENV="$V9" "$AIML" venv install dienst --path "$D") > /dev/null 2>&1
    Vold="$V"; V="$V9"; service install dienst
    check "a unit of another venv is not replaced (F68-195)" '[ $rc -ne 0 ] && echo "$out" | grep -q "belongs to the venv $Vold"'
    V="$Vold"
    svc '{ "server": { "Service": { "ExecStart": "$AIML_VENV/bin/dienstd" } } }'; service install dienst
    check "a service that is no longer declared goes" '[ $rc -eq 0 ] && [ ! -e "$AIML_SYSTEMD_DIR/dienst-log.service" ] && grep -q "disable --now dienst-log.service" "$LOG"'
    cp "$AIML_SYSTEMD_DIR/dienst-server.service" "$WORK/vorher"
    svc '{ "server": { "Service": { "ExecStart": "$AIML_VENV/bin/gibtsnicht" } } }'; service install dienst
    check "what systemd refuses is not set up" '[ $rc -ne 0 ] && echo "$out" | grep -q "systemd refuses" && cmp -s "$WORK/vorher" "$AIML_SYSTEMD_DIR/dienst-server.service"'
    svc '{ "server": { "Service": { "ExecStart": "$AIML_VENV/bin/dienstd" } } }'
    service remove dienst
    check "remove stops and deletes" '[ $rc -eq 0 ] && [ -z "$(ls -A "$AIML_SYSTEMD_DIR")" ] && grep -q "disable --now dienst-server.service" "$LOG"'
    echo "[Unit]" > "$AIML_SYSTEMD_DIR/dienst-server.service"; service install dienst
    check "a unit somebody else wrote is not replaced (F68-195)" '[ $rc -ne 0 ] && [ "$(cat "$AIML_SYSTEMD_DIR/dienst-server.service")" = "[Unit]" ]'
    rm "$AIML_SYSTEMD_DIR/dienst-server.service"
else
    echo "  skip setting services up (no systemd-analyze)"
fi
svc '{ "server": { "Service": { "Type": "simple" } } }'
check "a service without ExecStart is refused (F68-190)" '[ $rc -ne 0 ] && echo "$out" | grep -q ExecStart'
svc '{ "server": { "Service": { "ExecStart": "/bin/true\nUser=root" } } }'
check "a line break in a value is refused" '[ $rc -ne 0 ] && echo "$out" | grep -q "one line each"'
svc '{ "server": { "Servis": {} } }'
check "an unknown section is refused" '[ $rc -ne 0 ] && echo "$out" | grep -q "Servis"'
AIML_VENV="$V" "$AIML" venv remove dienst > /dev/null 2>&1
check "removing the tool takes the declaration along" '[ ! -e "$V/lib/aiml/aiml.services" ]'

[ $fail -eq 0 ] && echo "package: PASS" || echo "package: FAIL"
exit $fail
