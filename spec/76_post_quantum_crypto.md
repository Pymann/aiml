# Post-quantum crypto migration — OpenSSL 3.5 and hybrid ML-KEM TLS (plan, draft 2026-12-02)

Status: **plan / draft**, not yet decided.  Guiding constraint: **break nothing that works today.**

The goal is quantum-safe cryptography across aiml.  The strategy, in order of leverage:

1. Raise aiml's OpenSSL from 3.0 to **3.5** — then TLS 1.3 protects connections with a **hybrid
   ML-KEM** key exchange automatically, with no application code change.
2. Versioned **license leases signed with ML-DSA** (a later spec).
3. **Certificates on ML-DSA** (a later spec).

Webhook HMAC, password hashing and tokens are already quantum-resistant (symmetric / hash-based) and
are out of scope here.

## 1. What the code does today (investigated, not assumed)

- OpenSSL arrives as **apt packages**, pinned to Ubuntu's **3.0.13**: `libssl-dev` (headers) and
  `libssl3t64` (runtime), in both `exodus.json` and `exodus2.json`.  `git_packages` and
  `conan_packages` are empty — every dependency today is apt; nothing is built from source.
- TLS lives in `src/sys`: `tls_runtime.{h,cpp}`, the HTTPS client in `http_runtime.cpp`, and the
  WebSocket client/server in `ws_runtime.cpp`.  They create contexts with `TLS_client_method()` /
  `TLS_server_method()`, set `SSL_CTX_set_min_proto_version(..., TLS1_2_VERSION)`, use the **default**
  cipher/group configuration, and verify with the system trust store.
- There are **no `OPENSSL_VERSION_NUMBER` guards** anywhere in `src/sys` — the code does not branch on
  the OpenSSL version and asserts no minimum beyond what it links against.
- Hashing / HMAC is in `hash_runtime.cpp` (symmetric, already PQ-safe).
- SAML XML-DSig verification (`saml_runtime.cpp`) uses **`xmlsec1-openssl`** (apt), which is itself
  linked against the apt OpenSSL 3.0.  This is the one component coupled to the OpenSSL version.

## 2. The key finding: hybrid ML-KEM needs no source change

OpenSSL 3.5 adds ML-KEM and the hybrid groups (e.g. `X25519MLKEM768`) to the **default** TLS 1.3
group list, and a 3.5 client and 3.5 server negotiate them automatically.  Because aiml's contexts
(a) allow TLS 1.3 (min is 1.2, so 1.3 is on), and (b) use the default groups, **linking aiml against
OpenSSL ≥ 3.5 is sufficient** for hybrid-PQ TLS on every aiml↔aiml connection — no change to
`tls_runtime` / `http_runtime` / `ws_runtime`.

- **F76-1** The migration's first stage is a **build/link change only**, not a code change.

**Why this breaks nothing (additive by design).**

- **F76-2** Hybrid key exchange is offered *in addition to* the classical groups.  Against a peer that
  does not speak ML-KEM (any pre-3.5 endpoint, a browser, a load balancer), the handshake falls back
  to the classical group exactly as today.  The TLS 1.2 path is untouched.  So a 3.5-linked aiml
  still interoperates with every endpoint it talks to now.
- **F76-3** The OpenSSL 3.x series is API/ABI-stable; 3.0 → 3.5 adds, it does not remove, the symbols
  aiml uses.  No source edit is required to *compile* against 3.5 either.

## 3. The real work, and the one real risk: the build

3.5 is **not** in Ubuntu's apt (24.04 ships 3.0.x), so it must be **built from source**.  The
`openssl/openssl` GitHub repo (tag `openssl-3.5.9` at time of writing) is reachable from the build's
allowlisted network, so a `git_packages` entry can fetch and `./Configure && make` it — this
introduces the first from-source dependency in the project.

- **F76-4** **The xmlsec coupling is likely a non-issue — same soname + ABI.**  OpenSSL keeps the
  same shared-object soname across the whole 3.x series — the apt 3.0.13 ships `libcrypto.so.3` /
  `libssl.so.3`, and a from-source 3.5 is again `libcrypto.so.3` — and OpenSSL guarantees ABI
  compatibility *within* major 3 (opaque structs since 3.0).  So if aiml links/rpaths the 3.5
  `libcrypto.so.3` and the apt `libssl` paths are **replaced** (not added alongside) so only one copy
  is on the effective search path, the apt `xmlsec1-openssl` — which dynamically links the soname
  `libcrypto.so.3` — transparently resolves to the 3.5 library at run time and runs against it
  unchanged.  There is then no "two libcrypto in one process" problem and **xmlsec need not be
  rebuilt**.  This is verified, not assumed, by the SAML verify test against the 3.5 link (Stage B).
  Fallback only if that test fails: build `xmlsec1` from source (upstream has 1.3.13; apt is 1.2.39)
  against the new OpenSSL.

## 4. Migration, staged — each stage verified before the next

- **F76-10** **Stage A — OpenSSL 3.5 from source, aiml relinked.**  Add `openssl-3.5.9` as a
  `git_packages` build; point the OpenSSL include/lib/link paths at it instead of the apt `libssl`;
  leave all `src/sys` code unchanged.  **Verify (the "break nothing" gate):** full build green; the
  whole existing crypto test surface passes (hashing/HMAC, the TLS client and server, HTTP(S), the
  WebSocket paths); add a test that a 3.5↔3.5 handshake reports a hybrid group via
  `SSL_get0_group_name` / `SSL_get_negotiated_group`, and a test that a handshake against a
  classical-only peer still succeeds (fallback).  Do this on `exodus.json` (v1) first.
- **F76-11** **Stage B — xmlsec.**  Expected to be a no-op beyond verification (F76-4): keep the apt
  `xmlsec1-openssl`, confirm the SAML verify test (`saml_runtime`) passes against the 3.5 link.  Only
  if it fails, build `xmlsec1` from source against 3.5.
- **F76-12** **Stage C — mirror to v2.**  Apply the same build change to `exodus2.json`.  OpenSSL is
  independent of the LLVM-23 difference between the lines, so no interaction is expected; verify the
  v2 build and crypto tests the same way.
- **F76-13** **Stage D+ — ML-DSA.**  Only after TLS is hybrid and stable: versioned license leases
  signed with ML-DSA, then ML-DSA certificates.  Each its own spec; both are additive (a new lease
  format version and a new cert type), designed to verify old formats during transition so nothing
  old breaks.

## 5. Rollback

The Stage-A/B/C change is confined to the **build configuration** (a `git_packages` entry and the
OpenSSL path settings) plus possibly a from-source xmlsec.  There are **no `src/sys` source edits** to
undo.  Reverting the build config restores the apt 3.0 link exactly.  So the upgrade is reversible at
the granularity of a config revert.

## 6. Open questions (to settle before the build swap)

- Pin policy: track `openssl-3.5.x` latest patch, or pin an exact tag and bump deliberately?
- Build cost: OpenSSL from source lengthens CI; is a cached/prebuilt artifact wanted, or is the
  compile-time acceptable?
- Do we also want to *prefer* (not just allow) the hybrid group via `SSL_CTX_set1_groups_list`, or
  rely on the 3.5 default order?  (Default is enough for F76-1; an explicit list documents intent.)

## 7. Recommended first step

Prototype **Stage A** on a branch off master (clear of any release): add the OpenSSL 3.5 source build,
relink, and prove the build + the full crypto test suite stay green, with the two new handshake tests
(hybrid negotiated; classical fallback).  Nothing merges until that gate is green on both lines.
