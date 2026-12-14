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

# Catalogless temporary results as a Cloudberry extension

`gpcontrib/catalogless` provides transaction-local intermediate results using
ordinary table-reference syntax. The idea originates in
[Open GPDB PR #429](https://github.com/open-gpdb/gpdb/pull/429), source revision
`cd8687966a42ae730d299e52bb841dbdeba40da5`. This implementation targets Cloudberry
base `856a5ca4490` and uses shared buffered files.

## Enabling the extension

Build and install the patched server and module on the coordinator and every
segment. `gpcontrib/Makefile` includes the module in normal builds. It can also
be built with `make -C gpcontrib/catalogless` in a configured source tree.
The extension requires the new server hook in this patch. It cannot be
loaded into an unmodified Cloudberry installation.

Add `catalogless` to `shared_preload_libraries` on all nodes, preserving the
other configured libraries, and restart the cluster. Then install its SQL
objects in each database where it will be used.

```sql
CREATE EXTENSION catalogless;
SET catalogless.enable = on; -- superuser opt-in, off by default
BEGIN;
CREATE TEMP TABLE stage WITH (catalogless) AS
SELECT g AS id, g % 13 AS k FROM generate_series(1,10000) g
DISTRIBUTED BY (id);
INSERT INTO stage VALUES (10001, 4), (10002, 5);
INSERT INTO stage SELECT id + 10002, k FROM stage WHERE id <= 100;
SELECT k, count(*) FROM stage GROUP BY k ORDER BY k;
COMMIT;
```

The table disappears at the end of the top-level transaction. In autocommit it
therefore disappears immediately after CTAS. `WITH (catalogless=false)` follows
the ordinary TEMP path. Disabling creation does not hide existing results.

## Catalog and VACUUM workload

A catalogless result adds no per-result relation, attribute, type or dependency
rows on either the coordinator or segments. Repeated creation and removal
therefore avoids the catalog writes and dead catalog tuples produced by ordinary
TEMP tables. This removes a source of catalog growth, catalog heap/index cleanup,
and metadata-maintenance CPU and I/O in pipelines with many short-lived stages.
It reduces the catalog work that makes frequent VACUUM necessary and expensive.

Extension installation and first-use temporary-namespace initialization still
create their normal catalog objects. This feature does not remove existing
catalog bloat or the need to vacuum other catalog and table activity. Avoided
catalog entries are tested; VACUUM runtime and long-term bloat are not measured.

## Statement analysis and execution

One new server hook, `transform_stmt_hook`, runs at the start of statement
analysis, including nested statements. On the coordinator the extension
rewrites FROM items in a copy of the raw statement and re-enters analysis.
It checks visible CTEs and ephemeral named relations first. A qualified
`pg_temp.stage` can be used in FROM. Use `stage.id` or an alias for columns.
Three-part column names such as `pg_temp.stage.id` are unsupported. When
combining `stage` and `public.stage`, give them distinct aliases. Error hints
for hidden aliases can differ from heap tables.

The replacement RangeFunction carries a session identifier for the result
and its column definitions. The path hook supplies a CataloglessRead CustomScan
with the saved distribution policy. Queries using these scans and writes run
with the PostgreSQL planner even when the session uses ORCA. The executor
checks the identity and role again before dispatch. CREATE and DROP reset the
plan cache so reanalysis starts from the original SQL tree.

INSERT uses a CreateTableAsStmt with an internal analyzed option. This keeps
the source query visible to dependency tracking, locking and resource queues.
The extension handles SQL PREPARE and intercepts the write before ordinary DDL
execution. EXPLAIN shows the source plan. EXPLAIN ANALYZE for a write is
rejected. The source of a prepared INSERT is planned at each execution.

A client receives `INSERT 0 n`. Inside SPI the extension completes the CTAS
with the SELECT tag so `GET DIAGNOSTICS n = ROW_COUNT` reports the number of
rows. **FOUND keeps its previous value**, including for an empty INSERT.
Use ROW_COUNT in PL/pgSQL. In the extended protocol, logging can classify
the analyzed command as DDL.

The utility hook checks destructive commands against the active names and
rejects references inside stored definitions, including rules, policies,
views and SQL function bodies. Catalog lookup is unchanged. For example,
`to_regclass('stage')` returns the OID of a visible catalog relation with that
name, or NULL if none exists. A catalogless result has no OID.

## Storage and rollback

Each participating writer keeps one random-access BufFile and a pinned
workfile set per result under TopTransactionResourceOwner. Rows have a
length and flattened MinimalTuple body without alignment padding before
the body. A version word starts the stream. A zero length ends each command,
including an empty append. A large logical file spans physical components
of up to 1 GiB. Normal workfile limits and temp_file_limit apply.

BufFileSuspend flushes each append and frees the buffer. Resume rewinds,
so the writer explicitly seeks to its saved local end. The coordinator
publishes the generation only after success. Each reader opens the file
read-only and stops at that generation's marker. Local byte offsets differ
across segments. ExecutorStart refreshes the generation in a private plan
copy before dispatch, leaving cached plans untouched. Already-open cursors
and self-inserts keep their original prefix. Cost estimates can go stale.

Savepoint undo restores the local file position, generation and row count.
A failed append is truncated before suspending the writer. On a truncation
failure the writer is disabled for subsequent appends. DROP is deferred
while a savepoint can undo it and rejected for active readers. The writer
closes and deletes all components at final release. Filesystem failures can
leave orphaned components. Test the shared fileset cleanup policy for your
deployment.

## Server changes and limits

The parser hook is declared in analyze.h and called in analyze.c. Two
independent fixes copy CustomScan children and private data in cdbplan.c
and reconcile workfile bytes after successful FileTruncate in fd.c.
The module uses the existing file interfaces and standard SPI behavior.

The registry accepts up to 1,024 entries per transaction, including hidden
drops. Eight sessions at this bound could exhaust a segment's default pool
of 8,192 workfile sets. The stream has a signed 32-bit generation limit.

Use built-in non-composite columns, built-in collations and distribution
operator classes. UPDATE, DELETE and MERGE targets, indexes, statistics,
row locking, RETURNING, ON CONFLICT, data-modifying CTEs in an append,
WITH NO DATA, ON COMMIT options and CTAS AS EXECUTE are unsupported.

## Focused regression tests

The extension Makefile lists `catalogless_temp`, `catalogless_security`,
`catalogless_insert`, `catalogless_subxact`, `catalogless_workfiles`, and
`catalogless_extension`. Run `make -C gpcontrib/catalogless installcheck` against
a cluster with the preload configuration. The regression driver installs the
extension in its test database. Put the matching server's `bin` directory on
PATH and install the usual `gp_inject_fault` regression module. Install
`gp_debug_numsegments` for the CTAS regression that checks a result
distributed to fewer than all segments.
The VM validation also runs the existing server `workfile_limits` test and
separate cancellation, cleanup-fault, lifecycle and resource-accounting probes.
These checks do not replace the full project test suite.
