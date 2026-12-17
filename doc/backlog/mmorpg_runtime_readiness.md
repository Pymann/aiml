# MMO runtime readiness backlog

Scope: reusable AIML primitives required by [The Unknown](https://github.com/Pymann/the_unknown/blob/main/doc/agentic_mmorpg_aiml_readiness.md). Gameplay, lore, asset metadata, provider quotas and crafting rules remain in the application. This is a staged implementation plan. Do not treat the roadmap as a report that all features are implemented.

## P0: durable multi-store transactions (spec/31)

- [x] Implement the standalone POSIX decision journal (version, contiguous decision ID, bounded serialized operations, header and frame CRCs, exclusive journal file lock, fsync before acknowledgment, torn-tail recovery). Linux native ASan/UBSan tests cover all byte cuts of the last frame, corruption, write/fsync errors and process exit after commit. This does not yet provide public ACID.
- [ ] Integrate journal with the transaction coordinator, existing store/index writes, cross-process exclusion and durable applied watermark. Verify actual power-loss and checkpoint/recovery on supported platforms.
- [x] Opt-in journal-managed native byte KV domain: staging, read-your-writes, serializable optimistic domain-wide revision checking, rollback, durable replay, atomic publication of prepared staged-key map nodes, fail-closed handling of indeterminate commit. Native acceptance tests pass with ASan/UBSan.
- [x] Add an explicit opt-in text gateway `db.tx_*` with non-reused opaque tokens, status checks, copying reads and JIT/AOT native symbol registrations. Native ABI tests pass; fresh compiler/AIML gateway and corpus CI pending.
- [ ] Extend the text gateway to typed model/byte schemas and integrate existing KV/store WALs and secondary indexes only with a tested migration and isolation contract. Sparse publication now avoids cloning untouched data. Legacy `db.begin/commit/rollback` remain non-transactional compatibility stubs returning 0.
- [ ] Ensure secondary indexes reflect only committed values; atomic unique reservation or compare-and-set. Preserve existing WAL formats or provide a tested migration.
- [ ] Recovery must be idempotent and tolerate a torn tail and interrupted checkpoint. Coordinate or reject concurrent process writers. Keep per-session ownership and handle lifetimes explicit.
- [ ] Crash tests before/after each journal write, durable commit and application of the changes, plus simulated write/fsync failures and concurrent conflicting reservation.
- [x] Preserve legacy zero-argument stub behavior (return 0), with new actual AIML regression fixture. Only the opt-in `db.tx_*` API provides atomicity; fresh compiler execution pending.
- [ ] Enable the future transaction contract test under tests/_proposals after the behavior exists.

## P1: asset lifetime (spec/44_7)

- [ ] Inventory every texture owner and alias (render handles, material/prefab caches, runtime registrations, attachments), introduce explicit pins/leases or verified reference ownership. No raw-pointer eviction.
- [ ] Track last access at actual use, not merely stem lookup; budget by bytes where known; run eviction on the context-owning render thread.
- [ ] Exclude pinned/visible assets; safely release exactly once, including overwritten and aliased stems. Retain bundled lookup and dynamic manifest reload metadata.
- [ ] Tests: two aliases of one texture, pinned asset across an eviction pass, unpin/reload, replacement with live handles, repeated zone transitions with plateau in CPU/GPU usage, headless and native/WASM target.
- [x] Cache count provides an initial measurement/admission hook; it is not an eviction mechanism. Native count smoke and both AIML asset tests passed locally with the PR-built compiler; full target CI pending.

## P1 conditional: RAG search (spec/31)

- [x] Exact top-K contract: correct ID/score order, deterministic ties, k bounds, malformed query lengths and non-finite values. Bound ranking scratch by k, not corpus size. Lock length access. Maintain the old four-argument ABI for callers that supply a valid query buffer. New compiler uses the checked entry point; old binaries do not carry a query length. Native runtime smoke and AIML regression passed locally with the PR-built compiler; full CI pending.
- [x] Run exact search with 1k/100k/1M vectors, varying dimensions and simultaneous clients; see initial measurements below.
- [ ] If required, implement a persistent HNSW/ANN index with update/delete/rebuild, deterministic configuration and exact-search oracle. Keep permissions/scoping in application; never present approximate results as uniqueness proof.

## P1 conditional: tensor runtime (spec/50 and 51)

- [x] Add an independent-worker regression for thread-local no-grad and backward state using non-shared tensor handles (`tests/test_tensor_parallel_inference.aiml`, local PR-built compiler test passed; full CI pending).
- [ ] Verify shared-weight ownership contract, BLAS thread count and CPU throughput. Model weights stay immutable during an inference request.
- [ ] Reproduce multi-head training with explicit gradient clearing and check finite outputs/gradients using existing gradient-check driver. GPU/ONNX/WASM work conditional on measured need.
- [ ] Align stale descriptions of thread-local graphs and implemented AI functions with code.

## P2: optional language and transport work

- [ ] Function Cascades (spec/57): pool types in signatures, type-transforming carriers and cross-nesting context, tested per real caller.
- [ ] Channels (spec/27): timeout/nonblocking receive and shutdown only if sentinel protocol is insufficient.
- [ ] AionDB composite/range indexes and joins (spec/45/31): benchmark before implementing.
- [ ] Reusable HTTP JSON-RPC/MCP adapter with session initialization, supported SSE responses, correlation IDs, limits and disconnect/error tests. Do not embed PixelLab-specific business rules in AIML.
- [ ] Asset-use tree-shake and dependency hooks (spec/74), service declarations (spec/66), and additional schema shapes only when needed.

## Validation for the first implementation slice

Run `bash tests/runtime_readiness_native/run.sh` for isolated C++17 ASan/UBSan tests of the real vector and asset registry source (the harnesses substitute only managed-string allocation and GL ownership, respectively). The vector test compares against an exact full-sort oracle and exercises concurrent reads/writes. Leak detection is disabled for process-lifetime registries. The active AIML tests exercise compiler/runtime integration and require the built compiler. The full compiler and target suites remain required before merging.

### AIML compiler verification (2026-12-17)

Used the CI-built Linux compiler package for PR #170 (merge revision 6918476, artifact 17126682234; ZIP and tarball SHA-256 verified). The initial AIML runs exposed spec/49 §23 short variable names. Renamed them and reran all five active tests successfully (exit 0): `test_db_transaction_unsupported`, `test_db_vec_topk`, `test_asset_registry_basic`, `test_asset_register`, `test_tensor_parallel_inference`. The future transaction fixture compiled to LLVM IR with `-o proposal.ll --emit-main` (exit 0); executing it still exits 1 because ACID is unsupported. The updated executable VecStore example in spec/31 returned `doc_42`, score 1. No standalone runtime/compiler change was needed for these syntax fixes. CI on the revised branch remains the full integration gate.

### Follow-up: VecStore memV3 and transaction journal

The full corpus exposed `free(): invalid pointer` in `test_db_vec_topk.aiml` after correct search results. The old code generated an alloca-backed GenericList and memV3 emitted a heap-handle release on that pointer. Reproduced nine failures in ten runs with MALLOC_PERTURB_=165. Changed VecStore search codegen to construct a proper heap list handle in memV3, preserving the legacy path. The equivalent corrected IR passed 24 runs against the packaged AIML runtime with varying MALLOC_PERTURB_ values (LLVM IR manually adjusted to model the source fix; not a rebuilt compiler). A fresh compiler/CI run remains required.

Added the standalone native POSIX transaction journal and tests in `tests/runtime_readiness_native/tx_journal_smoke.cpp`. Linux g++ C++17 strict warnings and ASan/UBSan passed, including injected partial write and fsync failure via linker wrappers. LeakSanitizer is disabled in this environment because its ptrace-based check fails. No public transaction behavior is enabled. Re-run `bash tests/runtime_readiness_native/run.sh`.

### Journal-managed transaction domain

Spec/31 §5.1.2 and the acceptance test were committed before the native domain implementation. The test initially failed to compile because the domain header did not exist. Implemented the scoped byte-KV domain and ran the acceptance test under -Wall -Wextra -Werror, ASan and UBSan. It passed multi-store commit, read-your-writes, rollback, read-only/no journal growth, stale-revision rejection, concurrent unique reservation, restart, partial-write/fsync faults and schema-invalid replay. No public AIML names or legacy WAL semantics changed. The full runtime/compiler CI remains required.

### AIML text gateway

Spec/31 §5.1.3 and the native and actual AIML acceptance tests were committed before implementation. The packaged prior AIML compiler parsed the test and reported unknown db.tx_* functions (expected red state; no other parser errors). Added a native C ABI, builtin declarations and JIT symbol registration. The C ABI test passed on Linux with ASan/UBSan and strict warnings. A rebuilt AIML compiler must execute `tests/test_db_tx_gateway.aiml` and the full corpus before marking the gateway validated. Legacy compatibility stubs retain their original return value (0), without transactional behavior. Browser/WASM is outside this initial POSIX gateway scope.

### Additional implemented slices

- Sparse transaction publication: prepare only changed map nodes before fsync. Native allocation-fault and 4096 unrelated-key regressions passed.
- Opt-in domain checkpoint: stable directory lock, inode lock, fsync before atomic rename and after rename, bounded frames, old session invalidation, recovery after injected fsync failure, empty and multi-frame snapshots. Native domain test passed with ASan/UBSan. Explicit `db.tx_checkpoint` only; no automatic migration or legacy WAL changes.
- VecStore: hash-based ID lookup, stable replacement/delete/replay, dimension mismatch rejection, shared reader locking. Native regression tests (including two concurrent readers) passed with ASan/UBSan.
- Managed assets: explicit `gl.asset_*` leases and eviction, byte accounting, access tracking, owner thread/context checks, headless test and 100 zone transitions. The legacy raw texture API and its material/prefab references remain non-evicting. GPU/WASM and actual AIML compiler integration must pass before release.

Initial shared-reader exact-search benchmark (local isolated native harness; not a production SLA):

| Rows | Dimensions | Clients | p50 ms | p95 ms | p99 ms | Peak RSS KiB | self-hit recall@1 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1000 | 64 | 1 | 0.051 | 0.191 | 0.441 | 1920 | 1 |
| 100000 | 64 | 1 | 10.544 | 17.858 | 20.23 | 43440 | 1 |
| 100000 | 256 | 4 | 55.226 | 111.738 | 124.297 | 141792 | 1 |
| 1000000 | 64 | 1 | 86.725 | 123.303 | 218.382 | 360740 | 1 |
| 1000000 | 64 | 4 | 90.53 | 288.456 | 331.602 | 360688 | 1 |

Self-hit recall is not a general ANN quality measure; exact full-sort oracle is covered independently. Benchmark was run on the scratch host with possible competing compilation. Exact search alone may not meet the latency target at 1M vectors, particularly for concurrent requests. Scope queries or measure a separate opt-in ANN implementation before promising production throughput.

### Production release gate

- [ ] All existing public APIs and file formats remain compatible; in particular legacy transaction stubs keep return 0. Run unchanged old corpus plus new acceptance tests, AOT and WASM gates on the exact candidate. Verify downstream production consumers against that candidate before tag. No automatic migration or global eviction.
- [ ] Verify freshly built compiler executes all newly added AIML fixtures. Native sanitizer tests are supplementary, not a substitute.
- [ ] Remaining legacy typed/index transaction integration, GPU owners, tensor throughput and reusable MCP remain open, not claimed complete.

## Current scope (owner clarification)

The required remaining work for this PR is the asset engine and opt-in asset cache, preserving existing APIs. Existing tensor functionality is accepted; no additional tensor validation or reusable MCP implementation is a release prerequisite. Earlier transaction and vector changes already on the branch remain subject to normal regression checks; legacy typed/index migration is not a requirement for this asset work. Unrelated optional items above are deferred, not merge blockers. Prefer additive asset functions, with explicit managed ownership rather than changing behavior of the legacy raw texture API.
