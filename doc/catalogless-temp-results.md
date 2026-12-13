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
base `856a5ca4490` and uses its native shared tuplestores.

## Enabling the extension

Build and install the patched server and module on the coordinator and every
segment. `gpcontrib/Makefile` includes the module in normal builds; it can also
be built with `make -C gpcontrib/catalogless` in a configured source tree.
The extension requires the new server interfaces in this patch; it cannot be
loaded into an unmodified Cloudberry installation.

Add `catalogless` to `shared_preload_libraries` on all nodes, preserving the
other configured libraries, and restart the cluster. Then install its SQL
objects in each database where it will be used:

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

## Extension architecture

The module owns the registry, owner checks, tuple descriptors, distribution
policies, row counts, batches, undo records and all SQL-specific decisions.
Names follow `pg_temp`, `search_path`, aliases, CTE precedence and normal scope
rules. Unsupported catalog operations are rejected before they can fall through
to an ordinary relation hidden by the virtual name.

A parser callback builds an `RTE_FUNCTION` marker with a record column definition.
`set_rel_pathlist_hook` replaces it with a `CustomPath`; the resulting
`CustomScan (CataloglessRead)` carries the name, virtual ID and batch prefix.
Hash, random, replicated and utility-mode entry policies determine the locus.
Correlated restrictions are moved above Motion using the planner's existing
outer-query path handling. Whole-row values are returned as composite Datums,
including correct NULL extension in outer joins. There is no new RTE kind,
NodeTag, core scan state or catalogless serialization code in the server.

`ProcessUtility_hook` handles CTAS and DROP. CTAS plans its SELECT with the target
policy, then wraps its distributed writer slice in `CataloglessWrite`. INSERT
uses an extension-owned `ExtensibleNode` and the same writer. It preserves
assignment coercions, explicit columns, DEFAULT, prepared parameters, INSERT
command tags and SPI ROW_COUNT/FOUND, without invoking CTAS DDL event triggers.
DROP resolves identities on the coordinator and dispatches a restricted internal
function to writer QEs, including segments outside the result's policy.

Catalogless reads and writes use the PostgreSQL planner through `planner_hook`.
The `optimizer` setting is restored even on error. Ordinary queries may still
use ORCA. Direct dispatch is disabled for catalogless plans; scans do not use
parallel workers. The recorded row count supplies a size estimate; there are no
column statistics or indexes.

## Plan reuse and reader lifetime

At ExecutorStart on the coordinator, the module detects catalogless scans,
copies the PlannedStmt and refreshes each scan's current published batch count.
It calls the normal executor only after this refresh, so dispatch receives the
new counts. Unrelated plans and plans on QEs are not copied. The cached plan is
never modified.

An INSERT, or rollback of an INSERT, changes the batch prefix without invalidating
cached plans. Prepared reads see the current prefix on their next execution.
An already-open cursor keeps the prefix chosen at its own ExecutorStart;
self-insert reads only batches published before the write. CREATE, DROP and
rollback of name changes still reset the session plan cache. Cached costs can
be stale after appends, but the prefix used for execution is current.

Each active scan pins its identity on the coordinator. Pins are reset callbacks
owned by executor memory, so normal ExecutorEnd and error cleanup release them.
DROP is rejected while a query or cursor needs the result, even before its first
FETCH. Reader handles belong to the top transaction, allowing an outer cursor
first fetched in a savepoint to survive ROLLBACK TO.

## Storage accounting and cleanup

Each write creates immutable shared-tuplestore files named
`CTMPRES_<session>_<virtual_id>_<batch>`. TOAST values are flattened so results
remain independent of their source. A writer rejects a batch number inconsistent
with its local prefix before opening a file. The coordinator publishes a batch
only after the writers finish successfully.

After freeze, the writer closes its tuplestore, buffer and VFDs. One pinned
workfile set per table on each writer accounts for all retained batches; the
registry keeps only a small charge record per batch. File counts, per-query and
per-segment byte limits, and `temp_file_limit` remain charged after close.
Per-query limits accumulate under the command that created the workfile set.

Transaction and subtransaction callbacks journal visibility, row counts and
prefixes. Rollback discards unfinished writers without retrying failed flushes,
removes new tails, drops newly created identities and restores dropped ones.
RELEASE merges the earliest undo state into the parent; a hidden DROP committed
to the top level is immediately released.

Deletion during cleanup attempts all recorded file components, tolerates missing
files, and logs other unlink errors without raising ERROR in abort callbacks.
An external filesystem failure can leave an orphan until process/shared-fileset
cleanup; this is best-effort deletion. Unexpected retained charges at
AtEOXact_WorkFile emit a warning and remain accounted instead of silently being
forgotten. The global ShareInputScan fileset is not transaction-scoped.

## Remaining server interfaces

The server changes are general extension/storage interfaces:

1. `relation_lookup_hook` supports FROM lookup, catalog-operation protection,
   qualified-column matching and scope diagnostics. `transform_stmt_hook` lets
   an extension replace an INSERT before ordinary target-table lookup fails.
2. Optional `ExtensibleUtilityMethods` metadata preserves DML identity for
   PREPARE, command tags, logging, SPI and query/dependency traversal. An EXPLAIN
   callback also covers prepared execution. Execution stays in ProcessUtility_hook.
3. The Cloudberry plan-tree mutator copies CustomScan children, expressions and
   private payloads, as its standard counterpart does.
4. General retained-file APIs in fd, buffile, tuplestore and workfile_mgr separate
   closing handles from releasing disk charges, and provide cleanup-safe discard.

One FROM-name callback alone cannot preserve INSERT transformation, SQL-level
PREPARE and SPI behavior. There are two parser callbacks plus the optional utility
method table. There are no catalogless fields or checks in plancache.c, PlannedStmt,
IntoClause, DropStmt, the grammar, or the core executor/planner switch tables.

## Limits

- Only TEMP CTAS, SELECT, append-only INSERT and DROP TABLE are supported.
  UPDATE, DELETE, MERGE, TRUNCATE, COPY, ANALYZE, indexes and per-object GRANTs
  require catalog relations. Views/rules cannot reference catalogless results.
- WITH NO DATA, ON COMMIT variants, CTAS AS EXECUTE, INSERT RETURNING,
  ON CONFLICT, OVERRIDING and nested data-modifying CTEs are unsupported.
- Plain EXPLAIN describes the write's source plan, including EXPLAIN EXECUTE.
  EXPLAIN ANALYZE for writes is rejected.
- Columns must use built-in non-composite types. User-defined types, composites,
  collations and distribution operator classes have no protecting dependency rows
  and are rejected. Reading a whole row is supported; storing record columns is not.
- A transaction may retain at most 1,024 identities, including hidden DROP entries;
  a result may contain at most 1,000,000 batches, including empty writes.
  Each batch still creates a file per writer. Prefer multi-row INSERT statements.
- One set per table still consumes one shared workfile-pool entry per writer.
  With the default 8,192-entry pool, eight sessions retaining 1,024 results each
  can exhaust the pool before other spill users are counted. The batch improvement
  does not remove this table-count limit. Disk and file-count limits may bind first.
- This is an experimental opt-in feature. Coordinator and segments need the same
  patched server/module build and preload configuration.

## Focused regression tests

The extension Makefile lists `catalogless_temp`, `catalogless_security`,
`catalogless_insert`, `catalogless_subxact`, `catalogless_workfiles`, and
`catalogless_extension`. Run `make -C gpcontrib/catalogless installcheck` against
a cluster with the preload configuration. The regression driver installs the
extension in its test database. Put the matching server's `bin` directory on
PATH and install the usual `gp_inject_fault` regression module. Install
`gp_debug_numsegments` too: the CTAS regression uses it to check a result
distributed to fewer than all segments.
The VM validation also runs the existing server `workfile_limits` test and
separate cancellation, cleanup-fault, lifecycle and resource-accounting probes.
These checks do not replace the full project test suite.
