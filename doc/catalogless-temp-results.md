<!--
Licensed to the Apache Software Foundation (ASF) under one or more
contributor license agreements.  See the NOTICE file distributed with
this work for additional information regarding copyright ownership.
The ASF licenses this file to You under the Apache License, Version 2.0
(the "License"); you may not use this file except in compliance with
the License.  You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Catalogless temporary results in Apache Cloudberry

Port of [open-gpdb/gpdb PR #429](https://github.com/open-gpdb/gpdb/pull/429)
(source head `cd8687966a42ae730d299e52bb841dbdeba40da5`)
onto Cloudberry main (`856a5ca4490`). This is an experimental feature.

A superuser must first enable creation with `SET gp_enable_catalogless_temp = on`.
The setting is off by default and is listed under developer options. Each
creation additionally requires the explicit `WITH (catalogless)` clause.

```sql
SET gp_enable_catalogless_temp = on;
BEGIN;
CREATE TEMP TABLE stage WITH (catalogless) AS
SELECT g AS id, g % 13 AS k FROM generate_series(1,10000) g
DISTRIBUTED BY (id);
SELECT k, count(*) FROM stage GROUP BY k ORDER BY k;
COMMIT;
```

The result creates no relation, attribute, type or dependency catalog rows.
Repeated CREATE/DROP therefore avoids the per-result catalog writes and dead
catalog tuples left by ordinary temporary tables. This reduces catalog growth
and the associated heap/index cleanup workload for VACUUM on the coordinator
and segments. It also removes a source of metadata-maintenance CPU and I/O in
pipelines with many short-lived stages. The avoided catalog footprint was
measured; VACUUM runtime, frequency and long-term bloat reduction were not.
Routine VACUUM for persistent tables and remaining catalog activity is still
needed.

A session registry stores a virtual identity, owner, tuple descriptor,
distribution policy and row count. The table exists only until the end of
its top-level transaction. In autocommit it disappears immediately after CTAS.

## Cloudberry implementation

Cloudberry uses PostgreSQL 16 tuplestores, rather than Open GPDB's older
NTupleStore/MemTuple implementation. The port uses shared tuplestores in the
ShareInputScan SharedFileSet, with names containing the session and virtual
identity and zero-based batch sequence (`CTMPRES_<session>_<vid>_<seq>`).
Each writer closes its tuplestore, buffer and virtual file descriptors after
freezing a batch. One pinned workfile set per table accounts for all its batches
on that writer; the registry retains only a small file-charge record per batch.
Closing the writer preserves both workfile accounting and `temp_file_limit`
charges until the named files are deleted. File-count and per-query byte limits
accumulate across the table's retained batches, attributed to the command that
created its workfile set. The per-segment disk limit includes all sessions.
These resource limits can be reached before the explicit batch-count bound.

An unfinished writer belongs to the current transaction resource owner and a
dedicated memory context, so a failed creation is cleaned up at savepoint abort.
Discarding a failed writer does not retry a failed flush. Published files are
deleted by name on DROP or rollback, and their charges are released together.
Reader handles close at scan end or executor-context cleanup, including errors.
Their VFDs belong to the top transaction so an outer cursor can survive rollback
of its first FETCH. Transaction and process cleanup release remaining files.

`RTE_TEMPRESULT` and `TempResultScan` carry column metadata without catalog
lookups. Hash, random and replicated policies determine the MPP locus.
The planner uses the recorded row count with per-segment cost adjustment,
but there are no column statistics. Queries use the PostgreSQL planner;
ORCA falls back. Direct dispatch and parallel workers are disabled for the
new scan. Native generated node support and fast dispatch serialization
include its fields.

TOAST values are flattened when written so the result remains valid after
its source is truncated or dropped. Names obey `pg_temp` and `search_path`.
The creator's privileges are checked on name lookup and execution; creation
checks the database TEMP privilege and security-restricted operation state.

## Review findings from catalogless_review_v2

- Correlated subqueries: Cloudberry has a different subplan implementation.
  The port uses its normal parameterized scan path and is checked against an
  ordinary temporary heap for correlated and LATERAL counts across segments.
- Type lifetime: reject user-defined types, composites, record values,
  collations and distribution operator classes. No hidden dependency rows
  are created. Supporting these later requires an explicit lifetime design.
- CTAS validation: check final column names/types, reject unknown storage
  options and unsupported USING/TABLESPACE clauses before writing data.
- TEMP ACL and SET ROLE: preserve the upstream privilege fixes and test both
  direct access and prepared reads after changing role.
- Cloudberry port: handle a scan without a projection slot when ending or
  rescanning it, and reject both named and unqualified row locking clauses.

Active executors pin their referenced results on the QD, including scans in
remote reader gangs and stores not yet opened. DROP is rejected while a query
or cursor still uses the result. Closing a cursor or cleaning up a failed query
releases its references. Distributed DROP carries the identities resolved by
the QD, so segments outside a result's distribution policy skip that target.

`TempResultScan` and `TempResultScanState` use explicit NodeTag values 585 and
586, extending the tag range of base `856a5ca4490` without renumbering existing
nodes. These values must be checked for conflicts when rebasing. This does not
make mixed-version execution safe: the added RTE, IntoClause, and DROP dispatch
fields require the coordinator and segments to use the same build.

## Scope and limitations

Only TEMP CTAS is supported. No WITH NO DATA, ON COMMIT variants, CTAS AS
EXECUTE, or EXPLAIN ANALYZE CTAS. A normal EXPLAIN is supported. Catalog DDL,
UPDATE, DELETE, INSERT, COPY and ANALYZE are rejected; views and rules cannot
reference the result. CREATE and DROP support savepoints and PL/pgSQL EXCEPTION.
The append receiver supports subtransaction rollback; SQL INSERT follows in
the next commit.
There are no per-object GRANTs, indexes, persistent statistics, recovery or
session lifetime across COMMIT. `psql \d` and pg_dump cannot see the result.
At most 1024 registered identities may exist in a transaction, including
results hidden by a DROP that can still be rolled back. Long transactions
can therefore retain up to 1024 workfile-set entries per writer. These entries
come from the segment-wide `gp_workfile_max_entries` pool (8192 by default),
which is also used by unrelated spilling queries. Eight sessions retaining
1024 tables each can exhaust that pool; other spill activity can reach it
sooner. Closing batch writers removes the per-batch amplification but does not
reserve pool capacity for other sessions. Drop unneeded results promptly and
avoid retaining many intermediate tables concurrently.
Long transactions retain
xmin. CREATE/DROP invalidate the session's cached plans conservatively.

## Verification

`catalogless_temp` and `catalogless_security` are registered in
`src/test/regress/greenplum_schedule`. They cover catalog absence, joins,
correlated and LATERAL queries, all three distributions, whole-row reads,
prepared reads, cursors, recreate, transaction lifetime, detached TOAST,
owner/TEMP/security-restricted checks and alias/scope diagnostics.

## Versioned batches and subtransactions

Scans carry a virtual ID and the count of published batches, a fixed-size prefix
from zero to `nbatches - 1`. File names contain session ID, virtual ID and batch
sequence. Publication advances a version; cached plans record `(vid, version)`
dependencies so a write only replans readers of that result. CREATE and DROP
continue to invalidate parsed queries for name resolution.

The registry is keyed by virtual ID. Each subtransaction lazily saves the first
batch count, row count and visibility it modifies. Abort deletes new identities
and appended files and restores dropped identities; RELEASE transfers the
oldest state to the parent. Version numbers increase on rollback too. Reader
cleanup follows executor lifetime, so first FETCH inside an aborted savepoint
does not invalidate a cursor created outside it. Writer QEs use the same
callbacks. Once RELEASE reaches the top transaction, a hidden DROP is freed
immediately. The writer validates its sequence before creating a file, preventing
an inconsistent prefix from overwriting an existing batch. Plan dependencies
are QD-only and intentionally omitted from fast dispatch serialization.
The batch bound is 1,000,000; normal resource limits can be reached sooner.
A command still creates a file per writer, but closes its writer after freeze.

Deletion in release and abort callbacks tolerates missing components and logs
other unlink failures without raising a new ERROR during rollback. It attempts
every known component, including those after a missing one. If the operating
system refuses deletion, cleanup is best effort and the logged files may need
manual removal; no physical-deletion guarantee is possible in that case.
The generic workfile transaction callback expects owners to have released all
retained files. An unexpected remainder produces a WARNING and keeps its charge;
the shared ShareInputScan fileset does not itself delete files at transaction end.

`TempResultDependency` uses NodeTag 587. NodeTags and wire fields must match on
all nodes. ANALYZE with in-memory statistics remains separate follow-up work.
