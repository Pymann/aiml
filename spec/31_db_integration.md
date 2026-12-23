# Chapter 31 — AionDB: The Built-In Database

> **Core idea:** A database in AIML is not an external tool connected via drivers.
> It is a reserved namespace (`db`) deeply integrated into the language —
> just like `sys`, `io`, or `time`. The compiler knows the types, the memory manager
> is the same as for regular variables, and schema versions are the same concept
> as class versions from Chapter 30 (Hot-Reload).

---

## 1. Why a Built-In Database?

External databases (SQLite, PostgreSQL, Redis, …) have a fundamental drawback:
they speak a different language than the program. You serialize data into text (SQL),
send it through an abstraction layer, and deserialize the result back.
Every step costs time and memory.

AionDB eliminates this boundary entirely:

- **Zero-Copy Reads**: A store read is a `ref<Entity>` borrow (spec/61 §5.4) — a real machine
  pointer into the database's memory region. Nothing is copied, nothing is deserialized; the
  store keeps ownership.
- **Type safety without mapping**: Because the compiler knows the AIML class `Entity`,
  you don't need to write an ORM. The class *is* the schema.
- **Schema evolution**: When a value type gets new fields at its end, records of a
  persistent `Kv` that were written before stay readable; the new fields get their
  default — no migration script (§7).
- **Versioning built in**: Each row can optionally carry a timestamp,
  which enables "time-travel" queries: "What did the database look like 500 frames ago?"

---

## 2. The `db` Namespace

`db` is a **reserved namespace** in AIML. You cannot define your own classes,
functions, or variables under this name. It behaves analogously to `sys`:

```aiml
# Wrong — compiler error:
- def:
    name: db.connect   # "db" is reserved

# Correct:
- decl: [store, Store<Entity>]
- set:  [store, { call: [db.open, "entities"] }]
```

All `db` operations are **known at compile time**: the compiler emits direct
calls into the AionDB runtime, without dynamic dispatch. This is faster than
any driver-based approach.

---

## 3. Core Concepts (explained in detail)

### 3.1 What is a `Store<T>`?

A `Store<T>` is a **typed table** that stores rows of type `T`.
`T` must be an AIML `class` or `model`. The store behaves like a
very fast, persistent version of `list<T>` — with the difference that data
is not scattered on the heap, but organized in **pages** (contiguous memory blocks).

```aiml
- class:
    name: Entity
    members:
      - [id,       i32]
      - [pos_x,    f32]
      - [pos_y,    f32]
      - [hp,       i32]
      - [ai_state, i32]

# Open (or create if not present) a store for Entity objects:
- decl: [entities, Store<Entity>]
- set:  [entities, { call: [db.open, "entities"] }]

# Insert:
- decl: [e, Entity]
- set: [e.id, 1]
- set: [e.pos_x, 100.0]
- set: [e.hp, 100]
- call: [entities.add, e]

# Read by ID (zero-copy — a ref<Entity> borrow into store memory):
- decl: [p, ref<Entity>]
- set:  [p, { call: [entities.get, 1] }]
- print: ["Entity hp: ${p.hp}"]
```

A `Store<T>` can be operated in two **layouts** (Chapter 3.3 explains why):

| Layout   | Description | Good for |
|----------|-------------|---------|
| `row`    | All fields of a row together in memory | Reading/writing individual objects |
| `column` | All values of a field together in memory | Bulk operations, SIMD, AI |

```aiml
- decl: [entities, Store<Entity>]
- set:  [entities, { call: [db.open, "entities", {layout: "column"}] }]
```

---

### 3.2 What is ECS — Entity Component System?

ECS is an **architectural pattern** used in games and increasingly in AI systems.
It solves a fundamental problem of object-oriented programming:
**inheritance explosion**.

#### The Problem Without ECS (classic OOP)

Imagine a game with players, enemies, projectiles, and particles:

```
Player    → Position, Velocity, Health, Sprite, InputHandler
Enemy     → Position, Velocity, Health, Sprite, AIController
Bullet    → Position, Velocity, Sprite, Damage
Particle  → Position, Velocity, Sprite, Lifetime
```

All four have `Position`, `Velocity`, and `Sprite`. In OOP you would build a base class
`MovableSprite`. But `Enemy` and `Player` have `Health`, `Bullet` has `Damage`…
An immediately complicated inheritance tree emerges, which is hard to extend.

Also: when the rendering code wants to draw all objects with `Sprite`, it jumps
through memory — `Player` objects here, `Enemy` objects there, `Bullet` objects
elsewhere. This is **cache-hostile** and therefore slow.

#### The ECS Solution

ECS separates **identity**, **data**, and **logic** completely:

- **Entity**: A unique ID. An entity *is* nothing — it *has* components.
- **Component**: Pure data struct, no methods. `Position`, `Velocity`, `Health` are components.
- **System**: A function that processes all entities with certain components.

#### `model` vs `class` for ECS Components

In AIML, ECS uses **`model` types** instead of `class`. The difference:

| | `class` | `model` |
|--|---------|---------|
| Methods | yes | **no** (pure data) |
| Inheritance | yes | no |
| ECS / `db.run_system` | no | **yes** |
| Column layout default | no | yes |

```aiml
# ECS components as model (pure data, no methods):
- model:
    name: Position
    members: [[x, f32], [y, f32]]

- model:
    name: Velocity
    members: [[dx, f32], [dy, f32]]

- model:
    name: Health
    members: [[hp, i32], [max_hp, i32]]

- model:
    name: Sprite
    members: [[texture_id, i32], [scale, f32]]
```

#### `primary_key` — natural entity identity

By default, the entity ID is the **slot index** in the store (an `i32`). This is the
fastest path (O(1) pointer arithmetic). If entities have a natural key
(UUID, username, IP address…), you can specify `primary_key` in the model:

```aiml
# No primary_key → entity ID = slot index (i32), fastest path
- model:
    name: Particle
    members: [[x, f32], [y, f32], [vx, f32], [vy, f32]]

# With primary_key → entity ID = uuid (string), internally HashMap<string, slot>
- model:
    name: Player
    primary_key: uuid
    members: [[uuid, string], [score, i32], [hp, i32]]
```

The type of `eid` in system functions is automatically derived from `primary_key`:
- No `primary_key` → `eid: i32` (slot index)
- `primary_key: uuid` (string) → `eid: string`

#### `db.run_system` — the ECS loop

The compiler reads the system function's signature and derives from it which
stores must be joined. The loop is compiled directly to LLVM IR —
no runtime dispatch, no string parsing:

```aiml
- decl: [positions,  Store<Position>]
- decl: [velocities, Store<Velocity>]
- decl: [health,     Store<Health>]
- set:  [positions,  { call: [db.open, "positions"] }]
- set:  [velocities, { call: [db.open, "velocities"] }]
- set:  [health,     { call: [db.open, "health"] }]

# Movement system: no eid needed — pure data transformation
- fn:
    name: move_system
    args: [[pos, ref<Position>], [vel, ref<Velocity>]]
    body:
      - set: [pos.x, { call: [pos.x + vel.dx] }]
      - set: [pos.y, { call: [pos.y + vel.dy] }]

# Damage system: eid needed — deletes entity from multiple stores
- fn:
    name: damage_system
    args: [[eid, i32], [h, ref<Health>]]
    body:
      - if:
          condition: { call: [h.hp <= 0] }
          body:
            - call: [health.delete, eid]
            - call: [positions.delete, eid]
            - call: [velocities.delete, eid]

# Compiler sees ref<Position> + ref<Velocity> → iterates over positions ∩ velocities
- call: [db.run_system, move_system, positions, velocities]

# Compiler sees only ref<Health> → iterates over health alone
- call: [db.run_system, damage_system, health]
```

`db.run_system` iterates over all entity IDs present in **all** passed stores
(intersection). For each match, the system function is called with the corresponding
component pointers — zero-copy, no allocation.

An `Entity` is now only an ID. The combination of its components describes what it is:

| Entity ID   | Position | Velocity | Health | Sprite | Damage |
|-------------|----------|----------|--------|--------|--------|
| 1 (Player)  | ✓        | ✓        | ✓      | ✓      |        |
| 2 (Enemy)   | ✓        | ✓        | ✓      | ✓      |        |
| 3 (Bullet)  | ✓        | ✓        |        | ✓      | ✓      |
| 4 (Particle)| ✓        | ✓        |        | ✓      |        |

#### Why is ECS fast?

The decisive trick is the **column store**: all `Position` components lie
sequentially in memory. The movement system reads them sequentially — no
cache misses, no pointer chasing. Additionally, the compiler can use **SIMD instructions**:
with AVX2, 8 `f32` values can be added simultaneously.

```
Memory without ECS (row layout, OOP):
[Player: pos_x, pos_y, hp, texture_id, dx, dy, ...]  ← 64 bytes
[Enemy:  pos_x, pos_y, hp, texture_id, dx, dy, ...]  ← 64 bytes, far away
→ Cache miss for every object

Memory with ECS (column layout):
[pos_x: 10.0, 25.0, 50.0, 99.0, ...]  ← all 4 entities, 16 bytes sequentially
[pos_y: 5.0,  12.0, 3.0,  80.0, ...]  ← 16 bytes sequentially
→ SIMD can process 4 pos_x values at once (128-bit register)
```

`model` types activate column layout automatically. For `class`-based stores
it must be specified explicitly via `{layout: "column"}`.

---

### 3.3 What is a `Kv<K,V>`?

A **key-value store** is the simplest database form: each value has a unique
key under which it is stored and retrieved. You know it from `map<K,V>` in AIML —
with the difference that `Kv<K,V>` is **persistent** (survives program restart) and
is optimized for very large data sets.

```aiml
# Store player configurations:
- decl: [config_db, "Kv<string:PlayerConfig>"]
- set:  [config_db, { call: [db.open_kv, "player_configs"] }]

- decl: [cfg, PlayerConfig]
- set: [cfg.sensitivity, 1.5]
- call: [config_db.set, "player_1", cfg]

- decl: [loaded, PlayerConfig]
- set:  [loaded, { call: [config_db.get, "player_1"] }]
```

Internally `Kv<K,V>` uses a **hash table** with open addressing —
O(1) for `get` and `set`.

---

### 3.4 What is `TimeSeries<T>` and Time-Travel?

A `TimeSeries<T>` is an **append-only log**: data is never overwritten,
but always appended with a timestamp. This enables **time-travel queries**:
"What was the state at time X?"

This is particularly valuable for:
- **Games**: Replay system, debugging ("Why did entity 5 die at frame 1337?")
- **AI training**: Past states can be used as training data
- **Audit logs**: Every change is traceable

```aiml
- class:
    name: GameState
    members:
      - [score, i32]
      - [player_hp, i32]
      - [boss_hp, i32]

- decl: [history, TimeSeries<GameState>]
- set:  [history, { call: [db.open_timeseries, "game_history"] }]

# Save every frame:
- decl: [state, GameState]
- set: [state.score, 1500]
- set: [state.player_hp, 75]
- call: [history.append, state, { call: [time.now] }]

# Time-travel: query state at tick 1000:
- decl: [past, GameState]
- set:  [past, { call: [history.at_time, 1000] }]
- print: ["Score at tick 1000: ${past.score}"]

# Query range (for ML training):
- decl: [replay, list<GameState>]
- set:  [replay, { call: [history.range, 0, 5000] }]
```

---

### 3.5 What is `VecStore` — Vector Search for AI?

A **VecStore** is a specialized database for **vectors** (arrays of `f32` numbers).
It answers the question: "Which stored vectors are most similar to this query vector?"

#### What is it used for?

Modern AI models (language models, image models, recommendation systems) convert objects
into high-dimensional numeric vectors, called **embeddings**. Similar objects have
similar vectors. An embedding vector for "cat" lies close to "dog" in vector space,
far away from "spaceship".

Concrete use cases:

- **RAG (Retrieval-Augmented Generation)**: Document embeddings are stored.
  When a user asks a question, the k most similar documents are found and
  provided as context to a language model.
- **Game AI**: Enemy behavior is stored as a vector. Similar situations from
  past games are found quickly.
- **Recommendation system**: Store item embeddings, suggest similar items.

```aiml
# Small executable example; use the actual encoder dimension in production.
- def:
    name: main
    return: i32
    body:
      - decl: [knowledge, VecStore, { call: [db.open_vec, "knowledge_base", 3] }]
      - decl: [embed, list<f32>]
      - call: [embed.push, 1.0]
      - call: [embed.push, 0.0]
      - call: [embed.push, 0.0]
      - call: [knowledge.set, "doc_42", embed]

      # The query must use the same encoder and dimension as the stored vectors.
      - decl: [results, list<ptr<VecResult>>, { call: [knowledge.search, embed, 5] }]
      - if:
          condition: { ">": [results.len, 0] }
          then:
            - decl: [best, ref<VecResult>, { at: [results, 0] }]
            - print: ["Most similar document: ${best.id}, Score: ${best.score}"]
      - return: 0
```

VecResult contains an ID and a cosine similarity score (f32, nominally -1 to 1).

The current runtime implements exact cosine top-K search over the flat in-memory
embedding array, with persistent WAL support. Every search examines up to N vectors
of dimension d, under a shared reader lock. Mutations and checkpoints hold the
exclusive lock; simultaneous search/length operations need not serialize with
one another. All queries observe a consistent vector/index state for their
duration. The bounded top-K selector uses O(k)
auxiliary score storage and O(N log k) worst-case ranking work in addition to
O(N × d) similarity work (k is clamped to N). Results are ordered by decreasing
score, then increasing ID in case of equal scores. A query with a mismatched
dimension, non-finite query components, or k <= 0 returns an empty list.
The checked entry point rejects a non-finite query norm as well. Non-finite computed scores are excluded; zero norms retain the existing zero-score
convention. The length read uses the store mutex too. The new compiler passes
the query length to the checked runtime entry point. The legacy four-argument
native symbol remains available and requires a buffer of the store dimension,
because legacy callers do not supply a length.

Vector updates and deletes must not scan the full ID array. Keep an ID-to-slot
hash index under the same store lock; new IDs append, existing IDs overwrite
their slot, and deletion moves the last vector into the vacated slot and repairs
its index. Ordering of internal slots has no public meaning; top-K ties remain
ordered by ID. WAL replay uses identical set/delete operations and the same
legacy format. Reopening an already open handle with incompatible dimensions
must return null, rather than silently reinterpret it. (The existing WAL has
no dimension header; across process restarts the caller must supply the original
dimension until a versioned format migration is available.)

Benchmark exact search separately from ingestion. Report corpus size,
dimension, k, clients, p50/p95/p99 wall latency, throughput and peak RSS with
fixed seeds. Exercise 1k/100k/1M vectors where hardware permits and retain
the exact-sort oracle for correctness. Do not select HNSW solely from corpus
size; measure against the actual MMO query rate and latency budget.

HNSW is a possible future ANN index, not part of this implementation. Add it only
after recall, latency, memory, update/delete and reopen benchmarks demonstrate a
benefit over exact search. See the [MMO runtime backlog](../doc/backlog/mmorpg_runtime_readiness.md).

### 3.6 Operations — the collection vocabulary (spec/71)

The stores speak the vocabulary of spec/71: one name per operation, and the queries are
properties.

| | `Store<T>` | `Kv<K:V>` | `VecStore` | `TimeSeries<T>` |
|---|---|---|---|---|
| write | `add(r)` → the new row id (`i32`) | `set(k, v)` | `set(k, vec)` — one vector per id, an existing id is overwritten | `append(v, t)` |
| read | `get(id)` → `ref<T>`, `null` if missing | `get(k)` / `get(k, d)` (§6.2 *Missing key*) | `search(q, k)` → `list<VecResult>` | `at_time(t)`, `range(a, b)` |
| update | `update(id, r)` | `set(k, v)` | `set(k, vec)` | — |
| key present | — | `has(k)` → `i32` 0/1 | — | — |
| remove | `delete(id)` → `i32` 1 if the row was there, else 0 | `delete(k)` → `i32` 0/1 | `delete(k)` → `i32` 0/1 | — |
| all keys | — | `keys()` → `list<string>`, sorted | — | — |
| remove all | — | `clear()` | — | — |
| `.len` / `.empty` | ✓ | ✓ | ✓ | ✓ |
| `.capacity` | — | ✓ settable, `0` = unbounded; a **new** key past it raises `CapacityExceededException`; held by the open store in this process, not persisted (spec/71 F71-5) | — | — |

`Store.insert`, `VecStore.insert`, `TimeSeries.at` and the call forms `len()` are retired
(spec/71 §8) and name their replacement.

---

## 4. Queries

AionDB avoids runtime parsing entirely. There are two query modes:

- **`db.query`** — for single stores with optional filter and sorting
- **`db.run_system`** — for ECS queries across multiple stores (see §3.2)

### 4.1 `db.query` — Single-Store Queries

> **`Store<T>` only.** `db.query` works on a store (`db.open`), not
> on a `Kv<K:V>` (`db.open_kv`) — the two have different
> internals. A `Kv` as the first argument has been a **compile error**
> since 2026-11-12. Before that the call compiled cleanly and read nonsense at
> runtime: once a SIGSEGV (`aiml_db_store_is_active`, address
> `0x3f800000` — the bit pattern of `1.0f`, used as a pointer), once silently
> an empty list. A `Kv` is iterated with `.iter` or read with `.get`.
> Safety net: `tests/test_db_query_on_kv_error.aiml`.

The `{where: ...}` argument takes a **function**, not a string.
The function is compiled to a function pointer and called per element —
no parser, direct IR:

```aiml
# Predicate function — compiled to LLVM IR by the compiler:
- def:
    name: is_alive
    args: [[e, ref<Entity>]]
    return: i32
    body:
      - return: { ">": [e.hp, 0] }

- def:
    name: is_active_enemy
    args: [[e, ref<Entity>]]
    return: i32
    body:
      - decl: [alive, i32]
      - set: [alive, { ">": [e.hp, 0] }]
      - decl: [enemy, i32]
      - set: [enemy, { eq: [e.ai_state, 2] }]
      - return: { and: [alive, enemy] }

# All living entities, sorted by pos_x, at most 100:
- decl: [alive, list<ref<Entity>>]
- set:  [alive, { call: [db.query, entities,
    {where: is_alive},
    {order_by: "pos_x"},
    {limit: 100}
  ]}]
```

The result is a **weak list** `list<ref<T>>` (spec/61 §5.4/§5.5): every element is a borrow into
the store, the store keeps ownership. The list itself is an owned container handle — releasing it
(scope end, rebind) frees only the list, never a record. An element dangles when its record is
deleted from the store. Binding the result to `list<ptr<T>>` is a **compile error** (a `ptr<T>`
element is a unique owner and would free the store's record); for independent owned copies use
`store.get_copy` per element. The `where` function receives each record as `ref<T>`.

### 4.2 Available Operators

| Operator   | Description | Example |
|------------|-------------|---------|
| `where`    | Filter function `(ref<T>) → i32` | `{where: is_alive}` |
| `order_by` | Field name (compile-time validated) | `{order_by: "pos_x", dir: "asc"}` |
| `limit`    | Maximum results | `{limit: 100}` |
| `offset`   | Skip results | `{offset: 50}` |
| `at`       | Time-travel snapshot (with TimeSeries) | `{at: 1000}` |

**Note:** `order_by` and `select` use field names as strings — however these are
validated **at compile time** against the schema of `T`. An unknown field
is a compiler error, not a runtime error.

### 4.3 ECS Query: `db.run_system`

For queries across multiple stores (ECS archetype intersection), use
`db.run_system`. See §3.2 for the full explanation with examples.

```aiml
# Compiler sees ref<Position> + ref<Velocity> → iterates over intersection
- call: [db.run_system, move_system, positions, velocities]
```

---

## 5. Transactions

**Status: planned.** The current compiler accepts the zero-argument transaction
names but does not implement transactional behavior. For backward compatibility, these legacy stubs continue returning 0 without
providing any transactional behavior. Do not interpret that return value as an
atomicity guarantee. For actual transactions, use the explicit `db.tx_*` API. The examples
below describe the target API and are not an available atomicity guarantee.

AionDB's target design offers two transaction modes:

### 5.1 Standard Transaction (ACID)

```aiml
- call: [db.begin]

- call: [entities.add, new_entity]
- call: [inventory.delete, old_item_id]

# Commit all changes atomically:
- call: [db.commit]

# Or roll everything back:
# - call: [db.rollback]
```

Target semantics: until `db.commit` succeeds, changes are visible only to the
transaction's session. Other threads see the previously committed state. Success
means one recoverable commit decision includes all affected keys, stores and index
updates; commit must not acknowledge before that decision is durable. Rollback
must restore both values and secondary indexes. A failed operation must not leave
part of a transaction published. Nested transactions, cross-process access and
unsupported store types must be explicitly rejected until implemented.

#### 5.1.1 Internal commit decision journal (first implementation slice)

The POSIX native journal in `src/sys/db_tx_journal.{h,cpp}` is the first
standalone building block. It is not connected to the public transaction calls.
The root must be an existing AionDB directory and the journal must not be renamed
or removed while open. Its exclusive advisory file lock coordinates journal
writers, not yet other writers using legacy store WALs.

Version 1 uses little-endian frames. Each record contains an eight-byte
`AIMLTXWL` magic, a u32 version, u32 payload length, u64 contiguous decision
ID starting at one, u32 mutation count and u32 header CRC32. The bounded payload
(up to 16 MiB and 65,536 operations) contains SET / ERASE operations, each with a
u8 opcode, u32 store/key/value lengths and corresponding bytes. A trailing CRC32
over header and payload is the complete-frame commit marker. Store names must be
canonical, schema-checked identities determined by the future integration layer,
and values must already be serialized. No raw runtime references are persisted.

A commit is acknowledged by the journal only after the frame is fully written
and fsynced; the parent directory is synced during open. Invalid requests are
rejected before writing. Write/fsync errors are indeterminate, disable the writer
and require recovery — even a complete unacknowledged frame may be present after
restart. Recovery syncs before visiting verified decisions in order, rejects a
complete frame with a bad checksum or sequence, and truncates only an incomplete
final frame. The old WAL formats are unchanged.

The future transaction coordinator must stage changes and prevent both legacy
and transactional writers from bypassing isolation. It must apply decisions
idempotently across stores and secondary indexes, maintain a durable applied
watermark before journal compaction, handle indeterminate outcomes without
duplicate rewards, and prevent read access to partially recovered state. No
successful public transaction is promised until these integration requirements,
schema checks, cross-process exclusion, and crash tests are satisfied. Existing
`db.begin/commit/rollback` remain no-op compatibility stubs returning 0. No new AIML syntax is added.

#### 5.1.2 Opt-in journal-managed KV domain (native first slice)

A transaction domain is an existing, dedicated directory with one Journal
owner. Its journal is authoritative; committed state is reconstructed from
decisions instead of modifying legacy per-store WALs. This avoids replaying
old decisions over newer non-transactional writes. No existing `.kvwal` is
migrated or silently enrolled. Integration of legacy WALs, typed models,
secondary indexes and the public AIML transaction names is a separate step.
The native domain exposes only copy-in/copy-out byte values and is never
passed as a legacy `Kv` handle. Schema-checked typed values can be layered
over this gateway later. No borrowed pointers into committed or staged maps.

- Store ID and key are nonempty strings without NUL. Values are byte vectors,
  including an empty value, distinguished from a missing key. Store IDs are
  opaque identifiers, never file paths. SET and ERASE are the only mutations.
- A session starts with the current committed revision. It reads its own
  staged mutations (including deletes); all other readers see committed state.
  A second session may stage concurrently. Before reading committed state or
  committing, a session verifies its revision is still current; a changed
  revision marks the session conflicted. A conflicting session must abort
  and start again. Coarse domain-wide conflict detection is intentionally
  conservative and gives serializable successful transactions without
  copying the whole domain at begin.
- Pending writes coalesce by (store, key); the last operation wins. A
  validated commit atomically publishes all mutations across store IDs,
  in increasing journal decision ID order. Read-only transactions validate
  the revision but do not append a decision. Rollback forgets staged
  mutations; no journal write. Sessions are single-owner (no concurrent use
  of the same session); separate sessions/readers may run concurrently.
- The coordinator prepares an allocation-complete candidate state before
  appending to the journal. Under its mutex, append must succeed durably
  before the committed state is swapped and revision advanced. Failure
  before any write is rejected; indeterminate I/O poisons the domain and
  blocks reads and writes until reopening and replaying, never reports a
  successful rollback. No partial state is published. The publication preparation must scale with the transaction's staged keys, not
  with the full set of committed values. Preallocate replacement map nodes, and
  prepare a deterministic mutation list before flushing the decision. Publish
  by erasing old nodes and transferring prepared nodes into the same-allocator
  committed map under the domain lock. No heap allocation is permitted after
  a successful journal fsync. A regression with thousands of unrelated keys
  must prove that a one-key commit avoids a full-store clone, including when
  large allocations are refused. Crash after fsync but before publication is
  recovered from the journal.
- The domain checks operation count and payload limits before committing;
  oversized/invalid staging is rejected without modifying staged state.
  Recover the journal using sequential IDs and domain schema validation;
  never serve a prefix of a corrupt journal. Retain the journal until a
  durable snapshot/watermark scheme is available. Single-process exclusive
  journal ownership is mandatory.

Acceptance: independent readers cannot see uncommitted changes; one commit
across inventory and rewards survives reopening; rollback and stale
conflicts do not alter durable data; same-key SET/ERASE/SET is deterministic;
empty and missing values differ; read-only transactions do not grow the log;
invalid or oversized writes are rejected; simulated partial write and
fsync error poison the domain, and replay determines their outcomes. Test
real concurrent reservation attempts (at most one succeeds with an
unchanged revision) and restart after process exit. The public AIML
`db.begin/commit/rollback` remain non-transactional compatibility stubs until a separately versioned API is connected
to compiler/runtime store calls with complete guards and the AIML tests
exercise it. The domain is a scoped, native reference implementation rather
than full ACID for legacy AionDB.

#### 5.1.2a Atomic checkpoint of the opt-in domain

The journal-managed domain may checkpoint its entire committed KV state.
A stable separate lock file `.aiondb_transactions.lock` is held for the life
of the Journal, in addition to the current WAL inode lock; this prevents a
new writer from racing an atomic WAL replacement. The checkpoint writes a
new file in the same directory using an exclusive temporary name, starts
it with a versioned, checksummed base-ID record (`AIMLTXCP` magic, version,
u64 first decision ID, CRC32), and streams a sequence of ordinary journal
frames representing the complete current state. Each frame obeys the
existing 16 MiB/operation-count limits. IDs start at the prior next ID
and remain contiguous; checkpoint advances the revision and invalidates
old write sessions. Only SET operations are needed in the snapshot. An
empty snapshot still records the prior next ID.

After all frames are written, fsync the temporary file, lock its inode,
atomically rename it over the original WAL, and fsync the directory.
Before rename failure leaves the old journal intact; after rename uncertainty
must poison the writer and require reopening. Never truncate the active
journal in place. Both old and new WAL represent the same committed data,
even in the rename/fsync crash window. Recovery validates the base record,
reconstructs from empty state, then applies subsequent ordinary appended
frames. Legacy uncheckpointed v1 files without base record remain readable.
A complete corrupt base record is fatal; a torn base is fatal because a
checkpoint file is published only after it has been synced. Temporary
files left by interrupted checkpoints are not authoritative and are cleaned
by the next exclusive owner. Reopen after a checkpoint must preserve
all current data, deletes and monotonic next IDs. A checkpoint does not
make any claim about unchanged legacy WAL formats or secondary indexes.

The native tests must cover repeated checkpoints, an empty checkpoint,
multi-frame state, stale sessions, failure before rename (original remains),
failure after rename (indeterminate outcome; reopen), and exclusive writer
ownership. Expose a checkpoint operation through the explicit domain token
only, not legacy `db.checkpoint`.

#### 5.1.3 AIML opt-in text KV gateway (first public API)

Within the dedicated journal-managed domain (§5.1.2), expose the following
ordinary namespace calls, without changing the existing language grammar.
Domain and session IDs are positive opaque i64 tokens, 0 indicates open/begin
failure; they are not native pointers and are never reused in a process.
Open expects an existing dedicated directory (create it with io.mkdir_all).
Close invalidates every session of that domain; uncommitted changes disappear.
A session token is consumed by commit/rollback, including conflict or an
indeterminate result. No successful retry of the same token is possible.

| Call | Return |
| --- | --- |
| `db.tx_open(directory)` | i64 domain token or 0 |
| `db.tx_close(domain)` | i32 status |
| `db.tx_begin(domain)` | i64 session token or 0 |
| `db.tx_set(session, store, key, text)` | i32 status |
| `db.tx_delete(session, store, key)` | i32 status |
| `db.tx_has(session, store, key)` | 1 present, 0 missing, negative status |
| `db.tx_get(session, store, key)` | owned string, empty on missing/error |
| `db.tx_commit(session)` | i32 status |
| `db.tx_rollback(session)` | i32 status |

Status codes: 0 success, -1 closed/invalid token, -2 conflict, -3 unavailable,
-4 indeterminate commit (close and reopen, determine outcome before issuing a
new operation), -5 invalid input, -6 stage limit. `tx_get` alone is ambiguous:
it returns the empty string for a present empty value, a missing key, and every
error alike, so a caller must not branch on its result. `tx_has` is the read
oracle and returns a distinct code for each outcome — 1 present, 0 missing, and
a negative status for an error (-1 closed, -2 conflict, -3 unavailable, -5 a
non-text/invalid value) — so the full outcome is always recoverable from it
even when `tx_get` cannot express it. Within one session `tx_has` and a
following `tx_get` observe the same snapshot (a conflict poisons both), so the
pair is consistent. A native regression pins this matrix. tx_get copies the
current session value; never returns borrowed store memory. The initial text gateway accepts
NUL-free text only; serialize model values to text or encode binary separately
until a typed byte gateway exists. It forbids legacy store handles. Opaque
tokens and session locks are managed at the native boundary. Explicit close
and rollback are required for normal application lifecycle. No global
legacy `db.begin` semantics change and no preexisting `.kvwal` is enrolled.

The registry mutex is held only to resolve a token to a shared handle and to
insert or remove one; it is released before any domain or session operation,
so the fsync-blocking commit and checkpoint of one domain do not serialize
operations on another domain or on other sessions. A gateway call takes a
counted reference to its handle while the registry mutex is held, so a handle
stays alive for the duration of a call that is already running even if another
thread closes it meanwhile; the closed token is still invalidated at once and
never reused, and a later call on it fails with closed/invalid. A commit or
rollback removes its session from the registry before running, so the consumed
token cannot be used by a second concurrent call. Operations on one domain are
serialized by that domain's own lock (§5.1.2), not by the registry. A native
regression must show that a commit blocked in fsync on one domain does not
block a read on another domain, and that closing a domain concurrently with an
in-flight commit is memory-safe and never reuses or double-frees a handle.

Example (AIML test required before enabling this API):

```aiml
- decl: [domain_id, i64, { call: [db.tx_open, "transaction_data"] }]
- decl: [session_id, i64, { call: [db.tx_begin, domain_id] }]
- decl: [write_status, i32, { call: [db.tx_set, session_id, "inventory", "ore", "3"] }]
- decl: [commit_status, i32, { call: [db.tx_commit, session_id] }]
- decl: [close_status, i32, { call: [db.tx_close, domain_id] }]
```

Actual callers must check every returned status/token. The namespace hooks
must register the real C ABI for JIT and AOT. The POSIX gateway is server-side;
browser/WASM does not provide it. Compiler integration tests must include
both ordinary execution and reopen, stale session rejection, text ownership,
and invalid token behavior. The C++ native tests remain the durability and
I/O fault-injection gate. The legacy transaction acceptance fixture remains
disabled until legacy stores can safely participate.

### 5.2 Frame Transaction (for Games)

In game mode, `db.begin_frame` groups all changes of a frame under a
single timestamp in the proposed design. A shared timestamp by itself does not
establish ACID durability or isolation. This is more efficient than many individual commits:

```aiml
- call: [db.begin_frame, { call: [time.now] }]   # Starts frame N

# All game-loop operations of this frame:
- call: [entities.add, spawned_enemy]
- call: [entities.update, 5, {hp: 80}]
- call: [history.append, current_state, { call: [time.now] }]

- call: [db.end_frame]   # All changes get the same timestamp
```

---

## 6. Persistence — WAL and Memory-Mapped Files

AionDB writes data in two layers:

### 6.1 WAL (Write-Ahead Log)

Before a change is applied to the actual page, AionDB writes it to a
**sequential log** (WAL). This is fast (sequential writes are very efficient
on SSDs) and crash-safe: if the program crashes, AionDB can read through the WAL
on next start and restore the state.

### 6.2 Pages (mmap)

Both `Store<T>` and `Kv<K,V>` are **mmap-backed**:

- **`Store<T>`** stores rows in **pages** (default 4 KB) on disk, mapped
  into process memory via mmap. A `ref<Entity>` read points directly into
  the mapped page.
- **`Kv<K,V>`** maps the WAL file itself (sparse-extended to an initial
  reserve of 16 MB; `mremap`'d to grow). All values live exclusively in
  the WAL, the in-process index holds only `(offset, length)` per key.
  With `index_dump: true` this index lives on disk instead of in the process —
  see §6.2.1.
  `kv.get` returns a pointer into the mmap'd region for blob/string/fixed
  modes — true zero-copy.

**Missing key.**  `kv.get` on a key that does not exist never throws.  It returns the default
of `kv.get(key, d)` if one is given (scalar and `string` values), else the zero value of the
value type: `0` for `i32`/`i64`, `0.0` for `f32`/`f64`, the null string for `string`, a null
pointer for a model (spec/71 §3).  Until 2026-11-01 the number path loaded from the null pointer
unchecked and crashed (SIGSEGV); until spec/71 a missing `string` was `""`.  Whoever needs to
distinguish "missing" from "set to 0" asks `kv.has(key)` first.

The operating system manages which pages are RAM-resident and which are
on disk. AionDB does not implement paging itself.

> **Apparent vs. real file size:** `kv.kvwal` files appear as 16 MB
> (or larger after `mremap`-grow) in `ls -la`. The actual disk usage
> (`du -h`) reflects only the touched pages. Backup tools must be
> sparse-aware (see §6.8).

### 6.2.1 Index-Dump — `index_dump: true`

The index from §6.2 lives **only in the process** and is rebuilt from the WAL
on every `open`.  For small stores that is the faster choice.  As size grows
the calculation tips, and in both directions at once.  Measured on the
knowledge graph of `cai` (2026-11-06, 3.02 million Wikipedia articles):

| | |
|---|---|
| Keys across all stores | 18,166,149 |
| Key bytes | 713 MB |
| WAL visible | 5.53 GB |
| Index **in RAM** | **19.5 GB** (434 bytes per key) |
| Build time per process start | **~5 min** |

The 434 bytes per key are `unordered_map` overhead — bucket array,
node pointers, `std::string` header, allocator rounding — for a payload of
key plus `(offset, length)`.  On top of that: a query on this store
took 63 s on one shard, of which **63 s were setup and practically 0 s the query**
(`graph stats`, `ask` and a name lookup were equally fast to within 2 %).

**`index_dump: true`** stores the index next to the WAL and uses it from there,
**without loading it into a hash map**:

```aiml
- decl: [kv, Kv<string:string>, { call: [db.open_kv, "namen", {persist: true, index_dump: true}] }]
# → namen.kvwal  +  namen.kvidx
```

The default is `false`; existing stores behave unchanged.
`index_dump` without `persist: true` is an error: without a WAL there are no offsets
a dump could point to.

#### File `<name>.kvidx`

A 64-byte header, then an entry array **sorted** by key bytes, then
the key block:

| Field | Width | Meaning |
|---|---|---|
| `magic` | 8 | `"AIMLKVIX"` |
| `version` | 4 | format version |
| `wal_version` | 4 | `version` of the associated WAL |
| `val_size` | 8 | `val_size` of the associated WAL |
| `wal_used` | 8 | **high-water mark**: state of the WAL when the dump was written |
| `wal_dev` | 8 | `st_dev` of the WAL when the dump was written |
| `wal_ino` | 8 | `st_ino` of the WAL when the dump was written |
| `wal_fp` | 8 | **fingerprint** of the described WAL range (see below) |
| `count` | 8 | number of entries |
| per entry: `val_off` | 8 | offset of the value **in the WAL** |
| per entry: `key_off` | 4 | offset in the key block |
| per entry: `val_len` | 4 | value length |
| per entry: `key_len` | 4 | key length |
| per entry: padding | 4 | alignment to 24 bytes |

Deliberately 24 bytes and **no** `pack(1)`: a packed entry would need
unaligned 64-bit accesses in the middle of the mmap.  The four bytes of padding are
cheaper than this class of bugs.

For the measurement above: 18.17 million × 24 bytes + 713 MB of keys = **1.11 GB**
against 19.5 GB in RAM, and the file is **file-backed**, so it can be reclaimed by the kernel
— unlike today's anonymous 19.5 GB.

#### Opening

1. mmap the `.kvidx`.  If it is unusable, it is **ignored** and §6.2 applies
   unchanged (full replay).  The dump is never authoritative over the WAL.
   Unusable means:
   - `magic` is wrong, or `version`/`wal_version`/`val_size` do not match the WAL;
   - `wal_dev`/`wal_ino` differ from the `fstat` of the WAL — the **WAL file was
     replaced**, so all offsets in the dump are worthless;
   - `wal_used` lies **beyond** the end of the WAL data;
   - `wal_fp` does not match the fingerprint of the described range (see below).

   The inode check is the load-bearing part, and it is not a lucky find:
   `kv.checkpoint` writes the WAL as a temp file and moves it over with `rename`
   (§6.3).  So the inode changes **exactly when** the offsets
   shift.  One `fstat` is enough; a checksum over the data would be as expensive
   as the replay we want to avoid.

   The remaining case is a **reused inode** after a checkpoint by
   a foreign binary.  The high-water mark covers that: a compaction removes
   stale records, the end of the data then lies **before** the high-water mark, and the
   dump is thrown out.  If the compaction removes nothing, the records stay in the
   same order at the same place — then the dump is still correct.

#### Fingerprint `wal_fp`

Inode and high-water mark alone are not enough.  `cp source target` **keeps the
target's inode**: whoever puts back a single `.kvwal` from a backup
would have a foreign WAL under a valid-looking dump, and with a
larger file the high-water mark does not help either.  The dump therefore binds itself
to the **content of the range it describes**:

- The range is `[sizeof(AimlKvWalHeader), wal_used)` — exactly what the
  entries point to.  **Appending does not change it**, because that happens beyond
  the high-water mark; the overflow path therefore stays usable.
- Up to 64 KiB of range length it is hashed in full.  Above that, 16 samples of
  4 KiB each at the offsets `start + floor(i * (len - 4096) / 15)` for `i = 0..15`.
- The hash is FNV-1a 64, seeded with `wal_used`.

This costs at most 64 KiB of reading, is reproducible and detects
replacement, copying back and partial damage.  It is not a proof —
a hash remains a hash; the promise is: **a wrong dump never leads to
wrong data, it is discarded**, and the three checks together
make getting through unlikely enough to save the replay.
2. Replay **only the WAL remainder from `wal_used`** into a small
   overflow index in RAM.  It carries what has been written since the dump,
   including tombstones for `kv.delete`.
3. No build-up over the dump part: `kv.get` searches **binary in the mmap**, O(log n).

**Lookup order:** first the overflow index (newer), then the dump.  A
tombstone in the overflow hides a dump entry — otherwise a
deleted key would reappear after a restart.

#### Writing

The dump is produced **exclusively by `kv.checkpoint`** (§6.3), and only with
`index_dump: true`.  That is the right place: the checkpoint rewrites the WAL,
**all offsets change**, a dump from before would be wrong.  Hence also:
`kv.checkpoint` and `kv.clear` rewrite or delete the dump —
they must never leave it in place.

Deliberately **not** when the store is released, for two reasons.  First,
the overflow path would then never be in use and therefore not testable: every
process exit would fold it in.  Second, a silent gigabyte of write load on
exit is a surprise nobody ordered.  Consequence, explicitly:
**a store that never checkpoints never gets a dump** and behaves
like §6.2.  Whoever wants the gain calls `kv.checkpoint`.

#### After the checkpoint the store gives up its RAM index

The checkpoint has to handle every key: it rewrites the WAL,
so every entry gets a new offset, and the new dump consists of exactly these offsets.
What it must NOT do is leave the complete key set lying around
afterwards.  It therefore collects the pairs `(key, location)` in a
**list**, writes the dump from it, loads it (§"Opening") and afterwards stands
there like a freshly opened store: dump mapped, overflow empty.

Two reasons, both calculated:

- A list costs roughly **60 bytes per key**, the overflow's `unordered_map`
  **434** (the calculation is at the start of §6.2.1).  The checkpoint
  is therefore not only cheaper afterwards but also while it runs.
- Without giving it up, **periodic checkpointing is no means** of bounding a long
  write run in memory — on the contrary, it raises it permanently, because
  the overflow then carries everything.  But exactly this means is needed by every
  rebuild of a large memory from logs.

**The fallback is mandatory.** If writing the dump or checking it on load
fails, the store must fill the overflow from the list
before it releases the lock.  A store with an empty overflow and no valid
dump would have lost its entire content without a single line missing — the
most expensive error this section allows.  Without `index_dump: true` there is
no list: there the overflow remains the index, as in §6.2.

#### Interplay

| | |
|---|---|
| `db.kv_evict` (§6.6) | now also affects the index, because it is file-backed.  Previously it said explicitly "keep index" there, and the index was precisely the bigger item. |
| `db.reload_kv` (§6.5) | rereads the dump and replays the remainder from the high-water mark, instead of the whole WAL. |
| `decoded_cache` (§6.7.3) | unaffected; the limit of 1024 still applies. |
| Pointer contracts (§6.7) | unchanged: values still come from the WAL mmap. |

#### Compatibility — no migration

The **WAL format stays unchanged**.  `index_dump` creates an additional
file and does not touch the WAL's header or record layout.  So there is
nothing to migrate, in either direction:

| Case | Behaviour |
|---|---|
| old WAL, new binary with `index_dump: true` | no `.kvidx` present → full replay (§6.2); the dump is created at the next checkpoint |
| new WAL **with** `.kvidx`, old binary | `.kvidx` is unknown to the old binary and is not touched → full replay, correct |
| old binary **appends** to the WAL | inode stays, data grows → the new binary replays the remainder from the high-water mark |
| old binary does a `checkpoint` | inode changes → dump is discarded → full replay |
| memory copied, moved, restored from a backup | inode changes → dump is discarded → full replay |

An orphaned or foreign `.kvidx` can therefore never lead to wrong data,
at most to a slow start.  It may be deleted at any time;
it is rewritten at the next checkpoint.

#### Whoever iterates over a persistent Kv

**Every** enumeration of all entries must merge overflow AND dump and
skip the dump keys hidden by the overflow.  With a dump, `kv->index` alone is
**not** the content of the store, only what has been written since the last
checkpoint -- for a freshly opened store therefore nothing,
and after a `kv.checkpoint` also nothing (§"After the checkpoint").

This is not a theoretical warning.  Filling the secondary indexes
(`db_indexed`, spec/45) went through `kv->index` and thereby built an **empty**
index: `findings_by` found nothing, while `kv.len` and `kv.get` stayed correct.
Measured on the cai knowledge graph: **0 instead of 682593** exported facts, without
an error message.  It was found not by the unit tests but by
comparing a full export with and without the dump.

Regression probe: `tests/test_kv_index_dump_5_indexed_write.aiml` +
`_6_read.aiml` (phase 6 fails if the filling reads the overflow again).

#### Measured (2026-11-06/07)

In isolation, on a plain `Kv<string:string>` with 2 million keys (without
`db_indexed`, so that nothing else obscures the numbers):

| Open the store + read three values | Time | RSS |
|---|---|---|
| Replay via the mmap pointer | 1.60 s | 395 MB |
| **with index dump** | **0.12 s** | **128 MB** |

That is 13× faster and 3× less memory; the dump there cost 79 MB next to
128 MB of WAL.  Roughly **0.8 s and ~135 bytes per million keys** are saved.

On the replay itself, before and after (cai subgraph s06, 5.83 million keys):
`read()` per field 63.62 s → mmap pointer 39.32 s.

**Fidelity** was checked on real data: after checkpoint and dump, the
key sets and values of all 5.83 million entries of s06 are byte-identical to the
original (six stores, 0 deviations).

#### Where the gain disappears

On the cai knowledge graph (18.17 million keys) the open time only dropped from
275.9 s to 261.7 s.  That fits the isolated measurement exactly — 0.8 s per million
keys are just 14 s at 18.17 million -- and shows that something ELSE
dominates there: filling the `db_indexed` secondary indexes (spec/45) decodes
every row on every open and rebuilds the secondary indexes in RAM.  Measured on the
opened s06: 1867 MB anonymous (secondary indexes) against 720 MB file mapping
(the dump).  The index dump takes the primary index off the open; whoever does not
make the secondary indexes durable as well notices little of it.

From this follows the second part: `index_dump: true` ALSO makes the
`db_indexed` secondary indexes durable, one file `<name>__<field>.kvsidx` per field.
Format, stamps and limits are in spec/45 "Persistence" — there is no separate
keyword for this, because a secondary index is an index of this
store.

**Re-measured on 2026-11-07**, after the secondary index dump existed — the same
kind of memory (`out/n0511_alles`, 3.7 GB WAL, 5.8 million facts), one whole
`cai2 graph stats` start per row:

| State | Time | RSS |
|---|---|---|
| no dump | 251 s | 19.3 GB |
| only `.kvidx` | 230 s | 18.1 GB |
| `.kvidx` + `.kvsidx` | **3.7 s** | **4.2 GB** |

So the prediction of this section holds, and more clearly than
expected: the primary index dump alone removes **8 %**, the secondary indexes the
rest.  The order of the work was therefore the wrong way round — whoever only implements §6.2.1
has gained practically nothing on such a store.  Numbers,
file sizes and the cross-checks are in spec/45 "Measured on cai".

A warning from our own experience: the first measurement here gave 0.06 s and 212 MB.
That was the state WITH the secondary index bug from above -- the filling did
nothing, and the bug produced its own best figure.  Whoever sees a
surprisingly good number first checks whether everything is still being done.

Second, and independently of the dump: the dump iterates **sorted** instead of in
hash order.  Whoever -- knowingly or not -- relied on the order of an
enumeration sees different results.  In cai the choice of dimension for relations
without a schema entry depended on it ("the first one seen
wins"): 729 of 9240 relations decided differently.  It was not the dump that was
wrong, but the assumption that an `unordered_map` has an order.

#### What the dump does NOT solve

Building the overflow index is still O(WAL remainder).  Whoever writes a lot and
checkpoints rarely pays again on open.  The dump shifts the cost
to the checkpoint, it does not abolish it.

### 6.3 Checkpoint

`db.checkpoint` compacts each persistent KV's WAL by removing
overwrite/delete tombstones, leaving only the live records. The
operation is **crash-safe via temp-file + atomic rename**:

1. Write all live records to `${name}.kvwal.compact` (new file)
2. `fsync` the temp
3. `munmap` the old file, `close` the old fd
4. `rename(temp, real)` — POSIX atomic on the same filesystem
5. mmap the new file

If the process crashes between steps 1 and 4, the old file is intact;
on next open, the orphan `.compact` is automatically cleaned up at the
start of the next checkpoint.

```aiml
- call: [db.checkpoint]        # Manual: compact all persistent KVs/Stores/TS
- call: [db.auto_checkpoint, 1000]  # Automatic every 1000 writes
```

> **Pointer invalidation:** `kv.get` pointers from before `db.checkpoint`
> are **invalid** afterwards (the underlying mmap is replaced). Re-fetch
> them via `kv.get` after the checkpoint.

#### 6.3.1 Compaction on grow (automatic)

The WAL is append-only: every `set` of an existing key and every `delete`
leaves dead bytes behind.  (A `set` with exactly the stored value writes nothing,
for typed and for string values: no log entry, no new record in the browser.)  A process that keeps overwriting a few keys — a game
server saving its match states on every move — grows its WAL, and with it the
**resident set** (the WAL is mmap'd), without bound until somebody calls
`db.checkpoint`.  Measured in 9rooms (2026-12-09): 16 matches, ~13 MB per minute,
`matches.kvwal` at 128 MB after ten minutes with well under 1 MB of live data.

Therefore every persistent Kv compacts itself:

- **When:** a `set` / `set_blob` / `delete` whose record does not fit into the
  current mapping (the moment `kv_mmap_grow` would run) **and** the live records
  plus the new one take at most **half** of what is in the WAL.
- **What:** exactly the rewrite of `kv.checkpoint` (§6.3: temp file, `fsync`,
  atomic `rename`, dump and secondary indexes rewritten), then the record is
  appended to the fresh WAL.  If less than half is dead, the mapping grows as
  before.
- **Cost:** a compaction copies the live bytes, which by the rule are at most the
  dead bytes written since the previous one — amortised O(1) per written byte.
- **Pointers:** it happens only where a grow may already move the mapping
  (`mremap(MREMAP_MAYMOVE)`, table in §6.7), so no `kv.get` pointer that was
  valid across a `set` before becomes invalid now.  A key or value passed to the
  write that points into the old mapping is copied first.

Test: `tests/test_kv_wal_overwrite_bounded.aiml` (8 keys overwritten 1000 times,
~48 MB written per store, the WAL stays in its 16 MB reserve).

`db.auto_checkpoint` (the example above) is not implemented; the compaction on
grow makes it unnecessary for bounding a WAL.

### 6.4 Storage Root — `db.set_path` and `AIONDB_PATH`

Until 2026-04-30 AionDB used a fixed default `./aiondb/` relative to the
working directory. That leads to two problems:

1. **IDE watchers** scan the project directory and choke on the
   sparse-extended `.kvwal` files (apparent size MB–GB per file).
2. **Several tools** in the same repo write into the same `aiondb/`,
   which leads to mix-ups.

`db.set_path` sets a global storage root that is used by all
subsequent `db.open*` calls:

```aiml
- call: [db.set_path, "/home/user/.cache/myproject/aiondb"]
- decl: [kv, Kv<string:string>, { call: [db.open_kv, "config", {persist: true}] }]
# → /home/user/.cache/myproject/aiondb/config.kvwal

- decl: [traj, ..., { call: [db.open_kv, "trajectory", {persist: true, path: "runs/"}] }]
# → /home/user/.cache/myproject/aiondb/runs/trajectory.kvwal
```

#### Resolution order

Re-evaluated on **every** `open_*` call:

1. **`AIONDB_PATH` env var** (always dominates)
2. the value set via `db.set_path()`
3. fallback `./aiondb/`

Then the `path:` argument of the `open` function is appended:

| `path:` argument | Behaviour |
|---|---|
| not set / empty | use the root only |
| relative path (`"sub/dir/"`) | append root + sub-path |
| absolute path (`"/tmp/..."`) | as-is, root is ignored (backward-compat for tests) |

The directory is **created on `open`, including all intermediate levels**.  Until
2026-10-15 this was a single-level `mkdir`: a `path: "sub/dir/"` failed on the first
open with `ENOENT`, the open path carried on, and the store stayed silently empty.  The
example `runs/trajectory.kvwal` two paragraphs above was therefore unsupported.

#### Examples

```bash
# Tul program sets the default in AIML code:
# - call: [db.set_path, "/home/user/.cache/tul"]

# Use the program default:
./tul_train ...
# → /home/user/.cache/tul/...

# Override via env var:
AIONDB_PATH=/data/aiml/run42 ./tul_train ...
# → /data/aiml/run42/...
```

#### Design goals

- **Programmatic default** in AIML code via `db.set_path` — apps such as
  `tul_train` can build in a sensible default path
  (e.g. under `~/.cache/`), without every CLI call having to pass
  a path.
- **Operational override** via env var without a source change —
  for containers, CI, multi-run setups.
- **Test compatibility** through absolute-path pass-through —
  existing tests that use `/tmp/aiml_test_xyz/` work
  unchanged.
- **IDE-friendly default layout** — if the root is outside the
  workspace, no file watcher sees the sparse files.

> **Note:** `db.set_path` only changes the default for **future**
> open calls. Stores that are already open keep the path they
> originally chose.

### 6.5 Cross-Process Sync — db.reload_kv

AionDB loads the WAL file exactly **once** on the first `open_kv` call (singleton per name).
If another process (e.g. the backend) writes new entries after startup, the
current process does **not see them automatically**.

`db.reload_kv(handle)` solves this problem: it closes and reopens the WAL file descriptor,
clears the in-memory cache, and replays the WAL from the beginning. Afterwards, all
entries written by other processes in the meantime are visible.

```aiml
- decl: [kv, Kv<string:DeckSet>, g.db_decksets]
- call: [db.reload_kv, kv]          # Re-read WAL from disk
- decl: [has, i32, { call: [kv.has, some_id] }]
```

**When to use:** Whenever a process opens a persistent KV and then needs to read data
written by another process — especially with frontend/backend separation sharing a
common `./aiondb/` directory.

**When not needed:** Within a single process that both writes and reads itself
(the writing `kv.set` call already updates the in-memory cache).

### 6.6 Memory Eviction — db.kv_evict

Long-running processes (e.g. per-file training) may accumulate large
mmap-resident page pages that are no longer needed in the current phase.

`db.kv_evict(handle)` releases those pages back to the OS via
`madvise(MADV_DONTNEED)`. The **index stays intact**, the file stays
open, and subsequent reads transparently re-fault the pages from disk.

```aiml
- call: [db.kv_evict, kv]      # release mmap pages, keep index + handle
#                              # with index_dump: true the index itself is
#                              # file-backed and is released as well (§6.2.1)
- decl: [v, string, { call: [kv.get, "k"] }]   # works — page faults in
```

**Semantics**

| Operation | Effect |
|---|---|
| `kv.get / has / .len / iter / get_blob` | Index lookup unchanged; mmap re-faults on touch |
| `kv.set` | Appends to mmap (pages re-fault into RAM) |
| `kv.delete` | Index entry removed; tombstone written to WAL |
| `db.reload_kv` | Reopens fd, rebuilds index from WAL |

**Typed mode (`Kv<string:Foo>`):** the `decoded_cache` (LRU-bounded to
1024 entries) is fully cleared on `evict`. Subsequent reads decode from
the mmap'd serialized blob.

**Non-persistent KVs (`{persist: false}`):** there is no mmap; `evict`
clears the in-memory map (data is lost — same semantic as before).

**Tensor stores** (opened internally via `tensor.save`/`tensor.load`)
expose `tensor.kv_evict(store_name)` which resolves the singleton
handle automatically:

```aiml
- call: [tensor.kv_evict, "${cfg.db_tag}_pf${fi}_tul_trajectory"]
```

> **When to use:** After writing data that won't be re-read soon. The
> page-faulting cost on next read is paid only for actually-touched
> pages; cold data stays on disk.

### 6.7 Pointer Lifetime Contract for `Kv<K,V>`

`kv.get(key)` returns a pointer that depends on the value mode and
storage class:

| Mode | Source | Invalidated by |
|---|---|---|
| **Blob / Fixed (persistent)** | mmap'd WAL | `kv.checkpoint` / `kv.clear` / `kv.set` / `kv.delete` *only if it triggers `mremap`-grow or the compaction on grow (§6.3.1)* |
| **String (persistent)** | mmap'd WAL (with `\0` terminator) | same as above |
| **Typed (persistent)** | `decoded_cache[key]` | `kv.set(key,_) / kv.delete(key) / kv.evict / kv.clear / kv.checkpoint`, **plus LRU eviction** when cache > 1024 entries |
| **Any mode (non-persistent)** | `kv->map[key]` (typed: `decoded_cache[key]`) | `kv.set(key,_) / kv.delete(key) / kv.clear / kv.evict` |

**Self-write exception (typed, both storage classes).** `kv.set(key, p)` where `p` is the
`ref<T>` that `kv.get(key)` returned — i.e. the value **is** the key's own cache slot — does
**not** invalidate `p`: the slot is encoded and persisted, never released (a self-write is a
no-op for the slot, spec/61 §5.5 step 0). Only a `kv.set(key, v)` with any other value `v`
replaces and frees the slot. See §6.7.1.

**Important changes from earlier versions:**

- **Blob/Fixed/String pointers are no longer invalidated by `kv.set` on
  a different key.** Old WAL records stay in the file; the index just
  points to the latest. Pointers from earlier `kv.get` calls remain
  valid until the entire mmap is replaced (`checkpoint` / `clear`) or
  the file grows (`mremap-grow`, only when total writes exceed the
  initial 16 MB reserve) or compacts itself in its place (§6.3.1).
- **Typed pointers can be invalidated by `kv.get` on other keys**
  (LRU eviction when more than 1024 distinct typed entries are read).
  For typical workloads this is harmless; for >1024 simultaneously held
  typed pointers, set `MAX_DECODED_LRU` higher or rebuild your access
  pattern.
- **`kv.evict` is now safe across pointer holders for blob/fixed/string**
  — it only releases pages, not the mapping. Pointers remain valid.

> **Recommendation:** Treat `kv.get` pointers as **borrowed, short-lived
> references**. Don't store them across `checkpoint`/`clear`/`mremap-
> grow` boundaries. For long-lived references in typed mode, copy the
> struct fields you need.

### 6.7.1 Typed Kv Access Patterns (`kv.get`, `kv.get_copy`, `ref<T>`)

Typed `Kv<K:T>` where `T` is a struct with heap fields (strings, lists,
maps, buffers) requires **explicit choice** between three access patterns,
enforced at compile time:

| Pattern | Declaration | Semantics | When to use |
|---|---|---|---|
| **Zero-copy view** | `decl: [p, ref<T>, kv.get(k)]` | `p` is a borrow of the decoded_cache slot (spec/61 §5.4). Mutations land directly in the cache. `kv.set(k, p)` encodes the cache and writes WAL; eviction is skipped because the cache IS the canonical state — the slot stays, so `p` remains valid after the set (self-write, §6.7). | Read-only fast access, or in-place updates that persist back to the same key. |
| **Deep-copy value** | `decl: [p, T, kv.get_copy(k)]` | `p` has its own malloc'd heap allocations (encode-then-decode roundtrip at decl site). Mutations to `p` do NOT touch the cache. `kv.set(k, p)` encodes `p`, then evicts the cache. | Local mutations that might or might not be persisted; or when you want isolation from cache state. |
| **— ERROR —** | `decl: [p, T, kv.get(k)]` | Would do shallow memcpy → `p` shares heap pointers with cache → use-after-free on mutate-and-set-same-key (see `doc/issue/kv_get_mutate_set_same_key_crash.md`). | **Compiler rejects** with diagnostic suggesting `ref<T> + kv.get` or `T + kv.get_copy`. |
| **— ERROR —** | `decl: [p, ref<T>, kv.get_copy(k)]` | Semantically contradictory: deep-copy wasted on a borrow. | **Compiler rejects** with diagnostic suggesting `T + kv.get_copy` or `ref<T> + kv.get`. |
| **— ERROR —** | `decl: [p, ptr<T>, kv.get(k)]` | A `ptr<T>` is a unique owner; the cache slot is owned by the store (spec/61 §5.4). | **Compiler rejects** with diagnostic suggesting `ref<T>` or `get_copy`. |

```aiml
- model:
    name: Player
    fields:
      - [player_id, string]
      - [creature_ids, list<string>]

# (1) Zero-copy view — cheapest path, mutations propagate to cache.
- decl: [p, ref<Player>, { call: [players.get, "n@g.de"] }]
- call: [p.creature_ids.push, "c-1"]
- call: [players.set, "n@g.de", p]      # safe — cache is canonical

# (2) Deep-copy — independent struct, costs one encode+decode pass.
- decl: [p, Player, { call: [players.get_copy, "n@g.de"] }]
- call: [p.creature_ids.push, "c-1"]
- call: [players.set, "n@g.de", p]      # safe — encode reads p, then evict cache
```

The compiler implements the diagnostic in `src/core/ast_compiler_stmt.cpp::
visitDeclStmt` by reading `ctx.kvGetCalled` / `ctx.kvGetCopy` flags set by
the Kv method dispatch in `ast_compiler_call.cpp`. Primitive types
(`string`, `i32`, …) and structs without heap fields (`hasHeapFields == false`)
are exempt — there's nothing to share/free.

For struct types `T` registered without heap fields (only primitive members),
both `ref<T>+get` and `T+get` are safe; the compiler does not emit a
diagnostic.

`kv.set` is uniform — it inspects the value's type at compile time:
- value-type `T` arg → spill to temp alloca, encode struct bytes
- `ref<T>` arg → pass pointer through directly (no temp alloca; encode reads
  through the pointer)

At runtime, `aiml_db_kv_set` additionally checks if `val` aliases the
current decoded_cache slot for `key`; if so, eviction is replaced with a
plain bookkeeping drop (no `free_decoded`) — the cache and user struct
share the same heap pointers (some of which may be user-pushed literals
or non-decoded data), and double-freeing them is undefined.

### 6.7.2 Reusable deep-copy into a caller buffer (`kv.get_copy_at`)

`kv.get_copy(k)` allocates a **fresh independent deep-copy on every call**.  In a
hot loop that copies the same record each iteration (e.g. a per-tick scheduler that
does `decl: [m, T, kv.get_copy(k)]` every frame), that is one full heap allocation
per iteration.  Until the codegen frees value-type locals at scope exit, those
copies accumulate; and even once it does, the allocate/free churn is pure overhead.

`kv.get_copy_at(key, dst)` gives the **same isolation as `get_copy` with a bounded,
non-accumulating footprint**: it deep-copies the stored value **into a caller-owned
buffer that is reused across calls**.  The reused thing is the **struct shell**; the
nested heap fields (lists/strings/maps) are still re-decoded (allocated) each call,
with the buffer's previous heap freed first — so the live footprint stays bounded
across calls (no accumulation), but each call is not literally zero-allocation.

| Pattern | Declaration / call | Semantics | When to use |
|---|---|---|---|
| **Reusable deep-copy** | `decl: [buf, T]` **once**, then `kv.get_copy_at(k, {'&': [buf]})` per use (or `kv.get_copy_at(k, pbuf)` with `pbuf: ptr<T>`) | Before refilling, the runtime **deep-frees `buf`'s current heap fields**, then decodes the stored value fresh into `buf`.  `buf` is fully independent of the decoded_cache (like `get_copy`).  Returns `i32` — `1` = found & copied, `0` = missing key (`buf` left unchanged), `-1` = value present but the blob failed to decode (schema mismatch / corrupt): `buf` is deep-freed and zero-inited, so it is **safe to reuse but holds no valid value** — the caller must not read/tick/write it back. | Hot paths that repeatedly copy a record into the same working buffer (scheduler tick, per-frame reads) — bounded footprint, no accumulation across calls (decode still allocates the heap fields each call, but the prior ones are freed first). |

Ownership / lifetime contract:

- The caller owns `buf` and declares it **once** (a class member, or a local hoisted
  out of the loop).  `get_copy_at` never allocates `buf` itself.
- Each call is self-cleaning: `buf`'s previous heap (nested lists/strings/maps) is
  freed **before** the new decode overwrites it, so repeated calls into the same
  `buf` do **not** grow memory.  On the first call `buf` must be zero-initialised
  (the default for `decl: [buf, T]`); freeing zeroed fields is a no-op.
- After the call, `buf` holds an **independent** deep copy: mutating it does not touch
  the cache; `kv.set(key, buf)` encodes `buf` then evicts, exactly like the `get_copy`
  value path.
- `buf`'s type must be the Kv's value type `T`.  `T` without heap fields degrades to a
  plain byte copy (still valid).  The `dst` argument is a `ptr<T>` (pass `{'&': [buf]}`
  for a value-type local, or a `ptr<T>` directly).
- **Decode-error contract (`-1`):** if the stored blob cannot be decoded into `T`
  (schema fingerprint mismatch after a model change, or a structurally corrupt blob),
  the runtime deep-frees any partially-decoded fields, zero-inits `buf`, and returns
  `-1`.  Callers **must** branch on the result and only read/tick/write-back `buf`
  when the result is `1`.  Because a schema-mismatched blob stays undecodable until it
  is rewritten, a hot loop should record such keys and skip them rather than decode
  them every iteration (each failed decode re-emits the `[ser-FATAL]` diagnostic).

```aiml
# Reusable buffer — ONE allocation for the lifetime of the owner.
- class:
    name: Scheduler
    members:
      - [work, MatchSession]     # reused per tick, never re-alloc'd
    methods:
      - def:
          name: tick_one
          args: [[mid, string]]
          body:
            - decl: [ok, i32, { call: [<.matches.get_copy_at, mid, {'&': [<.work]}] }]
            # Only 1 means <.work holds a valid copy; 0 = missing, -1 = undecodable.
            - if: { condition: { neq: [ok, 1] }, then: [{ return }] }
            # <.work is now an independent copy of matches[mid]; mutate + set back.
            - idx: [<.matches, mid, <.work]
```

Runtime: `aiml_db_kv_get_copy_at(kv, key, dst)` — missing key → return `0` (dst
untouched); else `aiml_ser_free_decoded(dst, nodes, n)` then `aiml_ser_decode(wal_val,
dst, nodes, n)` → return `1`.  Never returns the cache slot; `dst` is always
caller-owned and independent.

### 6.7.3 Who fills the `decoded_cache` — and what the 1024 bound guarantees

The 1024-entry bound of §6.7 is only a bound if **reads are the only thing that populates
the cache**, and the pointer contract only holds if the trim keeps its hands off the entry
the current call is about to hand back. Both rules are normative:

1. **A read never returns a slot it has just released.** `kv.get` / `kv.get_copy` insert the
   freshly decoded value, mark it most-recently-used, and only then trim. That trim evicts
   from the cold end and **must leave the most-recently-used entry alone** — it is the one
   being returned. A trim that drains the whole list hands the caller a pointer into a
   freed slot; the next read of that value walks released string pointers.
2. **Only reads populate the cache.** Index maintenance must not. The `db_indexed` backfill
   that `db.open_kv` emits for every indexed field walks *all* existing rows; it may *use* a
   cached decode when one is there, but a row it decodes itself belongs in its own buffer
   and is released again (`aiml_ser_free_decoded`) once the field value is indexed. If the
   backfill published those rows into `decoded_cache` instead, opening a store with N rows
   would pin N decoded rows — the documented bound would not be a bound — and the cache
   would hold entries the LRU list never heard of.

Rule 2 is what makes rule 1 reachable when it is broken: once `decoded_cache.size()`
exceeds the LRU list's length, the trim can never get back under the bound by popping that
list, so it pops **all** of it — including the entry just inserted and returned.

Measured on 2026-11-04 (cai, German Wikipedia into the knowledge graph): the name store
holds two `db_indexed` fields and tens of thousands of rows, so every `db.open_kv` filled
the cache with every row and left the LRU list nearly empty. Reads kept hitting that cache
and looked healthy for 50 minutes. The first `kv.set` on a name evicted its key, the next
read of that same name missed, and the trim then freed the slot that read returned — the
process died in `aiml_ser_deep_copy` → `enc` → `strlen` on a released string, 50 minutes of
graph work lost with it. A store under 1024 rows never showed it. Regression:
`tests/kv_decoded_cache/run.sh` (1200 rows, two processes over one WAL).

What rule 2 costs when it is broken, measured in the same session: a cai process that
opens its nine stores and does nothing else (`graph stats`) peaked at **289 MiB** before the
fix and **258–260 MiB** after it — ~30 MiB pinned in read caches at open time, with no read
having happened yet. Against a store set with no rows the difference is **0 MiB**, which is
the signature to look for: the old behaviour grew with the row count, the fixed one does
not. (Run-to-run spread ±2 MiB. The per-row cost is ~250–300 bytes — 32-byte struct, four
string headers, the map node with its key — so one 18k-row store accounts for ~5 MiB and the
30 MiB are the several indexed stores together.)

### 6.8 Migration Notes — Format Versions

Each `.kvwal` file starts with a 32-byte header containing magic
`AIMLKVWL`, format version, mode flags, and `wal_used` cursor.

| Version | Format | Note |
|---|---|---|
| (pre) | no header, raw records | rejected on open with FATAL |
| 1 | header + records, strings without `\0` | rejected on open with FATAL |
| **2** | header + records, **strings include `\0` terminator** for zero-copy reads | current |

**Upgrading to a new build:** delete all stale `.kvwal` files
(`rm -rf aiondb/`) and re-create the data. The runtime aborts with a
clear FATAL message if it encounters a file from an older version.

**Sparse-file operational notes** (apparent size 16 MB+ per KV):

- `cp --sparse=always` to copy without inflating
- `rsync -S` (or `--sparse`)
- `tar --sparse` (or `-S`)
- `ls -la` shows apparent size; `du -h` shows real disk usage
- Disk quotas count real blocks, not apparent

> **9rooms migration step:** before the first run with the
> mmap-refactored libaiml, remove the `aiondb/` directory (or at least
> all `*.kvwal` files). The game re-populates them on next launch. No
> AIML source changes required — the C-API and AIML method signatures
> are stable.

### 6.9 Shared W₀ — pf_ensure_base_weights

Per-file training uses the merge formula `W_new = W_0 + μ_post`, which requires
all sub-runs to share the **same** starting weights W₀.

Without explicit initialization, each worker would independently random-init
(via `train_transformer_on_texts` with `resuming=0`), producing divergent W₀
values and invalidating the merge.

`pf_ensure_base_weights(lm_bpe, cfg)` runs on the **main thread** before worker
start:

1. Builds `base_store = build_store_name(cfg.pf_db_tag, "tul_transformer")`
2. Checks `tensor.load(base_store, "tok_embed")` — if non-null, returns (already
   initialized, e.g. from a prior training run)
3. If null: random-inits global weights + calls `init_layer_lists(base_store, 0, cfg)`
   + calls `save_transformer_weights(...)` to persist to WAL
4. All workers then find weights in the base store and start with `resuming=2`

```aiml
# In train_per_file, after pf_precollect, before worker start:
- call: [pf_ensure_base_weights, lm_bpe, cfg]
```

The merge's `mp.base_store` points to `build_store_name(cfg.pf_db_tag, "tul_transformer")`
which is guaranteed to have weights after this call.

### 6.10 The typing belongs to the store, not to whoever opens it

A `Kv<K:V>` is typed by its **first** open.  `db.open_kv` keeps
a registry per `(directory, name)`; every further open of the same store
in the same process gets **the same** handle back -- with the `val_size` and
the descriptor of the first open (§6.4 determines the directory).

This leads to a normative rule:

> **Every open of a store must request the same value type.**  If a
> later open differs in `val_size`, in typing (typed vs. raw) or in the
> schema fingerprint of the descriptor, that is a **programming error**.  The
> runtime reports it loudly on open and aborts; it must not silently serve the
> deviating opener.

The reason this cannot be caught deeper down: `kv.get` decodes with
the descriptor of the **handle** and returns a pointer to the decoded record;
the call site reads it as its own **declared** type.  The
fingerprint that protects every KV blob (§7, `aiml_ser_decode`) cannot
see this -- blob and handle do match, only the reader does not.  Without a
guard at open, the deviating reader reads the bytes of a foreign record layout:
`has` says 1, the record looks plausible, and the first string pointer
that lands on non-pointer bytes crashes when passed on
(`aiml_ser_encode` <- `aiml_ser_deep_copy`).

In addition, the WAL header (§6.8) carries `flags` (typed) and `val_size` of the
**creating** open.  When an existing file is opened, both are compared with
what is requested; a deviation is **reported, but not** turned into an
abort -- an appended field (§7, schema evolution) changes `val_size`
legitimately.  With a stored layout (`<name>.kvlayout`, §7) this message is dropped: the
layout says exactly what has changed.

**Where the rule bites.**  For a global, name and type are on *one* line:

```aiml
- decl: [disc_enemies_kv, Kv<string:Enemy>, { call: [db.open_kv, "disc_enemies", {persist: true}] }]
```

If the state is moved into a class or a classgroup instance as per spec/58,
they are in **two** places -- the type in the class body, the name in the
constructor:

```aiml
- class:
    name: WeltSpeicher
    members:
      - [feinde, Kv<string:Enemy>]        # type here
    methods:
      - def:
          name: oeffne
          body:
            - set: [<.feinde, { call: [db.open_kv, "disc_enemies", {persist: true}] }]   # name here
```

That is admissible and correctly typed (a probe across global, class member,
classgroup instance, group method and two-step borrow shows the typed open call
on all five paths).  During a **step-by-step**
migration, however, global and member open the same store, and a swapped
pair (name of one store, type of the other) is then exactly the case above: no
compiler error, not a word at runtime, a record read as something foreign.  Found on
2026-11-11 in datacreatures (an aborted repository pilot), reproduced in
`tests/kv_typ_divergenz/`.

### 6.11 Persistent `Kv` in the browser (wasm32)

`db.open_kv(name, {persist: true})` keeps its data in the browser as well: across a
reload of the page and a restart of the app (WebView included).  The program does
not change; what lies underneath does.

**Why not the WAL file.**  Natively the kernel writes the pages of the `MAP_SHARED`
mapping back.  Emscripten's `mmap` is a private copy and its file system lives in
memory: the store worked and was empty after the next start.

**Backing.**  IndexedDB, database `aiondb`, one entry per key (`[store, key]`, where
`store` is the resolved directory plus name, §6.4).  The WAL image stays in the wasm
heap, so §6.7 (pointer lifetime) and every read path are unchanged.  A `set` writes
exactly one entry, however large the store is.  There is no `.kvwal`, no dump
(`index_dump` is ignored) and nothing to compact.

| Call | In the browser |
|---|---|
| `db.open_kv(..., {persist: true})` | reads the whole store; **suspends** the program |
| `set` / `set_blob` / `delete` / `clear` | changes the image at once, queues the change |
| `db.checkpoint` | waits until everything queued is durable; `0`, or `-1` if the browser refused.  **Suspends** |
| `db.reload_kv` | waits for the queue, then reads again (another tab may have written).  **Suspends** |
| `db.kv_evict` | drops decoded values only |
| `db.write_error` | text of the last refused write or open, `""` if the last one succeeded |

**When is a write durable.**  Queued changes are handed to the browser as soon as the
program gives control back, at the latest at the end of the frame, and when the page
is hidden or left.  From there the browser needs a few milliseconds; a page that is
destroyed within them loses that last transaction.  All changes made without giving control back form **one**
IndexedDB transaction, across all stores: after a crash either all of them are there
or none.  Whoever must know waits with `db.checkpoint`.

**A refused write** (`QuotaExceededError`: the device is full) loses nothing in the
running program: the changes stay queued and are tried again every 5 seconds and
with every further change.  `db.write_error` says so without waiting, so that a
program can ask after saving and tell its user.  Natively it is always `""`.

**No IndexedDB** (node, some private modes): the store is unavailable as with an
unreadable WAL.  Reads are empty, writes are refused with a message, `db.write_error`
names the reason.

**Limits.**  The program links with `-sASYNCIFY=1`; without it the link fails.  The
whole store is held in memory.  `Store<T>`, `VecStore` and `TimeSeries` with
`persist: true` have no browser backing: opening one says so on stderr, and its data
ends with the page.  `db.tx_*` is not part of the wasm runtime.

Tests: `tests/test_db_web_kv.aiml`, in a browser with `tests/wasm/db_web/`.

---

## 7. Schema Evolution — Records of an Older Version

A value type grows.  Records of a **persistent `Kv`** that were written before stay
readable as long as the type only changes in one way: **new fields at the end** (append
only — never remove, reorder, rename or retype).

```aiml
# Program v1:
- model:
    name: Zone
    version: 1
    fields:
      - [zone_id, string]
      - [plants,  list<Plant>]

# Program v2:
- model:
    name: Zone
    version: 2
    fields:
      - [zone_id, string]
      - [plants,  list<Plant>]
      - [mood,    string, "still", { version: 2 }]   # NEW: old records read as "still"
```

- **F31-7-1** This holds at every level: for the value type itself, for elements of a
  `list`, values of a `map`, nested models and `ptr<T>` targets.  Several versions may lie
  between record and program, and one store may hold records of all of them.
- **F31-7-2** A new field gets what a fresh instance has: its declared default, else zero,
  `""`, an empty container, `null` for a `ptr<T>`; a new nested model exists and has its own
  defaults.  A default that is no constant reads as zero (as in F29-16).
- **F31-7-3** AionDB recognises new fields by itself.  `version:` of the type and
  `{ version: N }` of a field document the change for the reader; they decide nothing here.
- **F31-7-4** Anything else is **refused loudly**, never guessed: the message names the
  field, the read yields an empty record (`get_copy_at` → -1), and the stored record stays
  as it is.  Do not write such an empty record back.  Also refused is a type that contains
  itself through `ptr<T>`, as soon as it changes at all.
- **F31-7-5** A field that was *only* renamed keeps its value: records do not name their
  fields.  The open warns, because two exchanged fields of the same type look the same.
- **F31-7-6** For everything F31-7-4 refuses, declare the old form under another name, open
  the old store with it and write the records into a new store.

**How it works.**  A record is a sequence of values without names, so it can only be read
with the layout it was written with.  The open therefore stores the layout (fields, types)
of the value type next to the records: natively in **`<name>.kvlayout`**, in the browser in
an IndexedDB store of its own (§6.11).  Every record of a type with strings or containers
carries the fingerprint of its layout; if it is not the current one, the record is brought
into the current form while it is read.  On disk it stays as it is until the next `set`, a
checkpoint copies it unchanged.  A type of plain numbers has no fingerprint in its records:
they are rewritten once, at the first open with the new version.  The same happens when a
type of plain numbers gets its first string or container.

**Limits.**

- `<name>.kvlayout` belongs to the data: copy and back it up together with `<name>.kvwal`.
- Layouts are stored since this chapter was implemented (2026-12-23).  A store written by an
  older build gets its layout when a build that knows them opens it with the **unchanged**
  type; do that before the type grows.
- The layout depends on the pointer size: files are not exchanged between 32 and 64 bit.
- `Store<T>`, `VecStore` and `TimeSeries<T>` do not take part.
- An older program cannot read records of a newer one (F31-7-4: a field is gone).

---

## 8. Complete Usage Examples

### 8.1 Game Loop with ECS

```aiml
# --- ECS components as model (pure data, column layout automatic) ---
- model:
    name: Position
    members: [[x, f32], [y, f32]]

- model:
    name: Velocity
    members: [[dx, f32], [dy, f32]]

- model:
    name: Health
    members: [[hp, i32]]

# --- Open stores ---
- decl: [positions,  Store<Position>]
- decl: [velocities, Store<Velocity>]
- decl: [health,     Store<Health>]
- set:  [positions,  { call: [db.open, "positions"] }]
- set:  [velocities, { call: [db.open, "velocities"] }]
- set:  [health,     { call: [db.open, "health"] }]

- decl: [history, TimeSeries<Health>]
- set:  [history, { call: [db.open_timeseries, "health_history"] }]

# --- Define systems ---

# Movement system: no eid needed — pure data transformation
# Column layout → SIMD processes 8 pos_x values simultaneously
- def:
    name: move_system
    args: [[pos, ref<Position>], [vel, ref<Velocity>]]
    body:
      - set: [pos.x, { +: [pos.x, vel.dx] }]
      - set: [pos.y, { +: [pos.y, vel.dy] }]

# Damage system: eid needed — deletes entity from multiple stores
- def:
    name: damage_system
    args: [[eid, i32], [h, ref<Health>]]
    body:
      - if: [{ <=: [h.hp, 0] }, true]
        then:
          - call: [health.delete, eid]
          - call: [positions.delete, eid]
          - call: [velocities.delete, eid]

# --- Initialization: spawn 1000 enemies ---
- decl: [i, i32]
- set: [i, 0]
- while: [{ <: [i, 1000] }]
  body:
    - decl: [pos, Position]
    - decl: [vel, Velocity]
    - decl: [hp,  Health]
    - set: [pos.x, { call: [math.random, 0.0, 1000.0] }]
    - set: [vel.dx, 1.0]
    - set: [hp.hp, 100]
    - call: [positions.add,  pos]
    - call: [velocities.add, vel]
    - call: [health.add,     hp]
    - set: [i, { +: [i, 1] }]

# --- Game loop ---
- def:
    name: game_loop
    return: void
    body:
      - call: [db.begin_frame, { call: [time.now] }]

      # Compiler generates intersection loop: positions ∩ velocities
      - call: [db.run_system, move_system, positions, velocities]

      # Compiler generates loop over health alone
      - call: [db.run_system, damage_system, health]

      - call: [db.end_frame]
```

### 8.2 AI Application: Feature Store for ML Training

```aiml
# Collect training data for a reinforcement learning agent:

- class:
    name: Observation
    members:
      - [frame,      i64]
      - [pos_x,      f32]
      - [pos_y,      f32]
      - [enemy_dist, f32]
      - [action,     i32]   # 0=up, 1=down, 2=left, 3=right
      - [reward,     f32]

- decl: [replay_buffer, Store<Observation>]
- set:  [replay_buffer, { call: [db.open, "rl_replay", {max_size: 1000000}] }]

- def:
    name: record_step
    args: [[obs, Observation]]
    return: void
    body:
      - call: [replay_buffer.add, obs]

# Mini-batch for training (random 64 samples):
- def:
    name: sample_batch
    return: list<ref<Observation>>
    body:
      - return: { call: [replay_buffer.sample_random, 64] }
```

### 8.3 AI Application: RAG with Vector Search

```aiml
# Retrieval-Augmented Generation: store documents and find similar ones

- class:
    name: Document
    members:
      - [doc_id,   string]
      - [title,    string]
      - [content,  string]

- decl: [docs,       Store<Document>]
- decl: [doc_vecs,   VecStore]
- set:  [docs,     { call: [db.open,     "documents"] }]
- set:  [doc_vecs, { call: [db.open_vec, "doc_embeddings", {dims: 768}] }]

# Insert document + store embedding:
- def:
    name: index_document
    args: [[doc, Document], [embedding, list<f32>]]
    return: void
    body:
      - call: [docs.add, doc]
      - call: [doc_vecs.set, doc.doc_id, embedding]

# Find similar documents for a query (k=3):
- def:
    name: retrieve
    args: [[query_embedding, list<f32>]]
    return: list<Document>
    body:
      - decl: [matches, list<VecResult>]
      - set:  [matches, { call: [doc_vecs.search, query_embedding, 3] }]

      - decl: [result, list<Document>]
      - decl: [i, i32, 0]
      - while:
          condition: { lt: [i, matches.len] }
          body:
            - decl: [m, VecResult, { at: [matches, i] }]
            - decl: [d, ref<Document>]
            - set:  [d, { call: [docs.get, m.id] }]
            - call: [result.push, d]
            - set:  [i, { +: [i, 1] }]
      - return: result
```

---

## 9. Performance Characteristics

| Operation | Complexity | Note |
|-----------|------------|-------|
| `store.get(id)` | O(1) | Slot index (no primary_key) or HashMap lookup |
| `store.add(v)` | O(1) amortized | Append to active page |
| `db.query(store, ...)` | O(N) | Can become O(log N) with index |
| `db.run_system(fn, s1, s2)` | O(min(|s1|,|s2|)) | Intersection via slot bitmap |
| `kv.get(key)` | O(1) | Hash table |
| `kv.set(key, val)` | O(1) amortized | Including the `db_indexed` hook — independent of how many rows share a field value (spec/45) |
| `timeseries.at(t)` | O(log N) | Binary search on timestamps |
| `timeseries.range(a,b)` | O(K) | K = number of results |
| `vecstore.search(v, k)` | O(log N) | HNSW index |
| Column read (SIMD) | O(N/8) | 8× faster than scalar loop |

---

## 10. Thread Safety

All `db` operations are **implicitly thread-safe** (category 1, see Chapter 47).
The runtime guarantees:

- **Singleton handles:** `db.open_kv("name", {persist: true})` always returns the same
  handle for the same name+path — no duplicate WAL, no memory leak.
- **Atomic single operations:** `kv.set`, `kv.get`, `kv.has`, `kv.delete`, `store.add`,
  `store.get` are each atomic. Concurrent calls from different threads
  on the same handle are safe.
- **Checkpoint safety:** `db.checkpoint` is serialized — no race between
  checkpoint and set/delete.

**Not atomic** are sequences of multiple calls (e.g. `has` + `set`).
For atomic read-modify-write the AIML author must use an explicit `lock`.

---

## 11. AionDB2 — Next-Generation Storage Engine

The existing AionDB design in this chapter remains the **stable compatibility path**.
Its `Store<T>` mmap/page model, WAL behavior, singleton handles, and current KV
semantics must continue to work unchanged so that existing AIML projects do not break.

For larger persistent datasets and more traditional on-disk database structures,
we introduce a separate engine line: **`aiondb2`**.

The key architectural rule is:

- **No refactor-in-place of AionDB v1 semantics**
- **No silent behavior changes for `db.open`, `db.open_kv`, `db.open_timeseries`**
- **New storage engine lives beside the old one, with explicit opt-in**

### 11.1 Why `aiondb2` instead of refactoring `aiondb`

The current AionDB design is strongly optimized around:

- zero-copy pointers into mapped pages
- ECS-style direct component access
- simple WAL replay semantics
- language/runtime integration that assumes stable pointer behavior

An industrial on-disk engine with B-tree or LSM-tree internals introduces a
different world:

- custom block/page formats
- explicit pager or compaction layers
- separate read/write paths
- on-disk indexes and recovery metadata
- different pointer lifetime and caching rules

Trying to retrofit these properties into the original engine would risk breaking:

- zero-copy assumptions in `Store<T>`
- KV reload/evict semantics
- current performance expectations
- old databases and deployed programs

Therefore `aiondb2` is specified as a **new backend family**, not as a hidden rewrite.

### 11.2 Positioning

`aiondb2` is intended for cases where the original mmap/WAL-first design becomes
awkward or too memory-coupled:

- very large KV datasets
- range scans over sorted keys
- secondary indexes
- remote or partially local storage
- workloads where direct `ref<T>` borrows into mapped pages are not the dominant advantage

`aiondb` remains the natural choice for:

- ECS component stores
- local zero-copy object access
- page-mapped entity data
- tightly integrated single-process runtime access

### 11.3 Planned engine styles

`aiondb2` may expose more than one internal engine strategy, but all under a
new explicit namespace/API surface.

Candidate implementations:

- **B-tree / B+tree engine**: best fit for sorted key lookup, range scans,
  page-oriented persistence, and LMDB-style designs.
- **LSM-tree engine**: best fit for write-heavy append workloads, blob stores,
  and large KV datasets where compaction is acceptable.

The final choice may be:

- one default engine only, or
- multiple backends selectable by option

This chapter does **not** require that `aiondb2` preserves the same internal
pointer model as `aiondb`.

### 11.4 API separation

To avoid ambiguity, `aiondb2` must be opened explicitly. The old API keeps its
current meaning.

Illustrative direction:

```aiml
# Existing engine, unchanged semantics:
- decl: [entities, Store<Entity>]
- set:  [entities, { call: [db.open, "entities"] }]

# New engine family, explicit opt-in:
- decl: [cfg2, Db2Kv<string:PlayerConfig>]
- set:  [cfg2, { call: [db2.open_kv, "player_configs"] }]
```

Possible naming options:

- reserved namespace `db2`
- explicit backend option, e.g. `{engine: "aiondb2"}`
- distinct handle types such as `Db2Store<T>`, `Db2Kv<K:V>`

Preferred rule: **new namespace plus new handle types**, because this prevents
accidental mixing at compile time.

### 11.5 Pointer and loading semantics

Unlike `aiondb`, `aiondb2` must not promise universal raw zero-copy pointers for
all store types.

Allowed models for `aiondb2`:

- page-pinned pointer valid for the current transaction/snapshot
- decoded object view backed by an internal cache
- iterator/cursor API instead of raw `ref<T>` borrows
- streaming reads from block storage

This means `aiondb2` is free to read data:

- from mmapd blocks,
- from pager-managed file pages,
- or via direct file-handle / block reads

depending on engine design.

In other words: **direct file-handle reads are valid in `aiondb2`**, but they are
an implementation choice of the new engine, not a semantic change to `aiondb`.

### 11.6 Compatibility contract

The compatibility contract between both generations is:

- `aiondb` databases continue to open with `db.*`
- `aiondb2` databases open only with the new API
- no automatic in-place upgrade on first open
- migration is explicit and tool-driven

Suggested migration path:

```aiml
- call: [db2.import_from_db, old_store, new_store]
- call: [db2.export_to_db, new_store, old_store]   # optional tooling
```

If file formats differ, the runtime must reject mismatched opens clearly rather
than attempting heuristic fallback.

### 11.7 Initial scope recommendation

To keep the project tractable, `aiondb2` should start with a narrower target than
full parity with all v1 database forms.

Recommended first scope:

1. `Db2Kv<K:V>` for persistent sorted key/value access
2. range iteration and prefix/range scan support
3. explicit transactions / snapshots
4. blob-friendly persistence for AIML tensors and large values

Later scope:

- `Db2Store<T>` with indexed object storage
- secondary indexes
- remote page/block backends
- replication and distributed operation

### 11.8 Relationship to future work

Several open topics from this chapter may move more naturally into `aiondb2`
than into the original engine:

- B-tree indexes
- remote/distributed stores
- compression tiers
- encrypted pages/blocks
- advanced query planners

This is intentional. `aiondb` should stay lean and stable; `aiondb2` is the place
for more ambitious storage-engine work.

---

## 12. Open Design Questions (Future Work)

- **Indexes**: Automatic B-tree indexes for `where` fields — no compiler integration yet.
- **Joins**: `join` syntax is specified but not yet implemented.
- **Distributed stores**: `db.open_remote("host:port", "store_name")` — extension for Chapter 32 (Network).
- **Encryption**: Transparent AES encryption at the page level.
- **Compression**: LZ4 or Zstandard for rarely used pages (cold storage).
- **Reactive queries**: `db.subscribe(query, callback)` — called when the result set changes.

## Insight into open stores

For an operations view (cosmos `doc/spec/99` §99.2), `db` hands out metrics of the **open
persistent** stores — never contents.

```yaml
- decl: [count, i32, { call: [db.open_count] }]
- decl: [name,  string, { call: [db.open_name, idx] }]
- decl: [path,  string, { call: [db.open_path, idx] }]
- decl: [wal,   i64,    { call: [db.open_wal_used, idx] }]
- decl: [rows,  i64,    { call: [db.open_entries, idx] }]
- decl: [wrts,  i64,    { call: [db.open_writes, idx] }]
```

- Only **open** stores are shown: a store that nobody has opened is not
  operational state but a file.
- `open_writes` is a **counter**, not a timestamp.  A timestamp would cost a clock access
  on the hot path for every write; the view compares two snapshots anyway, and the
  difference says "it is moving", while the snapshot time says how old the statement is.
- An index out of range returns empty or `0` — no crash, no exception
  (`tests/test_kv_introspection.aiml`).
- **No values.**  A UI that shows KV contents will sooner or later show a secret,
  and the justification "only for diagnostics" holds until the first screenshot in a ticket.


### Production compatibility gate

Existing public syntax, return values, native ABI and persisted legacy WAL formats must remain compatible. New transaction and asset lease features are opt-in. The legacy zero-argument transaction stubs remain no-ops (return 0), not ACID. No automatic migration or checkpoint of legacy stores is permitted. Before release, run the full unchanged corpus, AOT and WASM checks, native fault tests, and the new actual AIML acceptance fixtures against the exact release candidate. Any intentional breaking change requires a separately approved migration/version.

#### Conditional mutations in the opt-in text gateway

`db.tx_insert_if_absent(session, store, key, value) -> i32` stages a SET only when the session-visible key is absent. `db.tx_compare_exchange(session, store, key, expected, replacement) -> i32` stages a SET only when the key exists and its text equals `expected` byte for byte (an existing empty string is distinct from absence). Return 1 when staged, 0 when the predicate does not match, or the existing negative status for errors/conflicts. A staged result is **not committed**; the caller must check `db.tx_commit` and may need to retry the entire transaction. Both operations see earlier staged writes/deletes, enforce the same validation and payload limits, and use the domain revision guard. Competing reservations cannot both commit from the same revision. Legacy APIs are unchanged. Tests must cover absent/existing/empty values, mismatch without mutation, rollback, persistence, invalid handles, competing sessions and actual AIML syntax.
