# Distributed execution: design

Status: proposal, revision 2. Nothing here is implemented. Tracking issue: febinct/iceblood#9.

iceblood runs a query in one process ([architecture.md](architecture.md#current-limitations): "There is no distributed
execution or shuffle"). This document describes how one query spreads over a coordinator and N nodes on different machines,
Trino- and StarRocks-style, while keeping the single-node engine as the unit of execution on each node.

Revision 2 follows an adversarial review against the code. Every rule below that exists because of a concrete failure is
marked with the review item it closes (`C1`–`C6` critical, `M1`–`M12` major), and [Review log](#review-log) lists them.

References (commits pinned):

| Engine | Commit | What we take |
|---|---|---|
| Trino | `a6bdca3c` | Fragmenting at exchanges, partial/final aggregation and its adaptive skip, `replicateNullsAndAny`, the join distribution rule, split weights, task lifecycle, the V2 control plane (sequenced commands, inventory on reconnect, leases), Iceberg commit fragments |
| StarRocks | `0613236` | Windowed-ack push exchange, rendezvous placement of file splits for cache affinity, global runtime filters with fixed builder counts, AUTO streaming pre-aggregation, batch deploy |
| iceblood | `114b4984` | Everything below the cut |

## Terms

`--workers` already means threads per query (`pkg/server/command.blood:200`) and `exec.Worker` is a thread's state. So:

- **node**: a machine running `iceblood serve --cluster node`.
- **coordinator**: the node a query was sent to.
- **task**: one fragment running on one node, inside one engine process, with that engine's `--workers` threads.
- **single node**: the current behaviour, which stays the default.

## Goals and non-goals

v1 goals:

- Read queries over Iceberg tables on object storage run on N nodes: scan, filter, project, partial→final aggregation, the
  join kinds in [Joins](#joins), top-N, sort, limit.
- `INSERT` and `CREATE TABLE AS` without uniqueness checks write files on the nodes and commit once on the coordinator.
- **Correctness target**: answers equal single-node iceblood with the same `--workers` and DuckDB on the comparison suites,
  exactly for exact types; for `DOUBLE`/`FLOAT` aggregates within a relative error of 1e-12 (`M5`: `SumReal` is a plain
  sum, `pkg/exec/state.blood:1134`, so any reordering changes the last bits, as changing `--workers` already does). `LIMIT`
  without `ORDER BY` may return any valid rows. `random()` and friends draw per task.
- A stage that doesn't qualify ([Placement](#placement)) runs on the coordinator exactly as today.

Non-goals for v1: task retry or spooled exchanges, row-level `UPDATE`/`DELETE`/`MERGE` on nodes, inserts with uniqueness
checks, statements inside an open transaction with pending writes, recursive CTEs, elastic scaling mid-query, more than one
coordinator per query, nodes on different commits.

## Process model

Today a query runs in an **engine subprocess** of the front process (`pkg/server/fleet.blood`, `serve --as-engine`), with
admission (`line.blood`), memory brokering (`broker.blood`) and a host-wide cache in `/dev/shm` (`shared.blood`). The
cluster keeps that model on every host (`M8`):

| Piece | Runs in |
|---|---|
| Client protocols, auth, admission of the query | front process of the coordinator host, as today |
| Planning, the adaptive stage loop, merges, commit | the engine running the query on the coordinator host (the **query engine**) |
| Cluster membership, control streams | front processes: each node's front keeps one control connection to every peer front |
| Tasks | engines on each node, admitted by that node's `line` and memory-brokered by its `broker`, like local queries |
| Data exchange | engine ↔ engine directly, over TLS; engines on one host use loopback (there is no in-memory pass-through across processes) |

A task is admitted like a query of its own: if a node's line is full, the task waits, and the coordinator sees `queued` in
the task status. This keeps one engine crash from taking the node down and reuses the per-host memory and cache machinery.

## Cluster membership and control plane

From Trino V2 (`execution/v2/control/`):

- Fronts connect with **mutual TLS**: every node has its own certificate from a cluster CA (`--cluster-ca`,
  `--cluster-cert`). A shared secret alone would let one compromised node impersonate the coordinator to its peers (`M7`).
- `Hello{node_id, instance_id, epoch, commit, codec_version, arch, cores, memory, cache_bytes}`. A node is refused unless
  `commit` and `codec_version` match the coordinator's; `arch` may differ once the [cross-architecture hash
  test](#hashing-across-processes) passes, otherwise mixed architectures are refused.
- Commands per task are sequenced and applied exactly once, in order: `CreateTask{seq, token}`, `AddSplits{seq}`,
  `NoMoreSplits{seq}`, `EndTask{seq, cancel|abort}`. Nodes answer `TaskStatus{applied_seq, state, stats}`,
  `Filters{…}`, `Done{outputs}`. `token` is signed by the coordinator and scoped to `(query, task, node, expiry)`; engines
  accept exchange connections only with a valid token for that query (`M7`).
- **Control traffic has its own connection**, apart from data, so heartbeats never queue behind exchange batches.
- Heartbeat 1 s, lease 30 s. A node that hears nothing for a lease aborts every task of that coordinator; a coordinator that
  hears nothing fails that node's queries.
- **Epochs**: a restarted front has a new epoch. Peers fail every query that had tasks with the old epoch, then accept the new
  one. Queries never survive a coordinator restart; nodes do.
- `system.nodes` lists nodes with state (`active`, `draining`, `gone`, `refused`), commit, arch and load. `system.tasks`
  lists tasks.

Reuse: `pkg/server` (`serve.blood`, `peer.blood`), `pkg/tls`, the h2 framing of `pkg/flight` (server-only today; the client
side is new).

## Placement

iceblood has no static physical operator tree: `lower()` produces `Pipe`/`Draft`s and the adaptive drivers in
`pkg/engine/steps.blood` and `region.blood` run one `exec.Pipeline` at a time, each producing a table in `exec.Context` that
later steps read directly (`r.ctx.rows` alone is called 169 times in `pkg/engine`). So distribution is decided **per stage
inside the adaptive loop**.

Each stage is `Local` (as today) or `Scattered` over nodes. A stage is `Scattered` only if all of these hold, and `Local`
otherwise:

1. Its scan relation is `.Listed` after `read_stats`. `relation()` returns `.Table` in several cases
   (`pkg/engine/stats.blood:595-608`), and then the scan would read manifests on every node (`M4`). When distributed,
   `read_stats` is asked for `.Listed`; if it can't give one, the stage stays `Local`.
2. It reads more than `distribute_min_bytes` (default 256 MB) after pruning.
3. Nothing in it depends on order: no sort elimination (`Pipeline.ordered`, `pkg/exec/pipeline.blood:232`), no
   `emit_ordered`, no `Pipeline.ranked` (`M3`).
4. It reads no state of an open transaction: pending files (`stats.blood:281`), temporary tables, in-memory CTE tables
   (`M10`).
5. It needs no process-wide state from [the table below](#process-wide-state) that has no distributed form.
6. Its operators are in the supported set ([Operators](#operators)).

`EXPLAIN` prints the placement of each stage and, for `Local` ones, which rule kept it local.

## Remote tables

A scattered stage leaves its result on the nodes. In the coordinator's `Context` it becomes a **remote table** (`M1`):

```
Remote { exchange, rows, bytes, types, ndv: Vec<u64>, bounds: Vec<(min, max)>, null_counts, layout: Gathered | Hashed{keys, buckets} | Broadcast }
```

The engine code that needs the rows of a table (`ctx.rows`, `load`, `key_filter`, `value`, `alias`, `keep_only`) gets them
by **gathering**: the coordinator pulls the table into a local one first. Gathering is only allowed below
`gather_max_bytes` (default 256 MB); a step that would gather more forces its producer stage `Local` instead. Steps that only
need sizes and statistics (join ordering in `Region`, the distribution rule) read the `Remote` summary and don't gather.

## Fragments

A fragment is one `exec.Pipeline` plus everything in `Context` it refers to, renumbered into a fragment-local `Context`
(`M1`):

- tables (`Source.Table`, `Step.Join.build`) as exchange inputs;
- scalar subquery values (`Op.Param`), `bucket_filters` (`InBuckets`), nested type shapes (`Type.Nested`), dictionaries and
  string tables it reads;
- the `scan.ScanSpec`, `exec.Ex` trees, and the [splits](#splits).

The coordinator ships the structure; each node **compiles it itself** (`compile_as(mut cx: Context, …)`,
`pkg/exec/program.blood:2973`), against its own `Context`, worker count and data: compiled programs depend on local data (join
build codes, `find_held`) and are never shipped. The codec (`pkg/cluster/codec`) is versioned by `codec_version` and has
round-trip property tests for every `Source`, `Step` and `Finish` variant it supports. `plan_sql` (`pkg/engine/to_sql.blood`)
stays a debugging aid.

## Splits

Rewritten after `C1`. Delete files are separate `tabular.Entry`s matched to data files at scan time (equality deletes by
`key_reaches`, `pkg/scan/table.blood:1343`: `e.seq < d.seq`, partition and bounds; position deletes and deletion vectors in
`dead.blood`), and `_rowid` offsets come from `starts_of` over all data files (`table.blood:1160`). So the coordinator
resolves both before placing anything:

```
TableHeader { table, snapshot, schema, specs, name_mapping, sort_order }   // once per table per task
Split       { files: Vec<SplitFile>, weight: u64 }
SplitFile   { data: tabular.Entry, file_no: u64, row_start: u64, deletes: Vec<u32> }  // indexes into the task's delete list
```

- **The coordinator builds the delete index** once per scan: for each data file, the position-delete files and deletion
  vectors that name it and the equality-delete files that reach it. The task receives the delete `Entry`s it needs once and
  each `SplitFile` references them.
- `file_no` and `row_start` are assigned after `read_stats` over the full file list, before placement (`M3`). Splits are
  therefore not streamed while manifests decode in v1; `read_stats` decodes them before the region loop anyway (`M4`).
  Distributed manifest planning (StarRocks `plan_mode`) is future work.
- **Equality deletes**: a node reads every equality-delete file that reaches one of its data files, and caches it per
  process. Placement groups data files that share equality-delete files onto the same node where it can (below), and the
  split weight includes the delete bytes, so a table with many equality deletes doesn't multiply its delete reads by N.
  `CALL system.convert_equality_deletes` remains the fix for tables that need it.
- **Weight** = bytes to read after pruning, including deletes (Trino `SplitWeight`). A task holds at most
  `max_pending_split_weight` (16 standard splits per core) queued; the coordinator adds more as `TaskStatus` reports
  progress.
- **Placement** (StarRocks `HDFSBackendSelector`): rendezvous hash of the data file's url over active nodes, top 3
  candidates, first below 1.1 × the mean assigned bytes, else the least loaded. Data files that share equality-delete files
  are placed by the url of their first delete file instead.
- Within a task, row-group and page splitting (`cuts_of_few`, units in `pkg/scan/sched.blood`) is unchanged.

## Exchanges

### Transport

Push, with windowed acks (StarRocks `sink_buffer.cpp`): a producer sends `Batch{exchange, bucket, seq, eos, payload}`
with at most 4 unacknowledged batches per destination.

**Receivers never delay acks** (`C5`). A consumer stage starts only after its producers finish, and aggregation owners merge
only after every piece is in (`read_saved`, `MergeJob`, `pkg/exec/apart.blood`), so ack-based backpressure across a stage
boundary would park producers forever. A receiver stores incoming batches as `Held` chunks in memory and lets its governor
(`pkg/objstore/govern.blood`) move them to spill files under pressure, the way a local spill does; it fails the query only
when memory and spill space are both exhausted. Producers block only on their own in-flight window.

Batches are LZ4-compressed when that saves at least a third (the `packed_texts.blood` rule).

### Self-describing payload

Spill chunks (`Chunk`/`Seg`, `pkg/exec/spill.blood`) are the starting point, but several of their fields are process-local
(`M2`, review minor notes): `Chunk.path`, `Added.path` and `Saved.path` name local files, `Chunk.held` and `Chunk.texts`
point into this process's `Held` lists, and `Saved.shape` indexes the producing worker's `w.shapes` (`spill.blood:1611`,
`worker.blood:216`). The exchange encoding therefore is:

- a header with the column types, the state kinds and the `Shape` itself, not an index into one;
- every text column as bytes: dictionary ids, `Names.Scan`/`Names.Slot` numbers (`spill.blood:459-465`, `text.blood`),
  per-text numbers from `Pipeline.unread` and the 128-bit `words` encoding are resolved before encoding; the receiver
  re-interns them into its own `StrTable`s;
- no paths, no pointers.

### Hashing across processes

`key_hashes` (`spill.blood:590`) hashes dictionary strings by bytes (`parquet.hash_string`), normalizes `-0.0`, and mixes the
high word of wide values, so it is process-independent **once every key is bytes or a number** (above). Exchanges then use:

- **512 virtual buckets** chosen by a hash level of their own (`NETWORK_LEVEL`), distinct from the bits that local pieces use
  (`hashed_piece`, level 0), so an owner's local spill still spreads over its 64 pieces (`M11`);
- an `owner[bucket]` table fixed per query, round-robin over the nodes of the stage, so up to 512 consumers and better
  balance than 64 pieces;
- the grouping-set number as part of the key for `GROUPING SETS`, `ROLLUP`, `CUBE` (pieces are numbered `set × 64 + k`,
  `spill.blood:856-862`) (`M6`).

Before mixed architectures are allowed, a test hashes the same keys with the SIMD and scalar paths on x86-64 and arm64 and
compares.

## Operators

### Aggregation

Two phases (Trino `PushPartialAggregationThroughExchange`, StarRocks local+global):

1. Each task aggregates its splits into its `Part`s (`pkg/exec/worker.blood`, `state.blood`) and sends the groups of
   bucket `b` to `owner[b]` in the payload above.
2. Owners merge with the existing piece merge and finish.
3. With fewer than `gather_max_groups` (default 32,768, merge.blood's `SPLIT_GROUPS`: "not worth splitting among workers")
   expected groups, there is no hash exchange: every task sends its whole `Part` to the coordinator.

**Adaptive partial aggregation**: a task whose partial table reduces rows by less than 20 % after 1.5 × its partial memory
passes input rows through as one-row states and re-probes periodically (Trino `PartialAggregationController`: ratio 0.8;
StarRocks AUTO).

**Distinct aggregates** (`M6`). `DistinctSets` (`pkg/exec/distinct.blood`) is process-wide and also serves `sum(DISTINCT)`
and `avg(DISTINCT)`. When distributed:

- one distinct argument (any distinct aggregates over it, plus non-distinct ones): pre-aggregate on `(keys, arg)` computing
  the non-distinct aggregates as partial states, exchange by `keys`, then aggregate again (Trino `PRE_AGGREGATE`);
- several distinct arguments: the stage stays `Local` in v1 (Trino's `MarkDistinct` per argument is future work).

### Joins

Rewritten after `C2`, `C3`, `C4` and `M12`. The distribution of a join depends on its kind (`pkg/exec/pipeline.blood:13-60`):

| Join | Broadcast build | Partitioned | Notes |
|---|---|---|---|
| `Inner`, `Left` (probe outer), `Semi`, `Anti`, `Mark` with `JoinNulls.Distinct` or `.Equal` | ✅ | ✅ | outputs probe rows only |
| any join with `JoinNulls.In` (`IN`/`NOT IN`/mark) | ✅ | ✅ with **replicate nulls and any**: build rows with a NULL key, and one arbitrary build row, go to every bucket (Trino `PartitioningScheme.replicateNullsAndAny`) | otherwise owners without the NULL return rows for `NOT IN` (`C2`) |
| `Right`, `Full`, `BuildSemi`, `BuildAnti`, `BuildMark`, joins with `notes` or feeding `Source.Missed` | ❌ never | ✅ | they output build rows; broadcast emits them once per node (`C3`) |
| no equality keys: cross joins (`keys` empty), ASOF, inequality-only, OR-forks | ✅ if the build side ≤ `broadcast_max_bytes` and the join is in the first row | ❌ | otherwise `Local` (`M12`) |

Rule (Trino `DetermineJoinDistributionType`, size-based branch):

1. Build ≤ `broadcast_max_bytes` (100 MB) and broadcast is allowed for the kind → broadcast.
2. Else swap sides if the swapped kind allows broadcast and the probe side is that small → broadcast. Swapping never
   produces a `Build*` kind.
3. Else partitioned if the kind allows it, swapping so the build is at least 8 × smaller; else `Local`.

Probe rows with a NULL key in a probe-outer join never match; they are spread round-robin instead of hashed, so they don't
pile onto one owner.

**Runtime filters**: each build task sends min/max, an IN-list (≤ 1,024 values) and a Bloom filter whose size and seed the
coordinator fixed in `CreateTask`, so they merge by OR. The coordinator merges once all builders of the join reported and
pushes the merged filter to probe tasks (`ScanSpec.members`, `sieves`, `ranges`) and to the split source, which drops files
whose bounds miss. A probe scan may start without an *advisory* filter after `runtime_filter_wait` (200 ms). Caps: 64 MB per
filter.

**Eliminated joins** (`C4`). `drop_if_done` (`pkg/engine/region.blood:789`) drops an input "when a scan that is still to come
will apply its keys exactly". When that scan is scattered, the filter it applies is **mandatory and exact**: an exact key set
(no Bloom), merged from every builder, and the scan's tasks wait for it without a timeout. If the exact set exceeds
`exact_filter_max_bytes` (16 MB) the join is not dropped.

### Sort, top-N, limit

- Top-N: tasks keep `Finish.Top`/`Heap`; the coordinator merges. The top-N bar (`pkg/scan/sched.blood`, `outlook.blood`) is
  published by the coordinator as tasks report their n-th value.
- Full sort: tasks sort runs; the coordinator samples keys and fixes range cuts (`Cut.Range`, `pkg/exec/spill.blood:538`).
  Cuts compare by `sort_word` (`spill.blood:557`), an 8-byte word after a `TextStart` and saturating for wide decimals, so
  the coordinator fixes one `TextStart` and the collation for all tasks and sorts within a range by the full key.
- `LIMIT` without `ORDER BY`: the coordinator ends the stage's tasks once it holds enough rows.
- Results reach the client through the query engine. It spills results it can't send yet (`pkg/results/pour.blood`), so a
  slow client never holds tasks open.

### Windows

Windows with a `PARTITION BY` run after a hash exchange on the partition keys, with the existing window operator per owner.
Without `PARTITION BY` they are `Local`.

### Writes

Rewritten after `C6` and `M9`.

- `INSERT`/`CTAS` into a partitioned table first **hash-exchange rows by the partition key**, so each partition has one
  writer and `sinks.blood`'s guarantee ("no more files than with one task") holds. Sorted tables sort within the owner.
  Unpartitioned tables write one file stream per task.
- Inserts with uniqueness checks or `INSERT OR IGNORE` (`AcceptKeys`, `pipeline.blood:249`) stay `Local`.
- Tasks return their `Vec<iceberg.FileRecord>` in `Done`; the coordinator builds one `ledger.Work` and commits through
  `commit_work` (`pkg/ledger/snapshot.blood`), which rebases on conflicts.
- Every snapshot a distributed write commits carries `iceblood.query-id` in its summary.
- **Failure before the commit is sent**: the coordinator deletes the files its tasks reported.
- **`LedgerError.Unsure`** (`snapshot.blood:127`: "Its files may be part of the table now"): nothing is deleted and nothing is
  retried. The statement fails with "commit outcome unknown" and the query id; `remove_orphan_files` cleans up later if the
  commit didn't land.
- **Retry** of a write only happens with the query id as an idempotency token: before committing again, the coordinator looks
  for a snapshot after its basis whose summary has that query id, and if one exists, reports success instead.
- Files of a node that vanished before reporting are left to `remove_orphan_files`.

## Process-wide state

These are shared within one process today. When a stage is scattered they get a distributed form or the stage stays
`Local`:

| State | Where | When scattered |
|---|---|---|
| Top-N bar | `pkg/scan/sched.blood`, `outlook.blood` | published by the coordinator |
| `DistinctSets` | `pkg/exec/distinct.blood` | pre-aggregation rewrite, or `Local` |
| `Leading` / `BestGroups` | `pkg/exec` | off |
| `Members` built from complete inputs | `pkg/scan/spec.blood` | built from merged runtime filters |
| Session join cache (`Lake.join_cache`) | `pkg/engine/join_cache.blood` | used by the query engine only; tasks build their own |
| `Pipeline.ranked`, `Pipeline.ordered` | `pkg/exec/pipeline.blood` | stage stays `Local` |
| Equality-delete sets | `pkg/scan` | per process, bounded by placement |
| `random()` seed | `pkg/exec/expr.blood:223` (`Draw`) | reseeded per task from `(query seed, task)` |
| Speculative execution on cached metadata | `pkg/objstore/vouched.blood` | the coordinator confirms the snapshot before releasing results, as today |
| Page, block and key caches | `pkg/pages`, `pkg/objstore` | per host; placement keeps them warm |

## Credentials

Rewritten after `M7`. Workers never receive catalog tokens.

| Credential | How a task gets it |
|---|---|
| Vended credentials from a REST catalog (`s3.*`, already short-lived and table-scoped) | forwarded with the task, dropped at task end; refreshes go through the coordinator over the control connection (`objstore/lease.blood`) |
| Remote signing (`objstore/signer.blood`) | the task asks the coordinator to sign request batches over the control connection; the coordinator holds the catalog token |
| User `TYPE s3` secrets, environment and profile credentials | the coordinator creates an STS session scoped to the table's locations where it can; forwarding long-lived keys requires `cluster_forward_static_keys = true` |
| GCS / Azure | bearer tokens and SAS forwarded with the task; never to an endpoint the catalog alone named (as [storage.md](storage.md) requires today) |

Table rights (`--auth-config`) are enforced on the coordinator before planning; tasks only ever see files of tables the
caller may read.

## Failures and memory

- Any task failure, lost node or expired lease fails the query (Trino pipelined mode).
- A read-only query is retried once, on a fresh snapshot, when a file vanished after a concurrent commit or a transport error
  happened before any row reached the client (StarRocks `ExecuteExceptionHandler`). Writes retry only as
  [above](#writes).
- Memory: each node's broker and governor keep their roles. The coordinator enforces `query_max_memory` as the sum of task
  reports and kills the largest query when the cluster is over (simplified Trino `ClusterMemoryManager`).

## Skew

- Aggregation: partial aggregation bounds a hot key to one row per task before the exchange.
- Joins: owners report bucket sizes; `EXPLAIN ANALYZE` shows max/median per stage. A build bucket larger than 8 × the median
  is reported in v1; splitting hot keys (StarRocks `HYBRID_HASH_PARTITIONED`) is future work.
- Single large files get row-group splits in M6.

## Observability

`EXPLAIN` shows each stage's placement and why; `EXPLAIN ANALYZE` adds per-node rows, bytes, time, skew, gathered bytes,
runtime filter effects and cache hit rate. `system.nodes`, `system.tasks`. Traces carry the query span to tasks.

## Testing

- **Equivalence**: N nodes on one host (separate fronts, ports and cache dirs) against `apps/s3sim`, with
  `distribute_min_bytes = 0`, compared with single node at the same `--workers` and with DuckDB, using
  `tests/sql-compare/suite_ab.py` and `tests/sql-compare`; floats compared within 1e-12 relative.
- **Targeted correctness**: `NOT IN` with NULLs on either side; every join kind × broadcast/partitioned; tables with
  position deletes, deletion vectors and equality deletes spread over nodes; `_rowid` and late materialization; grouping
  sets; distinct aggregates; eliminated joins with filters arriving late.
- **Placement fuzzing**: 1–8 nodes, random `owner[]`, random split sizes; answers must not change.
- **Faults**: kill a node mid-scan, mid-exchange, during commit and after commit before the reply; delay and drop control
  frames; the query fails or retries, no snapshot references unreported files, and no write is applied twice.
- **Interop**: distributed `INSERT` tables read back equal in Trino, Spark, PyIceberg and the DuckDB iceberg extension on the
  Iceberg REST fixture with SeaweedFS.
- **Cross-architecture hashing** before mixed clusters are allowed.

## Plan

| # | Milestone | Done when |
|---|---|---|
| M0 | Cluster foundations: `--cluster` modes, mTLS, control connections, epochs, `system.nodes`, commit/codec check | 4 nodes join and heartbeat; a killed node is `gone` within the lease; a restarted coordinator gets a new epoch and nodes rejoin; a node on another commit is refused |
| M1 | Scattered scans with gather: placement rules, `.Listed` planning, splits with deletes and row starts, fragment codec, remote tables, self-describing exchange, task admission on nodes | scans, filters, projections, `_rowid`, tables with all three delete kinds, and TPC-H Q1/Q6 equal single node on 4 nodes |
| M2 | Partitioned aggregation: 512 buckets, owner merge, adaptive partial aggregation, grouping sets, distinct-aggregate rewrite | ClickBench and TPC-H aggregations equal; high-cardinality `GROUP BY` scales with nodes |
| M3 | Joins: kind table, replicate nulls and any, broadcast and partitioned, runtime filters, exact filters for eliminated joins | 22 TPC-H queries equal at SF10; the targeted join tests pass |
| M4 | Top-N, sort, limit, windows with `PARTITION BY` | TPC-DS equal at SF10 |
| M5 | Writes: partition exchange before sinks, one commit, query-id idempotency, `Unsure` handling, cleanup | interop reads equal; fault tests show no duplicate or corrupt commits |
| M6 | Scheduling: rendezvous placement with delete grouping, split weights and credits, row-group splits, skew reports | warm reruns hit cache on the same nodes; skew reported |
| M7 | Operations: query retry, cluster memory limit, credential proxying and STS sessions, traces, Kubernetes example | fault suite passes |

## Open questions

- h2 client: extend `pkg/flight`'s server-side h2, or HTTP/1.1 from `pkg/client` for data and h2 only for control?
- Should the query engine stop running tasks itself above some cluster size, so planning and merges keep a core?
- How much of `Region`'s adaptive ordering survives when sizes come from `Remote` summaries instead of materialized tables?
- Upstream interest: the design keeps everything behind `--cluster` so the single-node path is unchanged.

## Review log

| Item | Finding | Resolved in |
|---|---|---|
| C1 | Delete files and `_rowid` offsets lost when files are split | [Splits](#splits) |
| C2 | `NOT IN` with NULL build keys under partitioning | [Joins](#joins) |
| C3 | Broadcast of build-output joins duplicates rows | [Joins](#joins) |
| C4 | Eliminated joins with a skippable filter | [Joins](#joins) |
| C5 | Ack-delay backpressure deadlocks across stage boundaries | [Transport](#transport) |
| C6 | Cleanup and retry on `LedgerError.Unsure` | [Writes](#writes) |
| M1 | The adaptive loop reads tables in its own `Context`; fragments reference `Context` by number | [Remote tables](#remote-tables), [Fragments](#fragments) |
| M2 | Raw dictionary ids hashed for `Names.Scan`/`Slot` | [Self-describing payload](#self-describing-payload) |
| M3 | Order-dependent scans and file numbering | [Placement](#placement), [Splits](#splits) |
| M4 | `relation()` often returns `.Table` | [Placement](#placement) |
| M5 | Float sums and `random()` | [Goals](#goals-and-non-goals), [Process-wide state](#process-wide-state) |
| M6 | Distinct aggregates and grouping sets | [Aggregation](#aggregation), [Hashing](#hashing-across-processes) |
| M7 | Credentials and the shared secret | [Credentials](#credentials), [Control plane](#cluster-membership-and-control-plane) |
| M8 | Engine subprocess model | [Process model](#process-model) |
| M9 | N× files, lost sort order, uniqueness checks | [Writes](#writes) |
| M10 | Transactions with pending state | [Placement](#placement) |
| M11 | 64-piece cap, local spill reusing the network bits, NULL skew | [Hashing](#hashing-across-processes), [Joins](#joins) |
| M12 | Joins without equality keys | [Joins](#joins) |
