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

Build the patched server and gpcontrib/catalogless module on all nodes. Add
catalogless to shared_preload_libraries on the coordinator and every segment,
preserving existing libraries, and restart. In the target database:

```sql
CREATE EXTENSION catalogless;
SET catalogless.enable = on;
BEGIN;
CREATE TEMP TABLE stage WITH (catalogless) AS
SELECT g AS id FROM generate_series(1,100) g DISTRIBUTED BY (id);
SELECT sum(id) FROM stage;
DROP TABLE stage;
COMMIT;
```

This commit provides transaction-local CTAS, SELECT and DROP through an extension
registry, RTE_FUNCTION markers and CustomScan readers/writers. Savepoint rollback,
owner checks, reader pins and retained-file accounting are included. Results add
no per-result pg_class, pg_attribute, pg_type or pg_depend rows, avoiding catalog
churn and the associated VACUUM work in pipelines with many short-lived stages.
Extension installation and temporary-namespace initialization still use catalogs.

Only built-in non-composite column types are supported. Catalog operations,
WITH NO DATA, ON COMMIT variants and EXPLAIN ANALYZE writes are unsupported.
Queries use the PostgreSQL planner. Each table consumes one workfile set per
writer, with at most 1,024 registered identities per session; the default shared
pool has 8,192 entries. Retained files remain charged after their handles close.
Cleanup is best-effort on filesystem failure. In autocommit a result disappears
immediately after CTAS. Append-only SQL INSERT is introduced by the next commit.
