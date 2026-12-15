-- Licensed to the Apache Software Foundation (ASF) under one or more
-- contributor license agreements.  See the NOTICE file distributed with
-- this work for additional information regarding copyright ownership.
-- The ASF licenses this file to You under the Apache License, Version 2.0
-- (the "License"); you may not use this file except in compliance with
-- the License.  You may obtain a copy of the License at
--
--     http://www.apache.org/licenses/LICENSE-2.0
--
-- Unless required by applicable law or agreed to in writing, software
-- distributed under the License is distributed on an "AS IS" BASIS,
-- WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
-- See the License for the specific language governing permissions and
-- limitations under the License.

\pset format unaligned
\pset tuples_only on
BEGIN;
SET LOCAL catalogless.enable = on;
SET LOCAL gp_enable_direct_dispatch = on;
SET LOCAL plan_cache_mode = force_generic_plan;
DO $$
BEGIN
  IF gp_opt_version() NOT LIKE '%without ORCA%' THEN
    SET LOCAL optimizer = on;
    SET LOCAL optimizer_enable_direct_dispatch = on;
    SET LOCAL optimizer_enable_ctas = on;
  END IF;
END $$;

CREATE TEMP TABLE co_src AS
  SELECT i, i + 10 AS k FROM generate_series(1, 120) i DISTRIBUTED BY (i);
CREATE TEMP TABLE co_stage WITH (catalogless) AS
  SELECT * FROM co_src DISTRIBUTED BY (i);
CREATE TEMP TABLE co_copy WITH (catalogless) AS
  SELECT * FROM co_stage DISTRIBUTED RANDOMLY;

-- Require a real ORCA plan, even when the marker is the only distributed
-- input. A successful query with silent fallback would miss this regression.
DO $$
DECLARE
  q text;
  line text;
  plan text;
BEGIN
  IF gp_opt_version() LIKE '%without ORCA%' THEN
    RETURN;
  END IF;
  FOREACH q IN ARRAY ARRAY[
    'SELECT * FROM co_stage',
    'SELECT sum(k) FROM co_copy',
    'SELECT a.k FROM co_copy a JOIN co_src b USING (i) WHERE b.i = 17',
    'CREATE TEMP TABLE co_more WITH (catalogless) AS SELECT * FROM co_stage DISTRIBUTED BY (i)'
  ] LOOP
    plan := '';
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
      plan := plan || line || E'\n';
    END LOOP;
    IF plan NOT LIKE '%Optimizer: GPORCA%' OR
       plan NOT LIKE '%CataloglessRead%' OR plan LIKE '%Function Scan%' THEN
      RAISE EXCEPTION 'expected ORCA with a catalogless scan for %, got %', q, plan;
    END IF;
  END LOOP;
END $$;

-- Whole-row Vars need the composite slot provided by the PostgreSQL path.
SELECT s FROM co_stage s WHERE i = 17;
SELECT row_to_json(s) FROM co_stage s WHERE i = 17;
-- The scan must read all files even with a constant on a heap hash key.
SELECT count(*), sum(a.k) FROM co_copy a JOIN co_src b USING (i) WHERE b.i = 17;
SELECT count(*), sum(a.k) FROM co_copy a JOIN co_stage b USING (i);
PREPARE co_read AS SELECT count(*), sum(i), sum(k) FROM co_stage;
EXECUTE co_read;
SAVEPOINT before_change;
DROP TABLE co_stage;
CREATE TEMP TABLE co_stage WITH (catalogless) AS
  SELECT i + 120 AS i, k FROM co_copy DISTRIBUTED BY (i);
EXECUTE co_read;
ROLLBACK TO before_change;
EXECUTE co_read;
DEALLOCATE co_read;
SELECT count(*), (SELECT max(i) FROM co_copy) FROM co_stage;
SELECT count(*) FROM (SELECT i FROM co_stage UNION ALL SELECT i FROM co_copy) u;
-- Replicated inputs still use the policy-aware PostgreSQL path.
CREATE TEMP TABLE co_repl WITH (catalogless) AS
  SELECT i FROM co_src DISTRIBUTED REPLICATED;
SELECT count(*) FROM co_repl JOIN co_stage USING (i);
SELECT current_setting('gp_enable_direct_dispatch') = 'on' AND
  (gp_opt_version() LIKE '%without ORCA%' OR
   (current_setting('optimizer') = 'on' AND
    current_setting('optimizer_enable_direct_dispatch') = 'on'));
SET LOCAL optimizer = off;
SELECT count(*), sum(k) FROM co_copy;
ROLLBACK;
