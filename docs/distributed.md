# Distributed execution: design

Status: proposal. Nothing here is implemented. Tracking issue: see [Plan](#plan).

iceblood runs a query in one process ([architecture.md](architecture.md#current-limitations): "There is no distributed execution or
shuffle"). This document describes how one query spreads over a coordinator and N workers on different machines, Trino- and
StarRocks-style, while keeping the single-node engine as the unit of execution on each worker.

References read for this design (commits pinned):

| Engine | Commit | What we take |
|---|---|---|
| Trino | `a6bdca3c` | Fragmenting at exchanges, partial/final aggregation and its adaptive skip, join distribution rule, split weights, task lifecycle, the V2 control plane (one stream per worker, sequenced commands, leases), Iceberg commit fragments |
| StarRocks | `0613236` | Push exchange with windowed acks and same-node pass-through, one instance per node × DOP drivers, rendezvous placement of file splits for cache affinity, incremental split streaming, global runtime filters, AUTO streaming pre-aggregation, batch deploy |
| iceblood | `114b4984` | Everything below the cut: scans, pipelines, spill encodings, sinks, the ledger |

## Goals and non-goals

v1 goals:

- Read queries over Iceberg tables on object storage run on N workers: scan, filter, project, partial→final aggregation,
  broadcast and hash-partitioned joins, top-N, sort, limit.
- `INSERT` and `CREATE TABLE AS` write files on the workers and commit once on the coordinator.
- Results are identical to single-node iceblood (`--workers 1`) and to DuckDB on the existing comparison suites.
- A query that doesn't benefit (small inputs) runs on the coordinator exactly as today.

Non-goals for v1: task-level retry or spooled exchanges (Trino FTE), mixed binary versions in one cluster, row-level
`UPDATE`/`DELETE`/`MERGE` on workers, distributed window functions with a `PARTITION BY` that can't be hash-partitioned,
elastic scaling during a query, multi-coordinator HA.

## Roles

One binary, three modes of `iceblood serve`:

| Mode | Owns |
|---|---|
| `--coordinator` | Client protocols (HTTP, pgwire, Flight SQL), auth, admission, catalogs, parse/bind/optimize, `read_stats` (all manifest planning), the adaptive stage loop, runtime filter merge, final merge, commits |
| `--worker --join <coordinator>` | Executes fragments: scans, pipelines, partial and final aggregation pieces, join builds and probes, sinks. Holds no catalog session |
| default | Single node, unchanged |

A coordinator with no workers is a single node. The coordinator also executes fragments as worker 0, as a Trino
coordinator does with `node-scheduler.include-coordinator` (a StarRocks FE never executes).

## Cluster membership and control plane

Copied from Trino V2 (`execution/v2/control/`), not from Trino's classic announce + `/v1/task` long-polls:

- A worker opens **one long-lived HTTP/2 stream** to the coordinator (`POST /v1/cluster/control`, TLS, bearer secret from
  `--cluster-secret`). The first frame is `Hello{worker_id, instance_id, build_id, cores, memory, cache_bytes}`.
- **`build_id` must equal the coordinator's.** Fragment, spill and state encodings are private to a binary
  ([pkg/exec/spill.blood](../pkg/exec/spill.blood) `Chunk`, `Shape` from the compiled `Prog`); requiring one build avoids
  versioning them in v1. Mismatched workers are refused and listed in `system.nodes` as `refused`.
- Coordinator → worker commands are per task and sequenced: `CreateTask{seq}`, `AddSplits{seq}`, `NoMoreSplits{seq}`,
  `EndTask{seq, cancel|abort}`. Applied exactly once, in order. Worker → coordinator: `TaskStatus{applied_seq, state,
  stats}`, `Filters{…}` (runtime filters), `Done{fragments}`.
- **Heartbeat 1 s, lease 30 s.** A worker that hears nothing for a lease aborts every task of that coordinator. A coordinator
  that hears nothing marks the worker gone and fails its queries. On reconnect the worker sends its inventory of tasks and
  applied sequence numbers; the coordinator resends only what is missing (Trino V2 `Welcome`).
- `system.nodes` lists workers with state (`active`, `draining`, `gone`, `refused`), build id, and load.

Reuse: [pkg/server](../pkg/server) poller (`serve.blood`), `peer.blood`, [pkg/tls](../pkg/tls), and the h2 framing of
[pkg/flight](../pkg/flight) (`h2.blood`, `hpack.blood`), which today is server-only; a client side is new.

## Where the plan is cut

iceblood has no static physical operator tree. `lower()` ([pkg/engine/lower.blood](../pkg/engine/lower.blood)) produces
`Pipe`/`Draft`s and the adaptive drivers in `steps.blood` / `region.blood` plan and run one stage at a time, each stage an
`exec.Pipeline` ([pkg/exec/pipeline.blood](../pkg/exec/pipeline.blood)) whose result is a table in `exec.Context`.

So distribution is decided **per stage inside the adaptive loop**, not by a post-plan pass. For each stage the coordinator
chooses one of:

| Placement | When | Exchange after the stage |
|---|---|---|
| `Local` | Inputs below `distribute_min_bytes` (default 256 MB of scanned data), or a stage kind not yet distributable | none, as today |
| `Scattered` | Scan-rooted stage over many files | depends on `Finish` (below) |
| `Partitioned(k)` | Consumer of a hash exchange | none or gather |

A **fragment** is one `exec.Pipeline` (`Source` + `Step`s + `Finish`) plus its `scan.ScanSpec` and expression trees
(`exec.Ex`, [pkg/exec/expr.blood](../pkg/exec/expr.blood)), serialized with a new binary codec (`pkg/cluster/codec`). The
coordinator lowers once and ships the structure; workers don't re-plan. `plan_sql` ([pkg/engine/to_sql.blood](../pkg/engine/to_sql.blood))
stays a debugging aid: shipping SQL would make workers re-plan and lose the coordinator's runtime filters and adaptive
choices.

Tables a pipeline reads that were materialized by an earlier stage (`Source.Table`, `Step.Join.build`) are either
broadcast to the workers or hash-partitioned to them; the fragment names them by exchange id.

## Splits

A split is a set of whole data files with their deletes, the granularity at which iceblood already holds file lists after
`read_stats` ([pkg/engine/stats.blood](../pkg/engine/stats.blood) `relation()`):

```
Split { table, snapshot, files: Vec<tabular.Entry>, first_file: u64, weight: u64 }
```

- `tabular.Entry` ([pkg/tabular/files.blood](../pkg/tabular/files.blood)) carries url, partition, rows, size, bounds,
  sequence number, equality ids and deletion-vector offsets, so deletes travel with the file.
- **File numbers stay global** (`first_file`): `place_of(file, row)` ([pkg/scan/spec.blood](../pkg/scan/spec.blood))
  feeds late materialization and joins by place.
- Row-group splits of one large file are v2 (`ScanSpec.only: Vec<FileRows>` exists). Intra-worker splitting at row-group and
  page boundaries (`cuts_of_few`, units in `sched.blood`) stays as is: a split is the morsel *source* of a worker.
- **Weight** = bytes to read after pruning (Trino `SplitWeight`). A worker holds at most `max_pending_split_weight` (default
  16 standard splits per core) queued; the coordinator adds more as `TaskStatus` reports progress (credit-based, Trino V2).
- **Placement** (StarRocks `HDFSBackendSelector`): rendezvous hash of the file url over active workers, top 3 candidates;
  take the first whose assigned bytes are below 1.1 × the mean, else the least loaded. Stable placement makes the block and
  page caches ([pkg/objstore](../pkg/objstore), [pkg/pages](../pkg/pages)) hit across queries.
- **Streaming**: splits go out as manifests are decoded (StarRocks incremental scan ranges), so workers start before
  planning ends. `NoMoreSplits` closes a scan.

Vended credentials are per table and per catalog ([storage.md](storage.md)). The coordinator forwards the storage
credentials of each table with the fragment, scoped to its locations and expiring with the query; workers never hold catalog
credentials.

## Exchanges

### Transport

Push-based, from StarRocks (`exchange_sink_operator.cpp`, `sink_buffer.cpp`), not Trino's pull with tokens:

- Producer sends `Batch{exchange, partition, seq, eos, payload}` over a per-destination h2 stream. At most
  `exchange_in_flight` (default 4) unacknowledged batches per destination; the receiver acks by `seq`. Out-of-order acks are
  tracked as a high-water mark plus a set.
- **Backpressure**: a receiver whose buffer exceeds `exchange_buffer_bytes` (default 32 MB, Trino's
  `exchange.max-buffer-size`) delays its acks; a producer whose sink buffer is full blocks the pipeline (the worker parks,
  as on spill pressure).
- **Same node**: when producer and consumer are the same process (coordinator as worker 0, or a partition owned locally),
  batches pass in memory without encoding (StarRocks pass-through).
- Compression: LZ4 per batch when it saves at least a third, the rule `packed_texts.blood` already uses for spill text.

### Payload encoding

Reuse the spill encodings instead of Arrow: `Chunk`/`Seg` in [pkg/exec/spill.blood](../pkg/exec/spill.blood) are narrow
column runs with strings embedded, and `Held` keeps the same bytes in memory. Two changes make a chunk self-contained:

1. Inline every text that `Chunk.texts` points into `Held.names` (process-local lists).
2. Replace `Chunk.path` (a local spill file) with the bytes.

String ids are per worker dictionaries ([pkg/parquet/strings.blood](../pkg/parquet/strings.blood)); a receiver re-interns
texts into its own `StrTable`s, as `unite` does when worker states merge. Arrow IPC stays the client-facing format only;
there is no Arrow → `exec.Context` ingest path and the result encoding is lossy for internal types.

### Hash partitioning

`key_hashes` ([pkg/exec/spill.blood](../pkg/exec/spill.blood)) hashes string bytes with `parquet.hash_string` and `mix`
(`groups.blood`), not dictionary ids, so it is process-independent. A cross-architecture test (x86-64 AVX2 vs arm64) must
prove the SIMD and scalar paths agree before mixed-architecture clusters are allowed.

The 64 hash pieces of aggregation spill (`GROUP_PIECES`, `spill.blood:749`) are the partitioning unit: piece `p` is owned by
worker `owner[p]`, a table the coordinator fixes per query (round-robin over active workers, so up to 64 partitioned
consumers). Join partitioning uses the same piece function on the join keys (`Cut.Hash`).

## Operators

### Aggregation

Two phases, Trino `PushPartialAggregationThroughExchange` / StarRocks local+global:

1. Scattered stage: each worker aggregates its splits into its private `Part`s ([pkg/exec/worker.blood](../pkg/exec/worker.blood),
   [pkg/exec/state.blood](../pkg/exec/state.blood)), then cuts them into the 64 pieces, the encoding `Worker.save_part`
   (`spill.blood:1513`) already writes.
2. Piece `p` goes to `owner[p]`, which merges it with the existing piece merge (`read_saved` + `MergeJob{piece, share}`,
   [pkg/exec/apart.blood](../pkg/exec/apart.blood)) and finishes it.
3. Final rows are gathered to the coordinator, or feed the next stage partitioned by the grouping keys.

With fewer than `gather_max_groups` (default 32,768, the threshold below which `merge.blood` merges on the calling thread)
expected groups, step 2 is skipped and every worker sends its whole `Part` to the coordinator.

**Adaptive partial aggregation**: a worker whose partial table reduces rows by less than 20 % after 1.5 × its partial memory
switches to pass-through, sending input rows as one-row states (Trino `PartialAggregationController`: ratio 0.8; StarRocks
`AUTO` mode re-probes periodically).

`count(DISTINCT x)` is rewritten to a pre-aggregation on `(keys, x)` followed by `count` (Trino `PRE_AGGREGATE`), since
`DistinctSets` is a process-shared table.

### Joins

Distribution rule (Trino `DetermineJoinDistributionType`, size-based branch only):

1. Build side ≤ `broadcast_max_bytes` (default 100 MB) and the join isn't `RIGHT`/`FULL` → **broadcast**: the build table
   is materialized once, sent as chunks to every worker running the probe, and each worker builds its own index
   ([pkg/exec/build.blood](../pkg/exec/build.blood)).
2. Else, if the probe side is small, swap sides and broadcast.
3. Else **partitioned**: both sides hash-partitioned by the join keys into the 64 pieces; worker `owner[p]` builds and probes
   piece `p`. Swap so the build is at least 8 × smaller.

`Region` (unordered inner joins) keeps choosing join order on the coordinator from real sizes; each join it schedules is
placed by the rule above.

**Runtime filters**: workers send the min/max, a small IN-list (≤ 1,024 values) and a Bloom filter of their build keys to the
coordinator, which merges them once all builders reported and pushes the merged filter to probe-side tasks
(`ScanSpec.members`, `sieves`, `ranges`) and to the split source, which drops files whose bounds miss. The scan waits at most
`runtime_filter_wait` (default 200 ms, StarRocks waits 20 ms per probe, Trino's Iceberg connector 1 s) before starting
without it. Caps: 64 MB per filter (StarRocks `global_runtime_filter_build_max_size`).

### Sort, top-N, limit

- Top-N and `LIMIT`: each worker keeps its `Finish.Top`/`Heap`; the coordinator merges. The shared top-N bar
  (`sched.blood` dynamic threshold) is published by the coordinator as workers report their n-th value, so remote scans
  prune too.
- Full sort: workers sort their runs; the coordinator samples keys, fixes range cuts (`Cut.Range`,
  [pkg/exec/sort_runs.blood](../pkg/exec/sort_runs.blood)), workers send ranges to owners, owners merge, the coordinator
  concatenates in range order.

### Windows

v1 distributes windows with a `PARTITION BY` as a hash exchange on the partition keys followed by the existing window
operator on each owner. Windows without `PARTITION BY` run on the coordinator.

### Writes

`INSERT`/`CTAS` (Trino `TableWriterOperator` → `TableFinishOperator`): each worker runs `FileSink`s
([pkg/engine/sink.blood](../pkg/engine/sink.blood), `sinks.blood` already assigns partitions to tasks) and returns its
`Vec<iceberg.FileRecord>` ([pkg/iceberg/record.blood](../pkg/iceberg/record.blood)) in `Done`. The coordinator builds one
`ledger.Work` and commits through `commit_work` ([pkg/ledger/snapshot.blood](../pkg/ledger/snapshot.blood)), which already
rebases on conflicts. A failed query deletes the files its workers reported; files of a worker that vanished are left for
`remove_orphan_files`.

Row-level `UPDATE`/`DELETE`/`MERGE` need global row positions and stay on the coordinator in v1.

## Process-wide state that must become global or be disabled

From the code, these are shared in one process today and need a distributed form or must be turned off when a stage is
distributed:

| State | Where | v1 |
|---|---|---|
| Top-N bar | `pkg/scan/sched.blood`, `outlook.blood` | coordinator publishes the bar |
| `DistinctSets` for `count(DISTINCT)` | `pkg/exec/distinct.blood` | pre-aggregation rewrite |
| `Leading` / `BestGroups` | `pkg/exec` | off when distributed |
| `Members` built from complete inputs | `pkg/scan/spec.blood` | built from merged runtime filters |
| Speculative execution on cached metadata | `pkg/objstore/vouched.blood` | the coordinator confirms the snapshot before releasing results, as today |
| Page, block and key caches | `pkg/pages`, `pkg/objstore` | per worker; placement keeps them warm |

## Failures, memory, security

- Any task failure, lost worker or exceeded lease fails the query (Trino pipelined mode). Errors that StarRocks retries
  (`REMOTE_FILE_NOT_FOUND`-like: a file vanished after a concurrent commit, a transport error before any result row was
  sent) retry the whole query once on a fresh snapshot.
- Memory: each worker keeps its governor ([pkg/objstore/govern.blood](../pkg/objstore/govern.blood)) and spills as today.
  The coordinator enforces `query_max_memory` as the sum of worker reports and kills the largest query when the cluster is
  over (simplified Trino `ClusterMemoryManager`).
- Workers accept connections only from the coordinator and each other, over TLS with the cluster secret. Storage
  credentials arrive per fragment and are dropped when the task ends.

## Observability

`EXPLAIN ANALYZE` prints each stage with its placement, per-worker rows, bytes, time and skew (max/median). `system.tasks`
lists running tasks. Traces ([tracing.md](tracing.md)) propagate the query span to workers.

## Testing

- **Equivalence**: N worker processes on one host against [apps/s3sim](../apps/s3sim), with `distribute_min_bytes=0` so
  every stage distributes, compared with `--workers 1` and with DuckDB: adapt `tests/sql-compare/suite_ab.py` (two binaries) and run
  `tests/sql-compare`, TPC-H and TPC-DS at SF1/SF10, ClickBench.
- **Placement fuzzing**: random worker counts (1–8), random `owner[]` tables, random split sizes; answers must not change.
- **Faults**: kill a worker mid-scan, mid-exchange and mid-commit; drop and delay control frames; the query must fail cleanly
  or retry, and no snapshot must reference unreported files.
- **Interop**: tables written by distributed `INSERT` read back in Trino, Spark, PyIceberg and the DuckDB iceberg extension,
  on the Iceberg REST fixture with SeaweedFS.
- **Cross-architecture hashing**: one x86-64 and one arm64 worker; partitioned aggregation and joins must match.

## Plan

Milestones, each shippable and tested on its own:

| # | Milestone | Done when |
|---|---|---|
| M0 | Cluster foundations: modes, control stream, membership, `system.nodes`, build-id check | 4 workers join, heartbeat, survive a coordinator restart, are refused on build mismatch |
| M1 | Distributed scan + gather: split codec, fragment codec (Scan, Filter, Compute, Finish.Collect/Aggregate), push exchange, coordinator merge | `SELECT count(*), sum(x) … WHERE …` and TPC-H Q1/Q6 equal single-node on 4 workers |
| M2 | Partitioned aggregation: 64-piece exchange to owners, adaptive partial aggregation, `count(DISTINCT)` rewrite | ClickBench and TPC-H aggregations equal; high-cardinality `GROUP BY` scales with workers |
| M3 | Joins: broadcast and partitioned, global runtime filters, split pruning by filters | all 22 TPC-H queries equal at SF10 |
| M4 | Top-N, sort, limit, windows with `PARTITION BY` | TPC-DS equal at SF10 |
| M5 | Distributed `INSERT`/`CTAS` with one commit, failure cleanup | written tables read back equal in Trino, Spark, PyIceberg, DuckDB |
| M6 | Scheduling quality: rendezvous placement, split weights and credits, incremental split streaming | cache hit rate and skew reported in `EXPLAIN ANALYZE`; warm reruns hit cache on the same workers |
| M7 | Operations: query retry, cluster memory limits, TLS and secrets between nodes, `system.tasks`, traces, Kubernetes example | fault suite passes |

## Open questions

- h2 client: extend `pkg/flight`'s server-side h2 to a client, or use HTTP/1.1 from `pkg/client` with one connection per
  stream? The control plane needs full duplex, so h2.
- Does the `Prog`/`Shape` layout stay identical for the same `Pipeline` across machines with different core counts
  (register widths, worker counts in shapes)? If not, chunk encodings need an explicit schema header.
- Coordinator CPU: should the coordinator stop executing fragments above some cluster size (StarRocks never does)?
- Upstream: is the maintainer interested in this direction? The design keeps distribution behind `--coordinator` so the
  single-node path is unchanged.
