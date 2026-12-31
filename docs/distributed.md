# Distributed execution: design

Status: proposal, revision 3. Only the control-plane state (`pkg/cluster`, M0) is implemented. Tracking issue:
febinct/iceblood#9.

iceblood runs a query in one process ([architecture.md](architecture.md#current-limitations): "There is no distributed
execution or shuffle"). This document describes how one query spreads over a coordinator and N nodes on different machines,
Trino- and StarRocks-style, while keeping the single-node engine as the unit of execution on each node.

Revision 2 followed an adversarial review against the code. Every rule below that exists because of a concrete failure is
marked with the review item it closes (`C1`–`C6` critical, `M1`–`M12` major). Revision 3 settles six design risks with
measurements and with how other engines solve them (`R1`–`R6`); [Measurements](#measurements) has the numbers and
[Review log](#review-log) lists every item.

References (commits pinned):

| Engine | Commit | What we take |
|---|---|---|
| Trino | `a6bdca3c` | Fragmenting at exchanges, partial/final aggregation and its adaptive skip, `replicateNullsAndAny`, the join distribution rule, split weights, task lifecycle, the V2 control plane (sequenced commands, inventory on reconnect, leases), Iceberg commit fragments |
| StarRocks | `0613236` | Windowed-ack push exchange, rendezvous placement of file splits for cache affinity, global runtime filters with fixed builder counts, AUTO streaming pre-aggregation, batch deploy |
| Spark | AQE (`sql/core/.../adaptive/`) | Re-planning between materialized stages from statistics, rows only through capped side channels (scalar subqueries, dynamic partition pruning); task retry from stage outputs |
| DuckDB | serialization specs (`src/include/duckdb/storage/serialization/*.json`) | A spec beside the code, generated codecs, numbered properties with defaults, versioned compatibility |
| Iceberg on Spark | `SparkDistributedDataScan` | Manifest planning on executors for large tables |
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
- **Versions** (`R6`): v1 requires the same commit and codec version everywhere, as Trino requires one version. Because
  fragment properties are numbered and never reused, a later version can accept nodes one codec version behind: nodes are
  upgraded first and the coordinator writes only properties the oldest node knows (DuckDB `serialization_compatibility`,
  StarRocks' nodes-first upgrade order).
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

## Stage model

Settles `R1` (no pipelining) and prepares `R5` (fault tolerance).

iceblood already runs a query as stages that each end in a materialized table, and plans the next one from it. The cluster
keeps that: **a stage finishes before the stages that read it start** (blocking exchanges), as Spark and Flink batch do by
default and as Spark AQE requires. Within a stage the pipeline still streams scan → filter → probe → partial aggregate
without materializing anything, so the cost of blocking falls on hash exchanges between stages.

Why not Trino's pipelined exchanges:

- The adaptive loop re-plans from what a stage produced; Spark's experimental pipelined shuffle states that pipelined
  exchanges "give up AQE coalescing and skew optimization".
- Blocking outputs are complete files on the producing nodes, which is what makes task retry possible (see
  [Failures](#failures-and-memory)); Trino needs a separate spooling exchange manager for that.
- Fewer stages hold resources at once.

The price is latency on deep join pipelines and interactive top-N queries. A later option is Flink's hybrid shuffle
(FLIP-235): consumers may start reading a producer's spilled output early, which keeps outputs recoverable.

## Remote tables

A scattered stage leaves its result on the nodes. In the coordinator's `Context` it becomes a **remote table** (`M1`):

```
Remote { exchange, rows, bytes, types, ndv: Vec<u64>, bounds: Vec<(min, max)>, null_counts, layout: Gathered | Hashed{keys, buckets} | Broadcast }
```

Revision 3 replaces "gather whatever the planner reads" after measuring what it reads (`R2`, [Measurements](#measurements)).
The engine's uses of an intermediate table in `pkg/engine` are, by kind:

| Kind | Calls | Methods | For a remote table |
|---|---:|---|---|
| Statistics | ~230 | `rows` (169), `empty`, `memory`, `on_disk`, `spilled`, `is_full`, `stored` | answered from the `Remote` summary |
| Where the table lives | ~95 | `load`, `hold`/`unhold`, `put_away`, `keep_only`, `drop_piece`, `mark` | commands to the nodes that hold it, or nothing |
| Metadata | ~28 | `alias`, `rename` | renumbering in the summary |
| **Data** | ~14 | `key_filter`, `key_runs`, `value` | below |

The data reads, as Spark AQE treats them:

1. **Key filters and key runs** over a join's build table (`region.blood` 536/554/828, `set_keys.blood`, `key_runs.blood`,
   `asof.blood`, `anti_bounds.blood`): 99 % of the data reads measured. They are built **on the nodes** from their part of the
   build table and merged on the coordinator, exactly: a key filter is a set of keys and merges by union, key runs merge by
   union of ranges. This is the same channel as [runtime filters](#joins), and it is exact, which the eliminated joins of `C4`
   need. They grow with the data (384,160 keys at SF1, so tens of millions at SF100), so they are never gathered as rows.
2. **Small results** (`value` in `outer_rows`, `heavy_keys`, `leaders`, `winners`, `near`): a scalar, cells of a top-N table, or
   row places of a few winners. They go to the coordinator over a **small-result channel** capped at `small_result_max_rows`
   (10,000) and `small_result_max_bytes` (1 MB); above either cap the producing stage stays `Local`.
3. **Whole-table scans by the planner**: `late_joins.repeats` reads every row to see whether a column repeats. When its
   table is remote it becomes a node-side check (each node reports whether its part repeats and its keys' sketch; a key in two
   parts is a repeat) or, simpler in v1, the stage stays `Local` above `small_result_max_rows`.
4. Anything else that reads rows of a remote table keeps its producer `Local`; `EXPLAIN` names the call.

The `Remote` summary carries exact row counts, bytes, per-column null counts and min/max, and HyperLogLog sketches for
distinct counts, merged from the producing tasks (Spark `MapOutputStatistics` plus column statistics).

## Fragments

A fragment is one `exec.Pipeline` plus everything in `Context` it refers to, renumbered into a fragment-local `Context`
(`M1`):

- tables (`Source.Table`, `Step.Join.build`) as exchange inputs;
- scalar subquery values (`Op.Param`), `bucket_filters` (`InBuckets`), nested type shapes (`Type.Nested`), dictionaries and
  string tables it reads;
- the `scan.ScanSpec`, `exec.Ex` trees, and the [splits](#splits).

The coordinator ships the structure; each node **compiles it itself** (`compile_as(mut cx: Context, …)`,
`pkg/exec/program.blood:2973`), against its own `Context`, worker count and data: compiled programs depend on local data (join
build codes, `find_held`) and are never shipped. `plan_sql` (`pkg/engine/to_sql.blood`) stays a debugging aid.

### The fragment codec

Settles `R4` (the codec has to follow a fast-moving engine). Deriving encoders on the engine's own types (`@derive` on
`exec.Pipeline`, `scan.ScanSpec`, `exec.Ex`) was tried: it compiles in principle, but reached 51 types in 10 packages before it
stopped growing, touched 32 upstream files, can't derive tuple fields, and would ship whole internal values such as
`tabular.Table` inside `scan.Relation`. That makes every upstream change a merge conflict.

Instead, as DuckDB does for its plans (`scripts/generate_serialization.py` over `storage/serialization/*.json`):

- **`pkg/cluster/fragment/*.spec`**: one spec per distributable operator and expression kind, listing fields with numbered
  properties, types and defaults. Only what we distribute has a spec; v1 starts with scans, filters, computed columns,
  aggregates and their expressions.
- **A generator** writes the Blood types and their encoders from the specs; a field equal to its default isn't written.
- **A hand-written converter** in `pkg/cluster` maps `exec.Pipeline` and friends to the generated types and back. When
  upstream changes an engine type, only the converter stops compiling, and the compiler says where.
- A pipeline with a step that has no spec, or a converter that refuses a value, stays `Local`.
- Tests: round trip of every spec type; and a corpus test that converts every pipeline `tests/sql-compare`, TPC-H and TPC-DS
  produce, encodes, decodes, converts back and compares with the original.

Property numbers are never reused; a removed field is marked deleted. That keeps open a version window later (`R6`).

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

## Manifest planning on large tables

Settles `R3` (the coordinator plans every manifest). For a table whose current snapshot lists more than
`distributed_planning_manifests` (default 256) manifests, manifest planning is itself a scattered stage: the splits are
manifests, nodes decode and prune them with the scan's filters and send back the surviving data and delete entries, and the
coordinator assigns `file_no`/`row_start` and builds the delete index from those (Iceberg's `SparkDistributedDataScan` with
`read.data-planning-mode`, StarRocks `plan_mode`). Smaller tables keep planning on the coordinator. Manifests decoded once are
cached per snapshot on the coordinator.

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

- v1: any task failure, lost node or expired lease fails the query (Trino pipelined mode).
- Later (`R5`): stage outputs are complete files on the producing nodes ([Stage model](#stage-model)), so a failed task
  runs again on another node, and a consumer that can't fetch a lost output resubmits the producing tasks (Spark lineage and
  `FetchFailed`). That needs deterministic task outputs, which fixed splits and per-task seeds give. Long queries can keep
  their outputs in object storage instead of local disk, as Trino's exchange manager does.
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
| M1 | Scattered scans with gather: placement rules, `.Listed` planning, splits with deletes and row starts, the fragment spec, generator and converter, remote-table summaries, the small-result channel, self-describing exchange, task admission on nodes | scans, filters, projections, `_rowid`, tables with all three delete kinds, and TPC-H Q1/Q6 equal single node on 4 nodes; the codec corpus test passes |
| M2 | Partitioned aggregation: 512 buckets, owner merge, adaptive partial aggregation, grouping sets, distinct-aggregate rewrite | ClickBench and TPC-H aggregations equal; high-cardinality `GROUP BY` scales with nodes |
| M3 | Joins: kind table, replicate nulls and any, broadcast and partitioned, runtime filters, key filters and key runs built on nodes and merged exactly, exact filters for eliminated joins | 22 TPC-H queries equal at SF10; the targeted join tests pass |
| M4 | Top-N, sort, limit, windows with `PARTITION BY` | TPC-DS equal at SF10 |
| M5 | Writes: partition exchange before sinks, one commit, query-id idempotency, `Unsure` handling, cleanup | interop reads equal; fault tests show no duplicate or corrupt commits |
| M6 | Scheduling: rendezvous placement with delete grouping, split weights and credits, row-group splits, skew reports, distributed manifest planning above 256 manifests | warm reruns hit cache on the same nodes; skew reported; planning time on a 100k-file table drops with nodes |
| M7 | Operations: query retry, cluster memory limit, credential proxying and STS sessions, traces, Kubernetes example; then task retry from stage outputs | fault suite passes; a node killed mid-query costs its tasks, not the query |

## Open questions

- h2 client: extend `pkg/flight`'s server-side h2, or HTTP/1.1 from `pkg/client` for data and h2 only for control?
- Should the query engine stop running tasks itself above some cluster size, so planning and merges keep a core?
- The six probe sites that TPC-H and TPC-DS never reached (`asof`, `anti_bounds`, `heavy_keys`, `leaders`, `near`,
  `outer_rows`): their code puts them in the two kinds measured, but `tests/sql-compare` should confirm their sizes.
- Upstream interest: the design keeps everything behind `--cluster` so the single-node path is unchanged.

## Measurements

Done on throwaway branches of `30243383`, not merged.

**What the planner reads (`R2`)**: every call in `pkg/engine` that reads data of an intermediate table wrote one marker
file per (site, table rows). TPC-H SF1 (22 queries) and TPC-DS SF1 (99 queries) as Iceberg tables in `--folder` mode; all 121
ran.

| Site | Kind | TPC-H queries | TPC-DS queries | Max rows | TPC-DS median |
|---|---|---:|---:|---:|---:|
| `region.blood` 536, 554 | key filter, build side | 20 | 97 | 384,160 | ~440 |
| `region.blood` 828 | key filter, eliminated join | 10 | 76 | 384,160 | 214 |
| `key_runs.blood` 49, 57 | key runs | 0 | 5 | 65,298 | 5,169 |
| `set_keys.blood` 44, 49 | key filter | 0 | 1 | 31,723 | |
| `winners` (row places) | small result | 1 | 1 | 100 | |
| `late_joins.blood` 150 | whole-table read | 1 | 0 | 57 | |

No read touched a table over 500,000 rows (TPC-DS SF1 `store_sales` has 2.9 M). Never reached: `asof`, `anti_bounds`,
`heavy_keys`, `leaders`, `near`, `outer_rows`.

**Deriving encoders (`R4`)**: `@derive(std.Json)` on `exec.Pipeline`, `Source`, `Step`, `Finish`, `Join`, followed through
what they contain: 51 types derived in `exec`, `scan`, `engine`, `parquet`, `tabular`, `sql`, `regex`, `csv`, `puffin`, 32
files touched, about 8 more types each round when stopped; tuple fields such as `Vec<(u64, Vec<tabular.ParquetType>)>` can't
derive.

## Review log

| Item | Finding | Resolved in |
|---|---|---|
| C1 | Delete files and `_rowid` offsets lost when files are split | [Splits](#splits) |
| C2 | `NOT IN` with NULL build keys under partitioning | [Joins](#joins) |
| C3 | Broadcast of build-output joins duplicates rows | [Joins](#joins) |
| C4 | Eliminated joins with a skippable filter | [Joins](#joins) |
| C5 | Ack-delay backpressure deadlocks across stage boundaries | [Transport](#transport) |
| C6 | Cleanup and retry on `LedgerError.Unsure` | [Writes](#writes) |
| M1 | Scattered scans with gather: placement rules, `.Listed` planning, splits with deletes and row starts, the fragment spec, generator and converter, remote-table summaries, the small-result channel, self-describing exchange, task admission on nodes | scans, filters, projections, `_rowid`, tables with all three delete kinds, and TPC-H Q1/Q6 equal single node on 4 nodes; the codec corpus test passes |
| M2 | Raw dictionary ids hashed for `Names.Scan`/`Slot` | [Self-describing payload](#self-describing-payload) |
| M3 | Joins: kind table, replicate nulls and any, broadcast and partitioned, runtime filters, key filters and key runs built on nodes and merged exactly, exact filters for eliminated joins | 22 TPC-H queries equal at SF10; the targeted join tests pass |
| M4 | `relation()` often returns `.Table` | [Placement](#placement) |
| M5 | Float sums and `random()` | [Goals](#goals-and-non-goals), [Process-wide state](#process-wide-state) |
| M6 | Scheduling: rendezvous placement with delete grouping, split weights and credits, row-group splits, skew reports, distributed manifest planning above 256 manifests | warm reruns hit cache on the same nodes; skew reported; planning time on a 100k-file table drops with nodes |
| M7 | Operations: query retry, cluster memory limit, credential proxying and STS sessions, traces, Kubernetes example; then task retry from stage outputs | fault suite passes; a node killed mid-query costs its tasks, not the query |
| M8 | Engine subprocess model | [Process model](#process-model) |
| M9 | N× files, lost sort order, uniqueness checks | [Writes](#writes) |
| M10 | Transactions with pending state | [Placement](#placement) |
| M11 | 64-piece cap, local spill reusing the network bits, NULL skew | [Hashing](#hashing-across-processes), [Joins](#joins) |
| M12 | Joins without equality keys | [Joins](#joins) |
| R1 | Stages don't pipeline into each other | [Stage model](#stage-model) |
| R2 | The planner may need rows of large intermediate tables | [Remote tables](#remote-tables), [Measurements](#measurements) |
| R3 | The coordinator plans every manifest | [Manifest planning on large tables](#manifest-planning-on-large-tables) |
| R4 | The fragment codec has to follow the engine's types | [The fragment codec](#the-fragment-codec), [Measurements](#measurements) |
| R5 | Losing a node fails the query | [Failures and memory](#failures-and-memory), [Stage model](#stage-model) |
| R6 | All nodes on one build | [Control plane](#cluster-membership-and-control-plane) |
