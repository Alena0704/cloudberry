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

# Catalogless temporary results

Load `catalogless` through `shared_preload_libraries` on the coordinator
and every segment, restart the cluster and run `CREATE EXTENSION catalogless`
in the target database. The server must include the relation hook registry
(`register_parse_relation_hooks`), support for fixed-location table functions
in both planners and the MPP plan and workfile fixes.
Build and install the server and module together on every node. Rebuild any
other relation providers against the updated parser header.

To upgrade from versions 1.0 through 1.3, install the new binaries and SQL
scripts on all nodes, restart the cluster and run the following command in
each database that has the extension.

```sql
ALTER EXTENSION catalogless UPDATE TO '1.4';
```

Version 1.4 declares `catalogless_scan` with `EXECUTE ON ALL SEGMENTS`.
Before the SQL upgrade, reads using the old `EXECUTE ON ANY` declaration
continue to use the PostgreSQL planner.

## Lifetime

A catalogless table is a **read-only result**. Supply all its rows in
`CREATE TEMP TABLE ... WITH (catalogless) AS SELECT ...` (CTAS). To process
data in stages, create another result from the previous one. You can also
use it as the source of an `INSERT` into an ordinary table.

An `INSERT`, `UPDATE`, `DELETE` or `MERGE` targeting a catalogless name
fails with SQLSTATE `0A000`. This includes prepared statements. If a
permanent table has the same name, qualify it explicitly to write to it.

A superuser can enable creation with `SET catalogless.enable = on`. Disabling
creation leaves existing results accessible. A CTAS with `WITH (catalogless)`
requires the installed extension, the creation switch and permission to
create temporary tables, even under `EXPLAIN` or `IF NOT EXISTS`. These
checks run before the extension looks for a conflicting name or initializes
the temporary schema. Ordinary CTAS and `WITH (catalogless=false)` still
follow the normal creation rules.

As with ordinary temporary tables, the default is **ON COMMIT PRESERVE ROWS**.
To limit the lifetime to one transaction, specify **ON COMMIT DROP**.

```sql
SET catalogless.enable = on;

CREATE TEMP TABLE stage WITH (catalogless) AS
SELECT i AS id FROM generate_series(1, 3) i DISTRIBUTED BY (id);

-- This works in autocommit. The CREATE has already committed.
SELECT count(*) FROM stage;  -- 3

BEGIN;
CREATE TEMP TABLE next_stage WITH (catalogless) AS
SELECT id + 3 AS id FROM stage DISTRIBUTED BY (id);
SELECT * FROM next_stage ORDER BY id;  -- 4, 5, 6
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
| `ON COMMIT DELETE ROWS` | Release the files and keep an empty, read-only table. Drop and recreate it to load new data |
| `ON COMMIT DROP` | Release the entire result. With autocommit this happens when CREATE finishes |

A rollback removes new results and restores dropped names. Rolling back to
a savepoint restores the state at that savepoint. Dropping a previously
committed result retains its disk charges until the transaction commits
because rollback can restore it.

`DISCARD TEMP` clears the session's results and supports rollback. The
coordinator rejects it before dispatch if a cursor is still reading a
result. `DISCARD ALL` closes portals first. It sends a separate cleanup
command to the segment writers for catalogless results only. Cloudberry
keeps its usual notice and handling of ordinary temporary tables.

Disconnecting releases the files. If the writer gang is lost
and Cloudberry resets the distributed session, its temporary results are lost
as well. With connection pooling, use session affinity and clear temporary
objects before reusing a backend for another client.

## Name resolution and IF NOT EXISTS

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

This also applies to `pg_relation_size('stage')` and
`has_table_privilege('stage', 'SELECT')`. Both consult `public.stage` in the
example above and report a missing relation if there is no catalog match.
A privilege check on that name says nothing about the catalogless table.
The extension checks ownership when a query accesses a catalogless result.

**SQL parsed on a segment.** Suppose a catalogless `stage` contains 7 and
a replicated `public.stage` contains 99. With the default search path, the
coordinator resolves `SELECT i FROM stage` to the catalogless table. The
dispatched plan reads 7. A function running on a segment that issues its
own `SELECT i FROM stage` through SPI gets an error (SQLSTATE `0A000`).
The same applies to `pg_temp.stage` and the session's actual temp schema.

A reused reader process can retain an earlier search path after `SET LOCAL`.
While the catalogless name exists, a segment therefore rejects an unqualified
reference even if `public` is first on its own search path. Use `public.stage`
to read the catalog table where segment access is allowed. To work with
catalogless rows, pass the column values to the function from the outer
query. CTEs and query-local ephemeral named relations still take precedence.

Use `CREATE TEMP TABLE IF NOT EXISTS` for conditional creation. Testing
`to_regclass()` first can miss a catalogless table or find a permanent one.

`gp_dist_random` requires a catalog relation. If `stage` resolves to a
catalogless table, `gp_dist_random('stage')` raises an error. Specify
`gp_dist_random('public.stage')` to scan a permanent namesake on the
segments, or use `FROM stage` to read the catalogless table.

Use `SELECT catalogless.table_size('pg_temp.stage')` to get the total size in
bytes of the table's workfiles, including headers, end markers and each
physical copy of replicated data. For readable units use
`SELECT pg_size_pretty(catalogless.table_size('stage'))`. The function
resolves the name in this session and checks ownership. It raises an error
if the name resolves to an ordinary table.

A row lock on a named catalogless table fails during analysis, including
inside a CTE or an INSERT source. In a join, use `FOR UPDATE OF h` to lock
only the ordinary table aliased as `h`. An explicit call to the internal
`catalogless_scan` function follows ordinary function semantics. An
implicit `FOR UPDATE` on such a call acquires no row lock.

## Storage and visibility

The coordinator remembers the visible identity and row descriptor in memory.
A writer on each participating segment owns one stream of inter-transaction
temporary files. Each physical component is at most 1 GiB. Writers register
all components in one workfile set. The file layer keeps the bytes charged
across commits until the files close. Inter-transaction files use the
database's default tablespace. The usual `temp_file_limit` and Cloudberry
workfile limits apply.

On each segment, the workfile set belongs to the command that created
the files. A failed CTAS releases its own files and leaves previously
committed results charged.

Each segment also tracks visible catalogless names by session. This separate
directory has `gp_workfile_max_entries` slots. A name keeps its slot while
a DROP can still be rolled back, and after `ON COMMIT DELETE ROWS` releases
the files. If the policy uses only some segments, CTAS sends one additional
command to register the name on the remaining segments.

The extension reserves a shared path directory at startup on each instance,
sized for `gp_workfile_max_entries` components. Each key contains the session
ID, result ID and component number. Reader processes open the matching paths
read-only and close their own handles. Only the writer removes components.
The writer flushes the end marker before publishing the result. A cursor
pins that version of the table until it closes or materializes its rows.

### Row storage and memory

The version 1 stream starts with a version word. Each row has a length and
the body of a flattened MinimalTuple with its leading padding omitted.
A zero length ends the stream, even when the CTAS produced no rows.
Rows can span I/O buffers and file components.

The scan slot borrows aligned, query-owned memory until the next clear.
Whole-row references use the same storage for the composite Datum and its
fields. Consumers retaining a row across calls must copy or materialize it.
Writers copy self-contained heap and minimal tuples directly from the
input slot. They reuse scratch space for projected rows and rebuild tuples
with missing fields or external TOAST references. Scratch buffers grow to
fit the largest row processed by that node and survive rescans.

An experimental layout stored aligned tuples in 256 KiB blocks. It sped up
scans of narrow rows, but a pair of integers took 24 bytes per row versus
18 in the current stream on the test platform. The extra bytes count toward
workfile limits. The compact layout also wrote wide rows faster in the
[stream benchmark](#stream-benchmark), so the extension keeps version 1.

### Transaction boundaries

The registry records whether an identity existed at transaction start
and at the first change in each savepoint. Rollback restores the previous
name binding. During distributed two-phase commit, writers retain the files
until the prepared transaction's outcome is known. Even if the command
finishing that transaction fails, the writer follows the recorded status
of the prepared transaction. Cloudberry rejects user-issued
`PREPARE TRANSACTION` on the coordinator before the extension callback.

The session registry allows up to 1,024 identities including hidden entries
retained for rollback. Results have no relation OID or per-result catalog
dependencies. Use built-in non-composite columns, built-in collations and
built-in distribution operator classes. Use SELECT to read a result and
DROP TABLE to release it.

## Choosing the optimizer

With `optimizer = on`, GPORCA can plan SELECT and CTAS sources for
hash-distributed and randomly distributed results on all segments.
CTAS honors `optimizer_enable_ctas`.
Run this example on a cluster built with ORCA.

```sql
SET optimizer = on;
SET catalogless.enable = on;
CREATE TEMP TABLE co_example WITH (catalogless) AS
SELECT i FROM generate_series(1, 120) i DISTRIBUTED BY (i);
EXPLAIN (COSTS OFF) SELECT count(*) FROM co_example;
DROP TABLE co_example;
```

Look for both `Optimizer: GPORCA` and `Custom Scan (CataloglessRead)`.
Each segment reads its own files. ORCA treats the scan as randomly
distributed even when the file contents are partitioned by a hash key.
It uses its table-function estimates and can add a redistribution to a
join that the PostgreSQL planner could perform locally.

The PostgreSQL planner handles replicated or partial-segment results,
`optimizer = off` and queries that ORCA declines, such as whole-row
references. If the extension cannot map a GPORCA scan to the stored tuple
descriptor, it replans the original query once with the PostgreSQL planner
before execution. Enable `optimizer_trace_fallback` for diagnostics. Invalid
marker calls and access violations still raise errors.

Both paths use the same files and transaction rules.
Catalogless disables direct dispatch during planning of reads and
writes so other hooks see all participating segments. For example, Anser
uses this set to count the producers of a runtime filter.

## Regression tests

Run `make -C gpcontrib/catalogless installcheck` against the preloaded
cluster with the usual regression modules installed. The session test covers
autocommit, prepared statements, savepoints, full rollback, all three commit
actions, held cursors across commit, DISCARD with a live reader and rejection
of user-issued PREPARE TRANSACTION. The workfile test checks retained byte
charges and cleanup after failed CTAS. The relation test exercises
CTE shadowing, qualified names, MERGE, prepared SELECT after recreation
and direct marker calls in stored definitions. The ORCA test checks actual
plans, joins, CTAS projections, cached reads and savepoint rollback.

Run `make -C src/test/modules/test_parse_relation_hooks install installcheck`
to test two relation providers on a development cluster without catalogless.
The module must be installed on all nodes. For the integration test, start a
cluster with catalogless preloaded and the extension installed. Run
`make -C gpcontrib/catalogless/test check-hooks` as a database superuser.
This loads the same read-only test provider after catalogless. To reverse
the order, preload `test_parse_relation_hooks` before `catalogless` on all
nodes and run `psql -X -v ON_ERROR_STOP=1 -f gpcontrib/catalogless/test/hooks.sql`.

To check interaction with Anser, use a three-segment cluster with
`anser.enable = on` and preload `anser` before `catalogless` on all nodes.
Run `psql -X -f gpcontrib/catalogless/test/anser.sql` in a database with
the extension installed. The test checks the plan and match counts for a
skewed join and CTAS. Repeat with the preload order reversed.

## Stream benchmark

On a disposable, preloaded cluster, use a database with the extension
installed and a role allowed to enable it. The script uses psycopg2 and
the usual libpq environment variables.

```sh
python3 gpcontrib/catalogless/test/stream.py --repeats 7 > samples.json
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
