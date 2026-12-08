#!/usr/bin/env python3
"""Seed kontor's generic store with every pinned apt .deb of the given Exodus configs.

This is the durable-store seeder for the self-build pipeline. A tag release runs
with *no* masterv2 Actions cache, so `aiml build` must fetch each pinned apt
package from kontor at

    <KONTOR_URL>/generic/apt/<name>/<arch>/<sha256>.deb

content-addressed by the pin's sha256 digest (the same value `aiml build`
verifies the download against -- see spec/68 F68-100b/100e and build.cpp
ensureApt). apt.llvm.org drops superseded LLVM snapshots, so once they age out
the only durable copy is the one in kontor. This script makes sure every pin is
in kontor.

For each apt pin it:
  1. reuses the .deb already in the exodus cache
     (apt/<name>/<arch>/<version>/_download/*.deb) -- restore that cache before
     running this so the LLVM debs apt.llvm.org has dropped are available,
  2. else `apt-get download name:arch=version` (the mirror),
  3. else the permanent Launchpad copy,
checks it against the pinned sha256, and PUTs it to kontor keyed by that digest
(X-Checksum-Sha256). 2xx and 409 (already there) both count as seeded.

Exit status: non-zero if any pin could not be sourced or uploaded, unless
--best-effort is given. A pin that cannot be sourced anywhere is reported by
name -- that is a pin only obtainable from an already-warm cache, and the
release will keep failing on it until a copy is put in kontor by hand.

Usage: seed_kontor.py [--best-effort] exodus.json [exodus2.json ...]
Env:   KONTOR_URL, KONTOR_TOKEN, KONTOR_CA (PEM text)
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

LP = "https://launchpad.net/ubuntu/+archive/primary/+files/"
CACHE = Path("__exodus_cache")


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def from_launchpad(name: str, arch: str, version: str, dest: Path) -> bool:
    bare = version.split(":", 1)[1] if ":" in version else version
    for a in dict.fromkeys([arch, "all"]):
        url = f"{LP}{name}_{bare}_{a}.deb"
        for attempt in range(3):
            try:
                with urllib.request.urlopen(url, timeout=120) as r:
                    data = r.read()
                (dest / f"{name}_{bare}_{a}.deb").write_bytes(data)
                return True
            except urllib.error.HTTPError as e:
                if e.code == 404:
                    break
                time.sleep(2 + attempt * 3)
            except OSError:
                time.sleep(2 + attempt * 3)
    return False


def ensure_deb(name: str, arch: str, version: str, digest: str):
    """Return (path, source) for a verified .deb, or (None, reason)."""
    cdir = CACHE / "apt" / name / arch / version
    dl = cdir / "_download"
    debs = sorted(dl.glob("*.deb")) if dl.exists() else []
    for d in debs:
        if sha256(d) == digest:
            return d, "cache"
    # not in the cache (or digest mismatch) -- fetch fresh
    dl.mkdir(parents=True, exist_ok=True)
    src = "mirror"
    rc = subprocess.run(["apt-get", "download", f"{name}:{arch}={version}"],
                        cwd=dl, capture_output=True, text=True).returncode
    if rc != 0 or not list(dl.glob("*.deb")):
        if from_launchpad(name, arch, version, dl):
            src = "launchpad"
        else:
            return None, "not in cache, mirror, or Launchpad"
    for d in sorted(dl.glob("*.deb")):
        if sha256(d) == digest:
            return d, src
    return None, f"sha256 mismatch (want {digest})"


def put(base: str, ca: str, token: str, name: str, arch: str, digest: str, deb: Path) -> int:
    url = f"{base}/generic/apt/{name}/{arch}/{digest}.deb"
    cmd = ["curl", "--silent", "--show-error", "--max-time", "600", "--cacert", ca,
           "-H", f"Authorization: Bearer {token}", "-H", f"X-Checksum-Sha256: {digest}",
           "-o", "/dev/null", "-w", "%{http_code}", "-X", "PUT", "-T", str(deb), url]
    out = subprocess.run(cmd, capture_output=True, text=True)
    try:
        return int(out.stdout.strip() or "0")
    except ValueError:
        return 0


def main() -> int:
    args = sys.argv[1:]
    best_effort = "--best-effort" in args
    cfgs = [a for a in args if not a.startswith("--")]
    if not cfgs:
        print("usage: seed_kontor.py [--best-effort] exodus.json [...]", file=sys.stderr)
        return 2

    base = os.environ.get("KONTOR_URL", "").rstrip("/")
    token = os.environ.get("KONTOR_TOKEN", "")
    ca_pem = os.environ.get("KONTOR_CA", "")
    if not (base and token and ca_pem):
        print("KONTOR_URL / KONTOR_TOKEN / KONTOR_CA must all be set", file=sys.stderr)
        return 2
    ca_file = tempfile.NamedTemporaryFile("w", suffix=".pem", delete=False)
    ca_file.write(ca_pem if ca_pem.endswith("\n") else ca_pem + "\n")
    ca_file.close()

    # de-duplicate pins across configs (name, arch, version, digest)
    pins = {}
    for c in cfgs:
        for p in json.load(open(c)).get("apt_packages", []):
            key = (p["name"], p.get("arch", "amd64"), p["version"], p.get("digest", ""))
            pins[key] = True
    print(f"{len(pins)} distinct apt pins across {len(cfgs)} configs")

    seeded = already = 0
    no_digest, unsourced, upload_fail = [], [], []
    for (name, arch, version, digest) in sorted(pins):
        what = f"{name}:{arch}={version}"
        if not digest:
            no_digest.append(what)
            print(f"  SKIP  {what}: no pinned digest (cannot content-address)")
            continue
        deb, src = ensure_deb(name, arch, version, digest)
        if deb is None:
            unsourced.append(f"{what} ({src})")
            print(f"  MISS  {what}: {src}")
            continue
        code = put(base, ca_file.name, token, name, arch, digest, deb)
        if code == 409:
            already += 1
            print(f"  have  {what}  (kontor 409, from {src})")
        elif 200 <= code < 300:
            seeded += 1
            print(f"  PUT   {what}  (HTTP {code}, from {src})")
        else:
            upload_fail.append(f"{what} (HTTP {code})")
            print(f"  FAIL  {what}: upload HTTP {code}")

    print("\n=== summary ===")
    print(f"  newly seeded : {seeded}")
    print(f"  already there: {already}")
    print(f"  no digest    : {len(no_digest)}")
    print(f"  UNSOURCED    : {len(unsourced)}")
    print(f"  UPLOAD FAIL  : {len(upload_fail)}")
    for label, items in (("UNSOURCED", unsourced), ("UPLOAD FAIL", upload_fail)):
        for it in items:
            print(f"    {label}: {it}")

    bad = unsourced or upload_fail
    if bad and not best_effort:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
