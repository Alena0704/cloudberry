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
identity. Writers keep the frozen store until transaction cleanup; reader
handles close at scan end. File resource ownership is the top transaction,
so statement cleanup does not destroy the result. Shared stores participate
in Cloudberry's workfile accounting. Transaction and process cleanup release
files through the existing tuplestore/SharedFileSet infrastructure.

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
reference the result. Creation and DROP inside a savepoint/subtransaction
are rejected; reading an existing result in a subtransaction is supported.
There are no per-object GRANTs, indexes, persistent statistics, recovery or
session lifetime across COMMIT. `psql \d` and pg_dump cannot see the result.
At most 1024 results may exist in a transaction. Long transactions retain
xmin. CREATE/DROP invalidate the session's cached plans conservatively.

## Verification

`catalogless_temp` and `catalogless_security` are registered in
`src/test/regress/greenplum_schedule`. They cover catalog absence, joins,
correlated and LATERAL queries, all three distributions, whole-row reads,
prepared reads, cursors, recreate, transaction lifetime, detached TOAST,
owner/TEMP/security-restricted checks and alias/scope diagnostics.
