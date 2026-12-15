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

`gpcontrib/catalogless` provides session-local intermediate results using
ordinary table-reference syntax. The idea originates in
[Open GPDB PR #429](https://github.com/open-gpdb/gpdb/pull/429), source revision
`cd8687966a42ae730d299e52bb841dbdeba40da5`. This implementation targets Cloudberry
base `05669411667`.

The [extension README](../gpcontrib/catalogless/README.md) defines the
installation and upgrade procedure, SQL lifetime rules and workfile limits.
This document covers the implementation and its interaction with Cloudberry.

## Enabling the extension

Build and install the patched server and module on the coordinator and every
segment. `gpcontrib/Makefile` includes the module in normal builds. It can also
be built with `make -C gpcontrib/catalogless` in a configured source tree.
The server must support attaching a provider's `QueryEnvironment` to the parser.
The extension cannot be loaded into an unmodified Cloudberry installation.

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
SELECT count(*) FROM stage; -- 10102
DROP TABLE stage;
```

The default is `ON COMMIT PRESERVE ROWS`, including in autocommit.
See the [lifetime rules](../gpcontrib/catalogless/README.md#lifetime) for
`ON COMMIT DELETE ROWS`, `ON COMMIT DROP`, rollback and DISCARD.
`WITH (catalogless=false)` follows the ordinary TEMP path.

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
catalog entries are tested. VACUUM runtime and long-term bloat are unmeasured.

## Statement analysis and execution

Cloudberry already lets a caller such as SPI register ephemeral named
relations (ENRs) in a `QueryEnvironment`. A later SQL command can arrive
with a different environment or none at all. On the first CTAS the extension
creates its own `QueryEnvironment` in a child of `TopMemoryContext` and
registers the table with `register_ENR()`. The coordinator attaches this
environment to the parser using `register_parse_queryenv()`. Writer
segments use their own local environment for storage lookups.

For an unqualified FROM item, the parser checks CTEs and the caller's
query-local ENRs before calling `get_ENR()` on attached environments.
Only a name match invokes the provider's visibility and access checks.
The parser leaves `p_queryEnv` intact. The coordinator can dispatch the
caller's IVM metadata without copying all catalogless definitions to every
segment. The CustomScan carries the information for the tables it uses.

The original SQL tree stays available for plan revalidation. A qualified
`pg_temp.stage` or the session's actual temporary schema name can be used
in FROM. Use `stage.id` or an alias for columns.
Three-part column names such as `pg_temp.stage.id` are unsupported. When
combining `stage` and `public.stage`, give them distinct aliases. When an
alias hides the original name, the parser matches the resolved plan name
to the range table and suggests the visible alias.

The extension calls `create_ordered_queryEnv()` and registers one
`ENR_CUSTOM` per SQL name. Binary search uses the same ordering even
after all entries have been removed. Ordinary query environments retain
registration order. The extension's
virtual ID hash tracks individual versions, including those hidden by
a transactional DROP. A savepoint rollback restores the old descriptor
and pointer in the same ENR without allocating memory. When the last
version goes away the extension calls `unregister_ENR()`. When no versions
remain it detaches the environment and frees its memory context.

Resolving an explicit schema with
`LookupExplicitNamespace(..., true)` tolerates a missing schema but still
raises an error if the user lacks USAGE.

The parser builds an `RTE_NAMEDTUPLESTORE` from the ENR's tuple descriptor.
The RTE copies a plan identifier containing the virtual ID and SQL name.
A cached reference can be checked even after a DROP and recreation.
There is no SQL function call in the FROM item. The existing
`set_rel_pathlist_hook` supplies a CataloglessRead CustomScan
with the saved distribution policy. Queries using these scans and writes run
with the PostgreSQL planner even when the session uses ORCA. Direct dispatch
is disabled before planning so other hooks see all participating segments.
The executor checks the identity and role again before dispatch. CREATE and
DROP reset the plan cache so reanalysis starts from the original SQL tree.

For INSERT the parser invokes the matching provider's optional append
handler. Query-local ENRs remain read-only. The extension analyzes a copy
of the INSERT and builds a CreateTableAsStmt with an internal option. This keeps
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
rules and policies. A lock on a subquery that
includes a catalogless source is rejected. An explicit FOR UPDATE OF can
still target a separate ordinary table. For export, use
`COPY (SELECT * FROM stage) TO STDOUT`. Direct `COPY stage` requires a
catalog relation and is rejected. Catalog lookup is unchanged. For example,
`to_regclass('stage')` returns the OID of a visible catalog relation with that
name, or NULL if none exists. A catalogless result has no OID.

## Storage and rollback

Each participating segment has one writer per result. The writer creates
inter-transaction temporary files with `OpenTemporaryFile(true, ...)` and
registers components of up to 1 GiB in a single workfile set. The shared
directory maps the distributed session ID, virtual result ID and component
number to a local path. Only the writer removes files and directory entries.
See [storage and visibility](../gpcontrib/catalogless/README.md#storage-and-visibility)
for tablespace selection, capacity and accounting across commits.

### Sharing a published prefix

A version word starts the stream. Each row contains a length and a flattened
MinimalTuple body without leading alignment padding. The writer appends a
zero-length marker for every command, including an empty append, and flushes
the last buffer before publishing the new batch count. Reads and writes stop
at component boundaries and continue in the next file.

Each reader opens independent read-only handles. ExecutorStart captures the
visible batch count before dispatch. A scan stops after that many markers,
even if its buffer contains later bytes. This keeps a cursor or a self-insert
on the same prefix. A held cursor materializes its remaining rows at commit.

### Rollback and cleanup

The registry tracks the committed row count, batch count and local byte
offset. The first change at a savepoint saves another such position.
Rollback discards newly created results, restores hidden names and truncates
appends to the saved positions. If truncation fails, the writer rejects
further appends with SQLSTATE 55000. Drop and recreate the result to resume
writing.

During distributed two-phase commit a writer retains undo across PREPARE.
The command finishing the prepared transaction can fail after the commit has
been recorded. Its abort callback checks the prepared XID in CLOG before
applying or undoing the changes. Ordinary commit cleanup runs after the WAL
commit record and must never raise ERROR.

The coordinator checks for active readers before core dispatches
`DISCARD TEMP`. For `DISCARD ALL`, core first closes portals. The extension
then dispatches `catalogless_discard_internal()` to clear writer state while
leaving ordinary segment temp namespaces alone. A distributed user plan can
also run on a writer, so both internal cleanup functions check how the
command reached that writer.

## Server changes and limits

The API for attaching query environments is declared in `parser/parse_enr.h`.
The parser looks up sources and write targets by name.
The planner lets providers supply paths for ENRs without relation OIDs
and keeps correlated restrictions
above the Motion that brings distributed results to the outer query.
The MPP plan mutator in cdbplan.c copies CustomScan children and private
data. In fd.c, FileWrite releases unused workfile reservations immediately
after a short or failed write. A successful shrink in FileTruncate releases
the discarded bytes. The module uses existing file interfaces and standard
SPI behavior.

The registry accepts up to 1,024 entries per session, including hidden
drops. Eight sessions at this bound could exhaust a segment's default pool
of 8,192 workfile sets. Session-local result IDs and the batch count of
each stream are signed 32-bit integers.

Use built-in non-composite columns, built-in collations and distribution
operator classes. UPDATE, DELETE and MERGE targets, indexes, statistics,
row locking, RETURNING, ON CONFLICT, data-modifying CTEs in an append,
WITH NO DATA and CTAS AS EXECUTE are unsupported.

## Focused regression tests

The extension Makefile lists `catalogless_temp`, `catalogless_security`,
`catalogless_insert`, `catalogless_subxact`, `catalogless_workfiles`,
`catalogless_session`, `catalogless_extension` and `catalogless_size`.
Run `make -C gpcontrib/catalogless installcheck` against a cluster with the
preload configuration. The regression driver installs the extension in its
test database. Put the matching server's `bin` directory on PATH and install
the usual `gp_inject_fault` regression module. Install
`gp_debug_numsegments` for the CTAS regression that checks a result
distributed to fewer than all segments.
The extension regression also exercises a catalogless source and target
alongside an incrementally maintained materialized view. The core tests
`temp`, `with_clause`, `ivm` and `incremental_matview` cover related paths.
