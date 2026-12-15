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

-- Source and target handling with registered relation hooks.
SET catalogless.enable = on;
BEGIN;
CREATE TABLE public.cr_stage(i int, x int) DISTRIBUTED BY (i);
INSERT INTO public.cr_stage VALUES (1, 0);
CREATE TEMP TABLE cr_stage WITH (catalogless) AS
  SELECT 1 AS i, 7 AS x DISTRIBUTED BY (i);

-- Catalog lookups keep their OID semantics. Segment scans must never
-- read a hidden namesake implicitly. An explicit schema still works.
SAVEPOINT names;
SELECT x FROM gp_dist_random('cr_stage');
ROLLBACK TO names;
-- Name-only lookup must precede stored-definition and access checks.
CREATE VIEW cr_hidden AS SELECT x
  FROM gp_dist_random('cr_stage');
ROLLBACK TO names;
SELECT x FROM gp_dist_random('public.cr_stage');
SELECT 'cr_stage'::regclass = 'public.cr_stage'::regclass AS same_oid;
SELECT pg_relation_size('cr_stage') = pg_relation_size('public.cr_stage') AS same_size,
       has_table_privilege('cr_stage','SELECT') = has_table_privilege('public.cr_stage','SELECT') AS same_priv;
SET LOCAL search_path = public, pg_temp;
SELECT x FROM gp_dist_random('cr_stage');
ROLLBACK TO names;
RELEASE names;

-- A function alone gets no row mark. Check the original locking clause
-- in its own query, even when the outer command has no locking clause.
SAVEPOINT locks;
WITH locked AS (
  SELECT * FROM catalogless.catalogless_scan(1, 'cr_stage') f(i int, x int)
  FOR UPDATE
) SELECT * FROM locked;
ROLLBACK TO locks;
INSERT INTO public.cr_stage
  SELECT * FROM catalogless.catalogless_scan(1, 'cr_stage') f(i int, x int)
  FOR SHARE;
ROLLBACK TO locks;
INSERT INTO cr_stage
  SELECT * FROM catalogless.catalogless_scan(0 + 1, 'cr_stage') f(i int, x int)
  FOR NO KEY UPDATE;
ROLLBACK TO locks;
SELECT * FROM (
  SELECT * FROM ROWS FROM (generate_series(1, 1),
    catalogless.catalogless_scan(1, 'cr_stage') AS (i int, x int))
  FOR KEY SHARE
) sub;
ROLLBACK TO locks;
PREPARE cr_lock(int) AS INSERT INTO public.cr_stage
  SELECT * FROM catalogless.catalogless_scan($1, 'cr_stage') f(i int, x int)
  FOR UPDATE;
ROLLBACK TO locks;
RELEASE locks;

-- Ordinary functions stay usable. A lock on h does not apply to s.
SELECT i FROM generate_series(1, 1) g(i) FOR SHARE;
SELECT s.x FROM public.cr_stage h JOIN cr_stage s ON h.i = s.i FOR UPDATE OF h;

-- The CTE hides the source name, but cannot be the modification target.
WITH cr_stage AS (SELECT 2 AS i, 8 AS x)
INSERT INTO cr_stage SELECT * FROM cr_stage;
SELECT * FROM cr_stage ORDER BY i;
WITH cr_stage AS (SELECT 3 AS i)
SELECT r.a, r.b, c.i FROM pg_temp.cr_stage r(a, b)
JOIN LATERAL (SELECT i FROM cr_stage WHERE i > r.a) c ON true ORDER BY r.a;

-- A permanent target can read a catalogless source. Never fall through
-- to the permanent table for an unsupported, shadowed target.
MERGE INTO public.cr_stage t USING cr_stage s ON t.i = s.i
  WHEN MATCHED THEN UPDATE SET x = s.x
  WHEN NOT MATCHED THEN INSERT (i, x) VALUES (s.i, s.x);
SELECT * FROM public.cr_stage ORDER BY i;
SAVEPOINT guard;
MERGE INTO cr_stage t USING public.cr_stage s ON t.i = s.i
  WHEN MATCHED THEN UPDATE SET x = 0;
ROLLBACK TO guard;
SELECT * FROM public.cr_stage ORDER BY i;

-- Reanalysis must start from the original argument list and aliases.
PREPARE cr_append(int) AS WITH src AS (SELECT $1 AS k)
  INSERT INTO cr_stage SELECT v.a + src.k, v.b FROM cr_stage v(a,b), src;
EXECUTE cr_append(10);
SELECT * FROM cr_stage ORDER BY i;
DROP TABLE pg_temp.cr_stage;
CREATE TEMP TABLE cr_stage WITH (catalogless) AS
  SELECT 5 AS i, 19 AS x DISTRIBUTED BY (i);
EXECUTE cr_append(20);
SELECT * FROM cr_stage ORDER BY i;
DEALLOCATE cr_append;

-- Explicit marker calls bypass the RangeVar hook. Reject even folded
-- arguments while storing a query and when replacing an existing policy.
CREATE POLICY cr_policy ON public.cr_stage USING (true);
SAVEPOINT definitions;
ALTER POLICY cr_policy ON public.cr_stage USING
  (EXISTS (SELECT 1 FROM catalogless.catalogless_scan(0 + 1, 'cr_stage') s(i int, x int)));
ROLLBACK TO definitions;
CREATE FUNCTION cr_body() RETURNS bigint LANGUAGE SQL BEGIN ATOMIC
  SELECT count(*) FROM catalogless.catalogless_scan(1, 'cr_stage') s(i int, x int);
END;
ROLLBACK TO definitions;
CREATE VIEW cr_view AS
  SELECT * FROM catalogless.catalogless_scan(1, 'cr_stage') s(i int, x int);
ROLLBACK TO definitions;
CREATE MATERIALIZED VIEW cr_mat AS
  SELECT * FROM catalogless.catalogless_scan(1, 'cr_stage') s(i int, x int)
  DISTRIBUTED BY (i);
ROLLBACK;
RESET catalogless.enable;
