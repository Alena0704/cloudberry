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
ordinary table-reference syntax on Cloudberry main at `05669411667`.

The [extension README](../gpcontrib/catalogless/README.md) defines the
installation and upgrade procedure, SQL lifetime rules and workfile limits.
This document covers the implementation and its interaction with Cloudberry.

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

Each extension registers its own `ParseRelationHooks` structure with
`register_parse_relation_hooks`. The backend keeps a list and consults
the newest registration first. Missing methods and declined names fall
through to the next provider. A source-only provider therefore cannot
hide an earlier provider's DML or lock checks. The first matching provider
handles the source or target. All registered lock checks run unless one
raises an error.

* For a table in `FROM`, the parser first looks for a visible CTE or
  query-local ephemeral named relation. If neither matches, it passes the
  `RangeVar` to `resolveFrom`, which can supply a raw FROM item. For example,
  `FROM stage AS s` can become `FROM catalogless.catalogless_scan(42, 'stage')
  AS s(id integer, k integer)`. The parser analyzes this new `RangeFunction`
  just like a function in SQL. It handles joins, nested queries, CTE scopes
  and aliases. The extension leaves the original tree intact for reanalysis.
* For a modification target `transformTarget` receives the command type and
  the read-only raw statement. A local ENR still hides the target. A CTE
  can hide a source with the same name while the target remains writable.
  For an append, the extension returns an analyzed `Query` for the whole
  INSERT. It rejects UPDATE, DELETE and MERGE against a catalogless target
  before catalog lookup, so these commands cannot fall through to a
  permanent namesake.
* `checkFunctionLock` inspects function sources covered by a row lock.
  Core normally skips these sources without recording a row mark. Checking
  the function OID in `transformLockingClause` catches explicit marker calls
  in CTEs, INSERT sources and subqueries even before parameter binding.
  A lock targeting a separate heap table leaves the function untouched.

For `gp_dist_random`, the parser calls `resolveFrom` with a null output
pointer. Catalogless only resolves the name in this mode. It builds no
function call and performs no access or locking checks on the virtual
table. A match produces the catalog-relation error before core can open a
hidden table, including inside a stored definition.

A qualified `pg_temp.stage` or the session's actual temporary schema name can be used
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

The replacement RangeFunction carries the virtual result ID and the column
definitions. The path hook supplies a CataloglessRead CustomScan
with the saved distribution policy. Queries using these scans and writes run
with the PostgreSQL planner even when the session uses ORCA. Direct dispatch
is disabled before planning so other hooks see all participating segments.
The executor checks the identity and role again before dispatch. CREATE and
DROP reset the plan cache so reanalysis starts from the original SQL tree.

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
The relation hook rejects table references in stored definitions.
The existing post-analysis hook checks explicit marker calls in views and
materialized views. Rules, policies and SQL function bodies can bypass that
hook. For those objects the existing object access hook checks dependencies
on the marker in `pg_depend` after creation or alteration, before commit.
This check also works when the session has no catalogless tables.
For export, use
`COPY (SELECT * FROM stage) TO STDOUT`. Direct `COPY stage` requires a
catalog relation and is rejected. Catalog lookup is unchanged. For example,
`to_regclass('stage')` returns the OID of a visible catalog relation with that
name, or NULL if none exists. A catalogless result has no OID.
Use `catalogless.table_size('stage')` to inspect its workfiles.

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

The registry is private to `parse_relation.c`. Its API is declared in
`parser/parse_relation.h`. The parser dispatches source lookups from
`parse_clause.c` and target and lock checks from `analyze.c`. The planner sees
an ordinary `RTE_FUNCTION` and needs no new relation kind or path handling.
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
`catalogless_session`, `catalogless_size`, `catalogless_relation` and
`catalogless_extension`.
Run `make -C gpcontrib/catalogless installcheck` against a cluster with the
preload configuration. The regression driver installs the extension in its
test database. Put the matching server's `bin` directory on PATH and install
the usual `gp_inject_fault` regression module. Install
`gp_debug_numsegments` for the CTAS regression that checks a result
distributed to fewer than all segments.
