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

# Session-local catalogless temporary tables

This Cloudberry backend module stores the definition of a temporary table
in memory and its rows in segment workfiles. It avoids per-table entries
in `pg_class`, `pg_attribute` and their indexes when many sessions repeatedly
materialize intermediate results. Ordinary temporary tables remain available.

Build and install the same server revision on the coordinator and segments.
The built-in functions change the catalog version. Use a newly initialized
cluster for testing. There is no `catalogless` shared library to preload or
extension to install. This version supports only row storage.

## Lifetime

A superuser can enable creation with `SET catalogless.enable = on`. Disabling
creation leaves existing results accessible. A CTAS with `WITH (catalogless)`
requires the creation switch and permission to create temporary tables,
even under `EXPLAIN` or `IF NOT EXISTS`. These
checks run before the module looks for a conflicting name or initializes
the temporary schema. Ordinary CTAS and `WITH (catalogless=false)` still
follow the normal creation rules.

```sql
SET catalogless.enable = on;

CREATE TEMP TABLE stage WITH (catalogless) AS
SELECT i AS id FROM generate_series(1, 3) i DISTRIBUTED BY (id);

-- This works in autocommit. The CREATE has already committed.
SELECT count(*) FROM stage;  -- 3
SELECT gp_catalogless_table_size('stage');

BEGIN;
INSERT INTO stage SELECT id + 3 FROM stage;
SELECT count(*) FROM stage;  -- 6
ROLLBACK;
SELECT count(*) FROM stage;  -- 3

BEGIN;
CREATE TEMP TABLE scratch WITH (catalogless) ON COMMIT DELETE ROWS AS
SELECT * FROM stage DISTRIBUTED BY (id);
CREATE TEMP TABLE once_only WITH (catalogless) ON COMMIT DROP AS
SELECT * FROM stage DISTRIBUTED BY (id);
COMMIT;

SELECT count(*) FROM scratch;  -- 0
DROP TABLE stage, scratch;
```

| Action | After a successful commit |
| --- | --- |
| Omitted or `ON COMMIT PRESERVE ROWS` | Keep the name, columns, distribution and rows in this session |
| `ON COMMIT DELETE ROWS` | Keep the name, columns and distribution. Release the workfiles. The next INSERT creates fresh files |
| `ON COMMIT DROP` | Release the entire result. With autocommit this happens when CREATE finishes |

A rollback removes new results, restores dropped names and discards appends
since the last commit. Rolling back to a savepoint restores the state at
that savepoint. Dropping a previously committed result retains its disk
charges until the transaction commits because rollback can restore it.

`DISCARD TEMP` clears the session's results and supports rollback. The
coordinator rejects it before dispatch if a cursor is still reading a
result. `DISCARD ALL` closes portals first. It sends a separate cleanup
command to the segment writers for catalogless results only. Cloudberry
keeps its usual notice and handling of ordinary temporary tables.

Disconnecting releases the files. If the writer gang is lost
and Cloudberry resets the distributed session, its temporary results are lost
as well. With a pool, keep the same server connection while a client
needs its temporary tables. Run `DISCARD TEMP` before assigning that
connection to a different client. This clears both ordinary and catalogless
temporary tables.

## Name resolution and IF NOT EXISTS

The module keeps a `QueryEnvironment` for the session and registers each
table in it as an ephemeral named relation (ENR). Cloudberry uses
the registered column definitions to analyze `FROM` and calls the
module's append handler only for an `INSERT` targeting a registered
table. A visible CTE or a query-local ENR takes precedence in an unqualified
`FROM`. Qualifying a table with `pg_temp` still works for catalogless tables.

`CREATE TEMP TABLE` checks the session's temporary schema. An existing
`public.stage` does not prevent creation of a temporary `stage`. If the
temporary name is already taken by a catalogless table or an ordinary
relation, `IF NOT EXISTS` emits a notice and keeps the original object,
columns and rows. A skipped `CREATE TABLE AS` does not execute its source
query. Without `IF NOT EXISTS`, the duplicate name raises SQLSTATE `42P07`.
For a skipped CTAS, plain `EXPLAIN` returns zero plan rows. JSON, XML and
YAML return the same `CREATE TABLE AS` marker as an ordinary table. For
example, `EXPLAIN (FORMAT JSON)` returns one row containing
`["CREATE TABLE AS"]`.

In this Cloudberry version, `CREATE TABLE IF NOT EXISTS ... AS SELECT ...`
uses the default distribution rules. The parser rejects a trailing
`DISTRIBUTED BY` in this form, including for ordinary tables.

With the default search path, `FROM stage` reads the temporary table.
With `search_path = public, pg_temp`, it reads `public.stage` first if
that table exists. Use `pg_temp.stage` or `public.stage` to choose explicitly.

**A catalogless table has no relation OID.** Both `regclass` and
`to_regclass()` search the catalogs. Assuming the default search path and
a catalogless `stage`, the following lookups can differ from `FROM stage`.

| Expression | With a permanent `public.stage` | With no matching catalog relation |
| --- | --- | --- |
| `'stage'::regclass` | OID of `public.stage` | Error `42P01` |
| `to_regclass('stage')` | OID of `public.stage` | `NULL` |
| `'pg_temp.stage'::regclass` | Error `42P01` | Error `42P01` |
| `to_regclass('pg_temp.stage')` | `NULL` | `NULL` |

Use `CREATE TEMP TABLE IF NOT EXISTS` for conditional creation. Testing
`to_regclass()` first can miss a catalogless table or find a permanent one.

## Table size

Call `gp_catalogless_table_size(text)` on the coordinator with the table name
as text. Run it in a separate `SELECT` because collecting file sizes and
scanning a distributed table in the same query can require two worker groups.
It returns the size in bytes as a `bigint`. Use `pg_temp` to select
the temporary table explicitly when a permanent table has the same name.

```sql
SELECT gp_catalogless_table_size('stage');
SELECT pg_size_pretty(gp_catalogless_table_size('pg_temp.stage'));
```

The name follows the same quoting and search path rules as `FROM`. If it
resolves to an ordinary table or no table, the function raises `42P01`.
The caller must have the privileges of the catalogless table's owner.

Each call sums the lengths of the current data files across participating
segments without scanning rows. The total includes all replicas, file headers
and command markers. An empty table can therefore use a few bytes. After
`ON COMMIT DELETE ROWS` releases the files, the size is zero. Memory and
filesystem allocation overhead are excluded.

## From SQL to a distributed plan

1. The coordinator analyzes the source of `CREATE TEMP TABLE ... WITH
   (catalogless) AS`, checks the output columns and distribution policy,
   and registers the name in a session-owned `QueryEnvironment`. Each
   table version has a distinct positive ID. Dropping and recreating a
   name cannot redirect an older plan to a different table.
2. `INSERT` checks and coerces the incoming columns. Both commands send
   an `IntoClause` to the root writer slice. A `DestReceiver` stores each
   output row. The coordinator publishes a new batch only after the
   writers finish the command.
3. `FROM` uses an `ENR_NAMED_TUPLESTORE` with an in-memory descriptor.
   The planner gets the policy and cardinality from the session registry.
   It derives distribution keys from column metadata. The native scan cost
   uses the per-segment row count for partitioned tables and the full count
   for replicas. With 300 rows on three segments, `EXPLAIN` estimates 100
   rows per scan and 300 at the gather.
4. At executor startup, the coordinator pins the version and copies the
   visible batch count into the statement's range table. The cached plan
   stays unchanged. Reader segments reconstruct the descriptor from the
   range table and `Named Tuplestore Scan` streams workfiles through a
   minimal tuple slot. Rewinding a scan keeps the same end marker.

Ordinary query-local ENRs, including incremental materialized view deltas,
continue to use their existing tuplestores. The module defines no custom
plan nodes or additional extension hooks.

## Storage and visibility

The coordinator remembers the visible identity and row descriptor in memory.
A writer on each participating segment owns one stream of inter-transaction
temporary files. Each physical component is at most 1 GiB. Writers register
all components in one workfile set. The file layer keeps the bytes charged
across commits until truncation or close. Inter-transaction files use the
database's default tablespace. The usual `temp_file_limit` and Cloudberry
workfile limits apply.

On each segment, the workfile set retains the `gp_command_count` of the
command that created it. This is the CTAS or the first INSERT after
`ON COMMIT DELETE ROWS`. With `ON COMMIT PRESERVE ROWS`, later INSERTs in
other transactions count toward the same `gp_workfile_limit_per_query` budget.

The server reserves a shared path directory at startup on each instance,
sized for `gp_workfile_max_entries` components. Each key contains the session
ID, result ID and component number. Reader processes open the matching paths
read-only and close their own handles. Only the writer removes components.
A command flushes the last marker before publishing its batch count. A scan
reads exactly the batches visible at executor startup, including for a
cursor or an INSERT that reads its own target.

### Row storage and memory

This version supports only compact row storage. The stream starts with
a version word. Each row has a length and
the body of a flattened MinimalTuple with its leading padding omitted.
A zero length ends one SQL command, even when it produced no rows. Rows can
span I/O buffers and file components. Neither boundary changes `nbatches`.

The scan slot borrows aligned, query-owned memory until the next clear.
The executor builds whole-row values using the table's column names.
Consumers retaining a row across calls must copy or materialize it.
Writers copy self-contained heap and minimal tuples directly from the
input slot. They reuse scratch space for projected rows and rebuild tuples
with missing fields or external TOAST references. Scratch buffers grow to
fit the largest row processed by that node and survive rescans.

### Transaction boundaries

Each result remembers the committed batch count, row count and local byte
offset. A savepoint saves the same information on first modification.
During distributed two-phase commit, writer processes keep the old position
until the prepared transaction's outcome is known. Even if the command
finishing that transaction fails, the writer follows the recorded status
of the prepared transaction. Cloudberry rejects user-issued
`PREPARE TRANSACTION` on the coordinator.

A failed tail truncation prevents further appends on that writer. Drop and
recreate the result to resume writing.

The session registry allows up to 1,024 identities including hidden entries
retained for rollback. Results have no relation OID or per-result catalog
dependencies. Use built-in non-composite columns, built-in collations and
built-in distribution operator classes. Supported operations include SELECT,
append-only INSERT and DROP TABLE. Queries involving these results use the
PostgreSQL planner, including in sessions with ORCA enabled. Catalogless
disables direct dispatch during planning of reads and writes so other hooks
see the same set of segments that will execute the plan. For example, Anser
uses this set to count the producers of a runtime filter.

`UPDATE`, `DELETE`, row locks, indexes and persistent views referencing
a session ENR are unsupported. `INSERT` does not support `RETURNING` or
`ON CONFLICT`. Plain `EXPLAIN` shows the source plan for writes.
`EXPLAIN ANALYZE` on a catalogless write is rejected.

## Regression tests

Run `make -C src/test/modules/test_catalogless installcheck` against a running
cluster with the usual regression modules installed. The session test covers
autocommit, prepared statements, savepoints, full rollback, all three commit
actions, held cursors across commit, DISCARD with a live reader and rejection
of user-issued PREPARE TRANSACTION. The workfile test checks retained byte
charges and rollback after failed appends. The size test checks the number
of bytes reported across segments, including after a rollback.

For the optional Anser check, use a three-segment cluster with `anser`
preloaded and `anser.enable = on` on all nodes. Run
`psql -X -f src/test/modules/test_catalogless/test/anser.sql`. It checks
the mixed plan and match counts for a skewed join, CTAS and INSERT.

## Stream benchmark

Use a disposable cluster and a role allowed to enable catalogless tables.
The script uses psycopg2 and the usual libpq environment variables.

```sh
python3 src/test/modules/test_catalogless/test/stream.py --repeats 7 > samples.json
```

The script measures client wall time in milliseconds, including dispatch and
commit. It verifies results, discards one warmup, rotates the operation order
and prints medians to stderr. JSON contains the individual samples. It times
aggregates, CTAS from a heap, CTAS with a projection and a copy from another
catalogless result. Source setup and DROP are outside the measured interval.

Each active stream has a buffer of `BLCKSZ` bytes by default. To compare
32, 128, 256 and 1024 KiB, rebuild the module from clean objects for each
size. For example, pass `COPT=-DCATALOGLESS_BUFFER_SIZE=131072` on the
`make` command line for 128 KiB.
Install the same build on all nodes and restart the test cluster between
runs. Keep the datasets and server settings fixed and repeat in reverse
order to check for drift.
