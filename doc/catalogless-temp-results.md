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

One new server hook, `transform_stmt_hook`, runs once per statement level,
including nested statements. The extension delegates ordinary analysis to
the previous hook or `standard_transformStmt`. Only statements whose sources
include a candidate name need a copy of the raw tree for FROM rewriting.
The original tree stays available for plan revalidation. Visible CTEs and
ephemeral named relations take precedence over unqualified names. A qualified
`pg_temp.stage` or the session's actual temporary schema name can be used
in FROM. Use `stage.id` or an alias for columns.
Three-part column names such as `pg_temp.stage.id` are unsupported. When
combining `stage` and `public.stage`, give them distinct aliases. Error hints
for hidden aliases can differ from heap tables.

The session registry keeps separate hash tables for identities and names.
A name points to the visible identity. DROP under a savepoint hides that
identity and keeps its name slot for undo. A new result can reuse the name.
Rollback restores the earlier binding without allocating a new slot.

The extension caches both the marker function OID and its absence. Changes
to the marker or its schema invalidate the cache. Without a marker, query
inspection skips the expression tree. This internal lookup does not require
access to the marker schema. Normal SQL privilege checks still apply.
In particular, resolving an explicit schema with
`LookupExplicitNamespace(..., true)` tolerates a missing schema but still
raises an error if the user lacks USAGE.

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

The utility hook checks destructive commands and the actual creation
namespace for collisions, including when pg_temp leads the search path.
Statement analysis rejects references inside stored definitions, including
direct marker calls in rules and policies. A lock on a subquery that
includes a catalogless source is rejected. An explicit FOR UPDATE OF can
still target a separate ordinary table. For export, use
`COPY (SELECT * FROM stage) TO STDOUT`. Direct `COPY stage` requires a
catalog relation and is rejected. Catalog lookup is unchanged. For example,
`to_regclass('stage')` returns the OID of a visible catalog relation with that
name, or NULL if none exists. A catalogless result has no OID.

## Storage and rollback

Each participating segment keeps one random-access BufFile and a pinned
workfile set per result. The writer has a private resource owner under
TopTransactionResourceOwner. Rows have a length and a flattened MinimalTuple
body without leading alignment padding. A version word starts the stream.
A zero length ends each command, including an empty append. A large logical
file spans physical components of up to 1 GiB. Normal workfile limits and
temp_file_limit apply.

### Sharing a published prefix

The documented contract of `BufFileOpenFileSet` in `buffile.c` requires the
creator to close or export the file before a reader opens it. This extension
uses `BufFileSuspend` and keeps the writer available for later appends.
**This use is outside the documented sharing contract.** It depends on the
following properties of this Cloudberry version.

- There is one writer per result on each participating segment. It writes
  the end marker and calls `BufFileSuspend` to flush buffered bytes and
  release the buffer. The coordinator publishes the next command count
  only after successful execution on the participating segments.
- Each reader opens a separate handle with `O_RDONLY`. ExecutorStart saves
  the published count in a private plan copy before dispatch. Readers stop
  at that many end markers, even if a buffer contains later bytes. A cursor
  and a self-insert keep their original count. Byte offsets are local to
  each segment.
- Resume rewinds the writer. It seeks to the saved local end before writing,
  leaving every previously published byte intact. On rollback the writer
  truncates only the discarded suffix. Cursors created in the aborted
  subtransaction are discarded. Older cursors can still read their prefix.
  DROP rejects active readers and defers deletion while rollback is possible.

These properties need rechecking if buffering, component discovery or cursor
lifetime changes. Reusing the cached plan can leave cost estimates stale.

### Storage errors

Savepoint undo restores each local end, command count and row count. A failed
append is truncated before suspending the writer. After a truncate or resume
failure, that segment rejects new appends with SQLSTATE 55000. Drop and
recreate the result to resume writing. A partially truncated BufFile may
contain stale descriptor numbers. Cleanup releases the files still registered
to that writer's resource owner and removes components by name. Persistent
filesystem errors can leave orphaned components.

## Server changes and limits

The parser hook is declared in analyze.h and called in analyze.c.
The MPP plan mutator in cdbplan.c copies CustomScan children and private
data. In fd.c, FileWrite releases unused workfile reservations immediately
after a short or failed write. A successful shrink in FileTruncate releases
the discarded bytes. The module uses existing file interfaces and standard
SPI behavior.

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
