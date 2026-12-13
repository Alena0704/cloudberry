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
INSERT INTO stage VALUES (10001, 4), (10002, 5);
INSERT INTO stage SELECT id + 10002, k FROM stage WHERE id <= 100;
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

## Scope and limitations

Creation supports only TEMP CTAS. No WITH NO DATA, ON COMMIT variants or CTAS AS
EXECUTE. EXPLAIN ANALYZE CTAS/INSERT is rejected; plain EXPLAIN is supported. Catalog DDL,
UPDATE, DELETE, COPY and ANALYZE are rejected; views and rules cannot
reference the result. CREATE, INSERT and DROP support SAVEPOINT, ROLLBACK TO
and PL/pgSQL EXCEPTION blocks.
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
Long transactions
retain xmin. CREATE and DROP invalidate session plans to preserve name
resolution; INSERT invalidates only plans depending on the changed result.

## Verification

`catalogless_temp`, `catalogless_security`, `catalogless_insert`,
`catalogless_subxact` and `catalogless_workfiles` are registered in
`src/test/regress/greenplum_schedule`. They cover catalog absence, joins,
correlated and LATERAL queries, all three distributions, whole-row reads,
prepared reads, cursors, recreate, transaction lifetime, detached TOAST,
owner/TEMP/security-restricted checks and alias/scope diagnostics.
Subtransaction coverage includes CREATE/INSERT/DROP rollback, nested RELEASE,
PL/pgSQL exceptions, partial distributed writes, cursor lifetime and more than
1,024 batches. Resource tests verify that completed batches share one workfile
set, all file and byte limits remain enforced, failed writes release their
charges, and RELEASE to the top level immediately cleans up a hidden DROP.

## Append-only INSERT

`INSERT ... VALUES`, `INSERT ... SELECT`, read-only WITH queries, explicit
column lists, omitted columns, DEFAULT VALUES and prepared INSERTs are
supported. Values use INSERT assignment coercions, including typmods;
omitted columns and DEFAULT produce NULL because CTAS defines no defaults.
The command tag, affected row count and PL/pgSQL FOUND/ROW_COUNT are those
of INSERT, including zero-row inserts. An analyzed `TempResultInsertStmt`
represents INSERT explicitly; execution reuses the CTAS receiver internally.
INSERT does not fire DDL event triggers.

Each statement writes a new immutable shared tuplestore using the target's
original distribution policy. This is append-only behavior over tuplestores,
not the catalog-backed AO/AOCO table access method. The QD publishes the new
batch only after every writer has finished and frozen its file. Readers carry
the virtual table ID and a fixed count of published batches, `0..nbatches-1`.
The scan plan's batch metadata has constant size regardless of the number of
INSERTs. This makes self-insert finite and keeps an already-open cursor's view
stable. Publication increases the result's version. `PlannedStmt` records
`(vid, version)` dependencies; cached-plan validation rebuilds a plan only when
one of its results changed. Unrelated cached plans remain reusable.
These dependencies are used only by the coordinator's plan cache and are
deliberately omitted from fast dispatch serialization.
Active executors pin their referenced results on the QD, including scans in
remote reader gangs and batches not yet opened. DROP is rejected while a query
or cursor still uses the result. Closing a cursor or cleaning up a failed query
releases its references. Distributed DROP carries the identities resolved by
the QD, so segments outside a result's distribution policy skip that target.
At most 1,000,000 batches (including the initial CTAS and empty inserts) are
allowed per result. Each command still creates a file per participating writer;
multi-row batches avoid excessive file overhead. The limit error includes this
guidance. The writer verifies the assigned sequence against its local published
prefix before opening a file, rejecting a mismatch rather than overwriting a
published batch. CREATE and DROP continue to invalidate session plans because they can
change name resolution.

## Subtransactions

The registry is keyed by virtual ID, with dropped entries hidden from name
lookup. A DROP and a new CREATE of the same name can therefore coexist until
rollback decides which identity remains visible. On first modification at a
subtransaction level, the registry records the published batch count, row count
and visibility. An aborted append removes both completed tail batches and an
unfinished writer batch. An aborted CREATE removes its entry; an aborted DROP
restores it. RELEASE transfers the earliest saved state to the parent.
When RELEASE reaches the top transaction, a hidden DROP is no longer restorable
and its files, retained charges and registry entry are freed immediately.
Writer QEs use the same subtransaction callbacks as the coordinator.

Deletion in release and abort callbacks tolerates missing components and logs
other unlink failures without raising a new ERROR during rollback. It attempts
every known component, including those after a missing one. If the operating
system refuses deletion, cleanup is best effort and the logged files may need
manual removal; no physical-deletion guarantee is possible in that case.
The generic workfile transaction callback expects owners to have released all
retained files. An unexpected remainder produces a WARNING and keeps its charge;
the shared ShareInputScan fileset does not itself delete files at transaction end.

Rollback increases the version rather than restoring an old version. A cached
plan from an aborted state cannot become valid again when batch numbers are
reused. Name changes also invalidate parsed queries. An outer cursor retains its
original batch prefix; its reader lifetime follows the executor, even if its
first FETCH occurs inside a savepoint that is later rolled back.

`TempResultScan`, `TempResultScanState`, `TempResultDependency` and
`TempResultInsertStmt` use explicit NodeTag values 585 through 588, extending the
tag range of base `856a5ca4490` without renumbering existing nodes. These values
must be checked for conflicts when rebasing. Added RTE, IntoClause, PlannedStmt
and DROP dispatch fields require the coordinator and segments to use the same
build.

PL/pgSQL may insert directly on the QD, including cached and dynamic SQL.
A source function that itself reads distributed tables must use Cloudberry's
`EXECUTE ON INITPLAN` and be called as a function scan, for example:

```sql
BEGIN;
CREATE TEMP TABLE nested_result WITH (catalogless) AS
SELECT g AS id FROM generate_series(1,2) g DISTRIBUTED BY (id);
CREATE FUNCTION nested_count() RETURNS SETOF int AS $$
BEGIN
  RETURN NEXT (SELECT count(*)::int FROM nested_result);
END;
$$ LANGUAGE plpgsql VOLATILE EXECUTE ON INITPLAN;
INSERT INTO nested_result SELECT * FROM nested_count();
SELECT array_agg(id ORDER BY id) FROM nested_result; -- {1,2,2}
ROLLBACK;
```

`EXECUTE ON COORDINATOR` below a Motion runs on a separate entry QE, not the
session's QD. It cannot resolve the QD's catalogless registry or dispatch the
nested distributed read; use INITPLAN as above. Recursive writes or DROP of
the target during a running INSERT are rejected. RETURNING, ON CONFLICT,
OVERRIDING, column indirection and data-modifying CTEs remain unsupported.

`catalogless_insert` covers these semantics, including comparison with an
ordinary temp table, post-INSERT correlated counts, all distribution policies,
TOAST ownership, prepared reads/inserts, cursor visibility, SPI row counts,
unknown parameter inference, recursive-write rejection, event triggers and
fallback with optimizer enabled. The lifecycle harness additionally checks
session isolation and removal of backing files after commit, a partial-write
error, cancellation, client disconnect and backend termination.

## Follow-up work

ANALYZE with in-memory column statistics is the next separate feature. Current
costing still uses row counts and default selectivities. Session lifetime across
COMMIT and native ORCA metadata support also remain separate work: session
lifetime needs storage cleanup independent of a particular writer gang, and
ORCA needs a metadata identity/provider for objects without relation OIDs.
