# Distributed execution: design

Status: revision 6. Layers 1 and 2 (scattered aggregates, joins with small sides and top-N over attached servers) are
implemented on febinct/iceblood `cluster/m0`;
the control-plane state (`pkg/cluster`) too. Tracking issue: febinct/iceblood#9.

iceblood runs a query in one process ([architecture.md](architecture.md#current-limitations): "There is no distributed
execution or shuffle"). This document describes how one query spreads over a coordinator and N nodes on different machines,
Trino- and StarRocks-style, while keeping the single-node engine as the unit of execution on each node.

Revision 2 followed an adversarial review against the code. Every rule below that exists because of a concrete failure is
marked with the review item it closes (`C1`–`C6` critical, `M1`–`M12` major). Revision 3 settled six design risks with
measurements and with how other engines solve them (`R1`–`R6`). Revision 4 follows a second review against the code
(`S1`–`S15`) and a complete measurement of what the planner does with intermediate tables. [Measurements](#measurements)
has the numbers and [Review log](#review-log) lists every item.

References (commits pinned):

| Engine | Commit | What we take |
|---|---|---|
| Trino | `a6bdca3c` | Fragmenting at exchanges, partial/final aggregation and its adaptive skip, `replicateNullsAndAny`, the join distribution rule, split weights, task lifecycle, the V2 control plane (sequenced commands, inventory on reconnect, leases), Iceberg commit fragments |
| StarRocks | `0613236` | Rendezvous placement of file splits for cache affinity, global runtime filters with fixed builder counts, AUTO streaming pre-aggregation, batch deploy |
| Spark | AQE (`sql/core/.../adaptive/`) | Re-planning between materialized stages from statistics, rows only through capped side channels (scalar subqueries, dynamic partition pruning); task retry from stage outputs |
| DuckDB | serialization specs (`src/include/duckdb/storage/serialization/*.json`) | A spec beside the code, generated codecs, numbered properties with defaults, versioned compatibility |
| Iceberg on Spark | `SparkDistributedDataScan` | Manifest planning on executors for large tables |
| FoundationDB | `fdbrpc/sim2.cpp`, `flow/include/flow/Buggify.h`, `fdbserver/workloads/` | Deterministic simulation of a whole cluster in one process, BUGGIFY, swizzle-clogging, workloads composed with faults, the unseed check, recovery as the normal path, Ratekeeper |
| TigerBeetle | `src/vopr.zig`, `src/testing/`, `docs/TIGER_STYLE.md` | Swarm testing, faults limited to survivable ones, safety then liveness phases, an auditor of acceptable outcomes, a canary that must fail, limits on everything, assertion density, nondeterminism injected by one place |
| iceblood | `114b4984` | Everything below the cut |

## Revision 5: upstream first, in layers

Upstream ([#1927](https://github.com/nicosuave/iceblood/issues/1927)) builds its own distributed execution and takes no
external one, and since revision 4 it has grown the parts that one needs: attached servers (#1915), plans cut into
fragments that run on them as SQL (#1926), and rows streamed to them inside a transaction (#1940, #1954). Revision 5 builds
on those instead of beside them.

### Principles

1. **Upstream first.** A fix or capability that is useful without distribution goes upstream as a small pull request before
   the fork builds on it, and the fork drops its copy once it is merged.
2. **Upstream's parts before our own.** Fragments are `plan_sql` text over `Plan.Remote`; results come back through
   `exec.Source.Remote`; rows go out through `/v1/upload` and `iceblood_upload`. The structural design below (Layer 3) is
   kept only for what those can't do.
3. **A thin fork.** Fork-only code is in files of its own (`pkg/cluster`, `pkg/engine/scatter.blood`,
   `tests/scatter`); its hooks into upstream files are few and listed in [Hooks](#hooks), so a merge knows where it can
   conflict.
4. **Merge upstream often, test after each merge**: `tests/scatter/run.py`, `blood test pkg/cluster`,
   `tests/conformance/verification.py`.
5. **Test as it runs.** A change to what a query reads is tested in `iceblood serve` with several statements in one session,
   not only with the CLI's one statement per process: a server's sessions share caches (`iceberg.Listings`), and the first
   version of upstream #1941 was right in the CLI and wrong in a server.
6. **Every fix has a test that fails without it.**
7. **Simulation first** (revision 6): a change to the distributed path is tested on a simulated cluster, from one seed that
   reproduces it, under randomized faults, against the single-node answer: [Testing and robustness](#testing-and-robustness).
8. **A limit on everything, and no silent one**: every bound has a name, a value and a reason that `EXPLAIN` shows when it
   keeps a query on one server.
9. **Follow upstream's distributed work.** Where it lands, the fork takes it and retires its own; what carries over are the
   correctness rules of the reviews below and the tests.

### Layers

| Layer | What | Built from | State |
|---|---|---|---|
| 1 | Aggregates of one table scattered over servers by its files | `Plan.Remote`, `plan_sql`, concurrent union branches | built, `tests/scatter/run.py` |
| 2 | `avg`, joins with small sides, top-N, parts of plans, splits by bytes | Layer 1, shared storage | built, same test |
| 3 | Hash exchanges between nodes, big joins, distributed writes | the structural design of revisions 2–4, below | later, or upstream's |

### Layer 1, as built

`SET scatter_servers = 'n1,n2,n3'`, each attached with `ATTACH '…' AS n1 (TYPE iceblood)` and opening the same tables (one
`--folder`, or the same catalog under the same name). In `run_statement`, after `read_stats` and parameter substitution, an
aggregate of `count`, `sum`, `min` and `max` right over a scan of a local Iceberg table (`pkg/engine/scatter.blood`):

- takes the table's data files from `TableStats.files` (only when the list is whole: no `unread`, not `partly`);
- gives server `k` of `n` the files `i` with `i % n = k`, as a slice: `to_sql` writes the scan as
  `FROM t AS q AT (VERSION => <statement's snapshot>) WHERE … AND q.filename IN (…)`;
- makes each server's partial aggregate a `Plan.Remote`, and the final aggregate one over their `UNION ALL`: counts add up,
  sums too, least and most stay so. Federation runs the branches at once.

Each server applies its files' deletes, and reads only them: a filter on `filename` drops other files before their footers
are read (upstream #1941). A commit after planning stays unseen, by the pinned snapshot. A name in `scatter_servers` that
isn't attached is an error.

With `SET scatter_metadata_files = true`, a fragment instead names each table by the metadata file the coordinator planned
with, `FROM '…/metadata/v25.metadata.json' AS q`, where that file's newest snapshot is the planned one. Nothing is pinned, and
a node that keeps what it cached (`validate_external_file_cache = 'NO_VALIDATION'`, or for 5 minutes for UUID-named files,
upstream #1830) reads it without a round trip to the store: the coordinator has just made one. Nodes must run with
`--allow-paths`; catalog tables whose storage credentials come with the table, and local tables, keep their names. Warm,
3 nodes, 15 ms store: geometric mean 1.49x to 1.83x, top-N 0.75x to 1.35x. Shapes not handled stay as they are: `avg`, `DISTINCT`, filters of aggregates, grouping sets,
decimal sums over 18 digits, aggregates not right over a scan.

`tests/scatter/run.py` starts three nodes on one warehouse with a 9-file table with deletes and an update, and checks 12
shapes three times each against one node, that the scattered ones are on all nodes with each file once and one snapshot,
that the others aren't scattered, that a later commit stays unseen, and the error for an unattached name: 45 checks.

### Layer 2, as built

Built on Layer 1's `scatter_union` (`pkg/engine/scatter.blood`): a plan run by each server over its slice, under columns of
its own, and the union of what they give.

- **Averages** split by upstream's `means_apart` into a sum and a count, merged, divided once after the final aggregate.
- **Joins with small sides, from shared storage.** The table to slice is the largest that each of its rows makes at most one
  row of the input (`sliced_once`): scanned once, through filters, projections, either side of an inner join, the left of a
  left, semi, anti or mark join, a part of a region; never in a join a region hangs, a full join, or an `ASOF` one. Every
  other table of the input is read whole by every server, at its snapshot, from the storage they share. This replaced the
  plan to upload small sides: it needs no transport and leaves the servers read-only. Uploads remain the way for small sides
  that aren't in storage: rows computed on the coordinator.
- **Top-N**: `ORDER BY … LIMIT n OFFSET m` as each server's first `n + m` rows, ordered again and cut, for `n + m` up to
  10,000. Ties on every key may resolve differently from one server, as SQL allows.
- **Parts of plans**: a plan that can't be scattered whole is searched for parts that can, each of which makes its own rows
  exactly: an aggregate subquery of a query that reads its table twice (TPC-H Q17, Q18).
- **Splits by bytes**: the largest file first, each to the server with the fewest bytes yet; no server gets more than an even
  share and one file.
- **Guards**: no `DISTINCT` or `FILTER` aggregates, grouping sets, decimal sums over 18 digits, or aggregates with pruning
  hints (`keep`, `rival`, `among`: review `S4`).

TPC-H at SF1 with a 10-file `lineitem`: all 22 queries equal one node; 13 are scattered (Q1, 3, 5, 6, 7, 8, 10, 12, 14,
17, 18, 19, 20). Q2, 11, 13, 16 and 22 read no split table; Q4, 15 and 21 read `lineitem` where slicing it would be wrong;
Q9's sum is too wide.

`tests/scatter/run.py`, three nodes, 131 checks: the Layer 1 shapes; averages in five shapes; inner, left, `EXISTS`,
`NOT EXISTS`, `IN`, `NOT IN` with and without NULLs, three tables; five top-N shapes; a skewed table; tables named alone
after `USE`; and as many shapes that must stay on one node. Each rule was broken once on purpose and the test failed:
letting a hung join hold the sliced table, giving servers `n` rows and not `n + m`, splitting by turns.

What is left for Layer 3 in TPC-H: reading a big table twice (Q21) or as the inner side of a check (Q4), which need rows
exchanged between servers.

### Hooks

Fork lines in upstream files, for merges: `pkg/engine/plan.blood` (`Statement.scatter`), `pkg/engine/kept.blood` (the
setting), `pkg/engine/session.blood` (copying the setting, opening endpoints, calling `scattered`), `pkg/engine/to_sql.blood`
(`SqlWriter.slices` and their emission in `emit_scan`). About 33 lines; `Statement.scatter_paths` holds the whole names of
tables for servers that have none of the session's `USE`.

### Upstream dependencies

| Pull request | What Layer 1 and 2 need of it | State |
|---|---|---|
| [#1924](https://github.com/nicosuave/iceblood/pull/1924) | reading tables Trino or Spark wrote on SeaweedFS | merged |
| [#1937](https://github.com/nicosuave/iceblood/pull/1937) | `filename`, `_row_id` through `iceberg_scan` | merged, with [#1974](https://github.com/nicosuave/iceblood/pull/1974) |
| [#1938](https://github.com/nicosuave/iceblood/pull/1938) | the specification's tables as tests | merged |
| [#1941](https://github.com/nicosuave/iceblood/pull/1941) | a server reading only its slice's files | merged |

## Testing and robustness

Revision 6 takes FoundationDB's and TigerBeetle's way of testing, which both build into the system rather than around it.

### What both do

- **One seed reproduces a whole cluster run.** FoundationDB runs every role as an actor on a simulated network, disk and
  clock in one process (`Sim2`); TigerBeetle's VOPR runs a cluster on one thread with time in ticks. A failure prints its
  seed, and the seed replays it exactly. Simulated time skips idle waits, so hours of failures take seconds.
- **Faults are randomized per run.** FoundationDB's BUGGIFY turns code sites into deliberate misbehavior in simulation only
  (each site on for a run with 25 % chance, firing 25 % of the times it is reached); swizzle-clogging clogs connections one by
  one and unclogs them in another order. TigerBeetle's swarm testing draws every fault rate per seed (packet loss 0–30 %,
  storage faults 0–10 %, …), so each seed is different weather.
- **Only faults the system should survive.** TigerBeetle's ClusterFaultAtlas never makes data unrecoverable, so every
  failure is a bug and none is expected.
- **Safety, then liveness.** After a budget of faults, TigerBeetle heals a random core and requires it to converge in a
  bounded time.
- **Oracles.** FoundationDB's workloads check cheap invariants (Cycle: a ring of keys stays a ring); TigerBeetle's auditor
  rebuilds the expected state and keeps, for an ambiguous request, the set of acceptable outcomes.
- **Determinism is itself checked**: FoundationDB runs a seed twice and compares a final random draw ("unseed").
- **The infrastructure is tested too**: TigerBeetle runs a canary fuzzer that must fail.
- **Volume**: FoundationDB runs tens of thousands of simulations a night (Joshua); TigerBeetle's fleet of about 1,000 cores
  soaks every release over a weekend.

### What iceblood has for it

Blood's `std.sim` is such a simulator already: a network (`SimNetStore`, `NetFaults`: resets, `EAGAIN`, short I/O,
delay and jitter, connect timeouts), a clock (`ClockCtrl.advance`) and a disk (`SimFsFaults`: `EIO` on the n-th write,
sync or read, `ENOSPC`, dropped dirty pages, sub-sector tears), all drawn from a tape whose choice `0` is the healthy path,
so a failing run **shrinks** to the fewest faults that still fail. `pkg/objstore` runs its network loop on it
(`faults_tests.blood`), the server has model tests that explore every interleaving (`fleet_model_tests.blood`), and
`apps/s3sim` is an object store with latency, tail and stall knobs.

### What the distributed layer takes

| Idea | Source | Now | Next |
|---|---|---|---|
| Differential oracle: the scattered answer equals one server's at the same snapshot | FDB, TB | `tests/scatter/run.py`, fixed shapes | random queries from a seed: aggregates, joins, top-N, `NOT IN` with NULLs |
| A rule broken on purpose must fail the tests | TB canary | by hand, once per rule | a planted bug the harness must always catch |
| Faults on real processes | TB Vortex | none | a node killed mid-query, a slow node, one node's object store failing, a commit while fragments run: exact or a typed error, never wrong, never hung |
| Simulated cluster from one seed | FDB `Sim2`, TB VOPR | `pkg/cluster` property tests | coordinator, servers and `s3sim` in one process on `std.sim`; seed and commit printed on failure |
| Swarm faults and BUGGIFY | FDB, TB | none | per-seed fault rates; sites in `scatter.blood`: one file per server, shuffled server order, tiny result batches, slow reads |
| Survivable faults only | TB | none | object store: 503, timeouts, slow and short reads, corrupt bytes caught by size or checksum; catalog: commit conflicts and ambiguous commits |
| Safety then liveness | TB | none | after K ticks of faults heal a core; every query ends, done or with a typed error, with no leaked lease or queue entry |
| Determinism check | FDB unseed | none | each seed run twice, event hashes compared |

### Architecture it confirms or adds

- **One place injects all nondeterminism** (TigerBeetle: the primary assigns timestamps). The coordinator already does:
  the snapshot is pinned with `AT (VERSION => …)`, it assigns files, and fragments refuse `random()` and time-zone
  functions. A server's answer is a function of its fragment and its files.
- **Recovery is the normal path** (FoundationDB). A failed fragment fails the query today; next, the query runs again under
  a new epoch and answers from the old one are dropped (`pkg/cluster` has the epochs).
- **Admission at the front door** (FoundationDB's Ratekeeper): servers report queue depth on heartbeats, and the
  coordinator holds new fragments while a server is over its depth.
- **A limit on everything** (TigerBeetle): named bounds with reasons. Today: `SCATTER_TOP_ROWS`, `MAX_REFUSED`,
  `MAX_EARLY`. A silent one found and closed: `plan_sql` refuses SQL over 1 MiB, and a slice's `filename IN (…)` grows with
  its files (about 200 bytes each), so past about 5,000 files per server the query ran on one server without saying why.
  Now a server's share of more than `SCATTER_NAMES_BYTES` (512 KiB of names) goes as several fragments, up to
  `SCATTER_FRAGMENTS_MAX` (256), and every rule that keeps a plan here says why in `EXPLAIN ANALYZE`
  (`scatter: an aggregate stays on this server: s.dim, the table to split, has 1 data file`).
- **Assertion density** (TigerBeetle): pair assertions on the merge (a partial result's columns and rows checked when sent
  and when merged) and negative-space ones (no fragment answers twice, no answer after a cancel, an epoch never decreases).

### Order

1. Faults on real processes in `tests/scatter`.
2. Random queries for the differential oracle.
3. The named limits, the 1 MiB one first (done: fragments split, every refusal reported), and the assertions.
4. The simulated cluster on `std.sim`: swarm faults, BUGGIFY sites, liveness phase, determinism check.
5. Running again under a new epoch; admission from heartbeats.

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

> The sections from here to [Plan](#plan) are the structural design of revisions 2–4: Layer 3, and the correctness
> rules that Layers 1 and 2 follow too.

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

Settles `R1` (no pipelining) and, with [Transport](#transport), `R5` (fault tolerance).

iceblood runs a query as stages that each end in a materialized table, and plans the next one from it. The cluster keeps
that: **a stage finishes before the stages that read it start** (blocking exchanges), as Spark and Flink batch do by
default and as Spark AQE requires. Within one `exec.Pipeline` the scan, filters, probes and partial aggregation still stream
without materializing. Pipelines that iceblood already runs side by side (`run_together`, `run_branches`, a join's build
beside its probe through `Context.beside`) are one stage and are placed together.

Each task writes its output to **spool files on its own node**, partitioned for its consumers. Consumers pull them after
the producing stage finished ([Transport](#transport)). So:

- no receiver has to exist while a producer runs, which removes the admission deadlock of push (`S3`);
- a finished stage's output survives its producer task, so a failed consumer can read it again and a failed producer can
  run again (`R5`);
- the coordinator re-plans between stages from the producers' statistics.

The price is latency on deep join pipelines and interactive top-N queries, and disk writes for every exchange. A later
option is Flink's hybrid shuffle (FLIP-235): consumers read a producer's spool while it is still being written.

## Remote tables

A scattered stage leaves its result spooled on the nodes. In the coordinator's `Context` it becomes a **remote table**: a
store kind of its own, with a summary and no rows.

```
Remote { exchange, rows, bytes, types, null_counts, bounds: Vec<(min, max)>, distinct: Vec<Hll>, layout: Spooled { tasks, partitioning } }
```

### Access contract

Rewritten after `S1`. Revision 3 classified engine calls by grepping three methods; the review found many more. Revision 4
starts from the complete list: 114 of the 251 public `Context` methods are called from `pkg/engine`, plus the exec
functions that take a whole table. Every one of them, on a remote table, does one of four things:

1. **Answers from the summary**: row counts, bytes, bounds, `is_full`, `table_row_bytes`, `type_of`, `place`.
2. **Has a distributed form** (the table below): nodes compute a mergeable result over their part, the coordinator merges.
3. **Is a table operator with a fragment kind** (below).
4. **Fails.** Every other data accessor on a remote table fails with the method's name. The stage that produced the table
   then has to be `Local`: the planner learns this at planning time from a static list of which plan shapes reach which
   accessors, and `EXPLAIN` names the call. A remote store with no rows must never answer like an empty table: `key_filter`
   over no rows returns an exact empty set and would prune everything (`S1`).

What the planner reads, measured over TPC-H and TPC-DS SF1 ([Measurements](#measurements)), and its distributed form:

| Method | Queries | Max rows | Distributed form |
|---|---:|---:|---|
| `key_filter` | 117 | 384,160 | two-phase key set ([below](#two-phase-key-sets)) |
| `key_runs` | 116 | 384,160 | union of node runs, then `merge_runs`; a node's `[]` ("no information") counts as its whole `[lo, hi]` |
| `key_ends` | 33 | 306,745 | min of mins, max of maxes |
| `few_texts` | 23 | 65,298 | union of node lists; above `most` the answer is `None`, as on one node |
| `text_count` | 18 | 65,298 | exact: after a hash exchange on the text, the sum of node counts; otherwise `Local` |
| `key_sieve`, `key_places` | 11 | 11,552 | Bloom filter of coordinator-fixed size and seed, merged by OR; places by the coordinator's shift |
| `once_each_row` | 8 | 150,000 | after a hash exchange on the column, the OR of node answers; without one, `false` (unknown), never `true` |
| `sample` | 1 | 499,071 | per-node samples of size proportional to node rows, concatenated |
| `value`, `constant`, `stored` | 3, 14, 2 | 100 | [small results](#small-results) |
| `quantiles_many`, `mad`, `comes_often`, `sampled_values`, `text_ends`, `show`, `words` | 0 | | not reached by the suites: fail by default until given a form |

Dictionary and numbering operations (`unify_texts`, `write_nests`, `note_grouped`, `alias`, `rename`, `detach_dicts`)
reorganize a process's string dictionaries and column numbers. On a remote table they act on the summary's numbering only;
`write_nests` rewrites values in place and so runs on the nodes, as part of the producing fragment. Lifecycle operations
(`load`, `hold`, `put_away`, `keep_only`, `mark`, `drop_piece`) become commands to the nodes that spool the table:
`mark`/`drop_piece` truncate `stores`, `tables` and `dicts` by index, so a remote entry is released with them.

**The contract is enforced by a test mode, not by grep** (`S1`): `loopback_remote`, a `Context` option for tests, makes the
output of every stage that placement would scatter a remote table on one machine, with tasks run in the same process. TPC-H
and TPC-DS at SF1 and SF10 and `tests/sql-compare` run in that mode and must give the same answers; any accessor without a
form fails the test with its name. A new call site upstream adds fails CI on the next merge instead of slipping through.

### Two-phase key sets

`S2`: a `KeyFilter` (`pkg/exec/table.blood:404`) is a dense bitmap relative to the table's own `lo`, a sorted `far` list,
or bounds only, and which one is chosen depends on the table's row count, `MAX_LISTED`, `MAX_SET_WORDS` and memory
(`table.blood:612`). Built per node and unioned, eight parts of a table that is dense on one node can each come out as
bounds only, and the union is inexact; join elimination (`region.blood:814`) is then silently lost.

So the coordinator fixes the shape first, from the producing stage's summary (global bounds, row count, distinct sketch),
using the same thresholds as `key_filter` does for the whole table: a bitmap with base `lo` and the word count over
`[lo, hi]`, or a `far` list, or bounds only. Nodes build exactly that shape over their part, and the coordinator ORs bitmaps,
merges lists, and falls back to bounds if a list exceeds `MAX_LISTED`. The result equals what one node would build from the
whole table. A seeded test splits random tables into 1–8 parts and compares.

### Small results

Scalars, a few cells of a top-N table, row places of winners: capped at `small_result_max_rows` (10,000) and
`small_result_max_bytes` (1 MB). The cap is checked **at planning time from estimates** (`S6`); a result that turns out
larger at run time is gathered anyway up to the query's memory, and the query fails only past that. A stage is never run
again because its result was too big.

### Table operators

Exec functions that take whole tables (`S11`), measured: `exec.sort` (118 of 121 queries, up to 319,404 rows),
`window_any` (15), `leading_rows` (3), `set_op` (1). Each gets a fragment kind of its own or stays `Local`:

| Operator | Fragment kind |
|---|---|
| `sort` with a limit | top-N per task, merged on the coordinator |
| `sort` without a limit | range-partitioned sort ([Sort](#sort-top-n-limit)) |
| `window_any` with `PARTITION BY` | hash exchange on the partition keys, the operator per owner |
| `set_op` | hash exchange on all columns, the operator per owner |
| `leading_rows`, `gather_lists`, `set_join`, `match_rows`, `pour_sorted` | `Local` in v1 |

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
- **Converters destructure every field** of the engine types they read (`let Join { kind, keys, … } = j`), so a field
  upstream adds stops the converter from compiling instead of being dropped with its default (`S10`). A fuzz test sets each
  field to a value other than its default and checks the round trip.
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
- **A planned-split entry into `pkg/scan`** (`S7`): today `scan.run(rel)` goes through `plan_bare` and `apply_deletes`,
  which would read delete manifests again on every node and rebuild per-file state. Tasks enter after planning instead, with
  the per-file state the coordinator already built (`deleted`, `keyed`, `live`, `keep`, `fars`) carried in the `SplitFile`.

## Manifest planning on large tables

`R3` (the coordinator plans every manifest) is **deferred** after `S7`: `plan_bare` turns off manifest pruning when the
scan counts rows (`pkg/scan/table.blood:782`), `starts_of` needs `seq` and `rows` of every data file for `_rowid`, delete
manifests are always decoded, and several steps need the global file list (`without_dead`, `order_limit_files`,
`set_rivals`, `count_together`, the index searches). A design for it has to keep all of these; until then manifests are
planned on the coordinator and cached per snapshot.

## Exchanges

### Transport

Rewritten after `S3` and `S5`: **pull from spool files**, as Spark reads shuffle files and Trino reads output buffers,
not push.

- A producer task writes its output as spool files on its node, one per consumer partition, in the
  [self-describing payload](#self-describing-payload) format, and reports `(task, attempt, partition → bytes, rows)` when it
  finishes.
- Consumers pull `GET /v1/spool/{query}/{exchange}/{task}/{attempt}/{partition}` from the producers' engines after the
  producing stage finished, with at most 4 requests in flight per producer and 32 MB in memory, spilling the rest.
- **Attempts, not determinism** (`S5`): task outputs are not deterministic (morsel order, float sums, adaptive
  pass-through and spilling all vary), so a retried task's output is never mixed with its first attempt's. The coordinator
  names one attempt per producer task in the consumer's command, and a consumer reads exactly that attempt.
- Spool files are deleted when the query ends, and by each node's sweeper when a query is unknown to the coordinator.
- Batches are LZ4-compressed when that saves at least a third (the `packed_texts.blood` rule).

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

**Partial aggregates are complete** (`S4`): pruning that is only right for whole groups runs at the owners, never on
task partials: `Agg.keep`, `rival` and `among`, the count floors of `Prog.decider` (`pkg/exec/count_bins.blood`,
`merge.blood`), and `CountBuckets.shared`, which counts across one process. A group whose count on one node is below a floor
can be above it in total.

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

A partitioned join with `notes` marks the build rows it matched in each owner's build index; the pipeline that reads the
unmatched ones (`Source.Missed`) runs on those same owners, one task per owner (`S8`).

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
| Sequences (`Shelf`, `Context.lend`/`lent`) | `pkg/exec/counts.blood` | a stage that calls `nextval` stays `Local` (`S9`); later the coordinator leases ranges |
| `BestGroups`, which `heavy_keys` reads | `pkg/exec`, `pkg/engine/heavy_keys.blood:897` | off when scattered, so `heavy_keys` stays `Local` |
| Partial-aggregate pruning (`Agg.keep`/`rival`/`among`, count floors, `CountBuckets.shared`) | `pkg/exec` | owners only (`S4`) |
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
- A read-only query is retried once, on a fresh snapshot, when a file vanished after a concurrent commit or a transport error
  happened before any row reached the client (StarRocks `ExecuteExceptionHandler`). Writes retry only as
  [above](#writes).
- Later (`R5`): a failed task runs again as a new attempt on another node; a consumer that can't fetch a producer's spool
  asks the coordinator, which runs that producer task again and names the new attempt (Spark `FetchFailed`). Long queries
  can spool to object storage instead of local disk, as Trino's exchange manager does.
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
| M1 | Scattered scans with gather: placement rules, `.Listed` planning, splits with deletes, row starts and per-file state through a planned-split entry, the fragment spec, generator and converter, remote tables with the access contract, the `loopback_remote` test mode, spool files and pull, task admission on nodes | scans, filters, projections, `_rowid`, tables with all three delete kinds, and TPC-H Q1/Q6 equal single node on 4 nodes; `loopback_remote` passes TPC-H, TPC-DS and sql-compare for the supported shapes |
| M2 | Partitioned aggregation: 512 buckets, owner merge, adaptive partial aggregation, grouping sets, distinct-aggregate rewrite | ClickBench and TPC-H aggregations equal; high-cardinality `GROUP BY` scales with nodes |
| M3 | Joins: kind table, replicate nulls and any, broadcast and partitioned, `Missed` on the build owners, two-phase key sets, key runs, Bloom sieves, exact filters for eliminated joins | 22 TPC-H queries equal at SF10; the targeted join tests and the key-set split test pass |
| M4 | Top-N, sort, limit, windows with `PARTITION BY` | TPC-DS equal at SF10 |
| M5 | Writes: partition exchange before sinks, one commit, query-id idempotency, `Unsure` handling, cleanup | interop reads equal; fault tests show no duplicate or corrupt commits |
| M6 | Scheduling: rendezvous placement with delete grouping, split weights and credits, row-group splits, skew reports | warm reruns hit cache on the same nodes; skew reported |
| M7 | Operations: query retry, cluster memory limit, credential proxying and STS sessions, traces, Kubernetes example; then task attempts from spool files | fault suite passes; a node killed mid-query costs its tasks, not the query |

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

**Everything the planner does with intermediate tables (`S1`)**: a note before each of 324 engine call sites to
`Context` methods other than plain statistics and to exec table operators. 258 compiled, 208 survived the borrow checker,
66 sat inside expressions and weren't probed. Over the same 121 queries, 66 sites fired:

| Kind | Methods that fired (queries) |
|---|---|
| Data reads | `key_filter` (117), `key_runs` (116), `key_ends` (33), `few_texts` (23), `text_count` (18), `constant` (14), `key_sieve`/`key_places` (11), `once_each_row` (8), `value` (3), `stored` (2), `sample` (1) |
| Table operators | `sort` (118), `window_any` (15), `leading_rows` (3), `set_op` (1) |
| Dictionaries and numbering | `alias` (120), `note_grouped` (120), `write_nests` (118), `unify_texts` (113), `rename` (95) |
| Lifecycle and statistics | `is_full` (117), `hold`/`table_row_bytes` (92), `load` (2), `files_of` (2), `type_of` (5), `place` (13), `windows_spill`/`share_of` (13) |
| Sequences | `lend` (121, with no rows) |

Largest table at a data read: 499,071 rows (`sample`); at a table operator: 505,037 (`leading_rows`). 142 measured sites
never fired and 116 call sites weren't measured; the `loopback_remote` test mode covers them.

The first measurement above probed only `key_filter`, `key_runs` and `value`, and its conclusion that the planner reads
nothing else was wrong.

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
| R1 | Stages don't pipeline into each other | [Stage model](#stage-model) |
| R2 | The planner may need rows of large intermediate tables | [Remote tables](#remote-tables), [Measurements](#measurements) |
| R3 | The coordinator plans every manifest | [Manifest planning on large tables](#manifest-planning-on-large-tables) |
| R4 | The fragment codec has to follow the engine's types | [The fragment codec](#the-fragment-codec), [Measurements](#measurements) |
| R5 | Losing a node fails the query | [Failures and memory](#failures-and-memory), [Stage model](#stage-model) |
| R6 | All nodes on one build | [Control plane](#cluster-membership-and-control-plane) |
| S1 | The remote-table classification missed most data reads; an unadapted accessor answers like an empty table | [Access contract](#access-contract) |
| S2 | Key filters built per node don't merge exactly | [Two-phase key sets](#two-phase-key-sets) |
| S3 | Push exchanges deadlock on task admission | [Stage model](#stage-model), [Transport](#transport) |
| S4 | Pruning hints on partial aggregates drop groups | [Aggregation](#aggregation), [Process-wide state](#process-wide-state) |
| S5 | Retry relied on deterministic task outputs | [Transport](#transport), [Failures](#failures-and-memory) |
| S6 | Small-result caps known only after the stage ran | [Small results](#small-results) |
| S7 | Splits go back through `plan_bare`; distributed manifest planning breaks `_rowid` | [Splits](#splits), [Manifest planning](#manifest-planning-on-large-tables) |
| S8 | `Source.Missed` needs the build owners | [Joins](#joins) |
| S9 | Sequences are per process | [Process-wide state](#process-wide-state) |
| S10 | Converters drop new fields with defaults | [The fragment codec](#the-fragment-codec) |
| S11 | Table operators have no fragment form | [Table operators](#table-operators) |
