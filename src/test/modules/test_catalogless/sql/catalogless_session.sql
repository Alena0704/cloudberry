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

-- No BEGIN around CTAS. A second statement must see the committed result.
\pset format unaligned
\pset tuples_only on
SET optimizer = off;
-- Disabled EXPLAIN must leave the session without a temporary schema.
SET catalogless.enable = off;
EXPLAIN CREATE TEMP TABLE cls_disabled WITH (catalogless) AS SELECT 1 AS i;
SELECT pg_my_temp_schema() = 0;
SET catalogless.enable = on;
SET gp_enable_direct_dispatch = on;
CREATE TEMP TABLE cls WITH (catalogless) AS
SELECT i FROM generate_series(1,3) i DISTRIBUTED BY (i);
-- Both successful planning and a planner error must restore the session GUC.
SHOW gp_enable_direct_dispatch;
EXPLAIN SELECT 1 / 0 FROM cls;
SHOW gp_enable_direct_dispatch;
RESET gp_enable_direct_dispatch;
PREPARE cls_read AS SELECT array_agg(i ORDER BY i) FROM cls;
PREPARE cls_add(int) AS INSERT INTO cls VALUES ($1);
EXECUTE cls_read;
EXECUTE cls_add(4);
EXECUTE cls_read;
INSERT INTO cls SELECT i + 4 FROM cls;
EXECUTE cls_read;
SELECT to_regclass('pg_temp.cls') IS NULL;

-- Only the suffix added in this transaction is lost.
BEGIN;
INSERT INTO cls VALUES (9);
SAVEPOINT s;
INSERT INTO cls VALUES (10);
RELEASE s;
EXECUTE cls_read;
ROLLBACK;
EXECUTE cls_read;

-- Undo a top-level DROP and a new identity, including a released subxact.
BEGIN;
DROP TABLE cls;
CREATE TEMP TABLE cls WITH (catalogless) AS SELECT 42 AS i DISTRIBUTED REPLICATED;
EXECUTE cls_read;
ROLLBACK;
EXECUTE cls_read;
BEGIN;
SAVEPOINT s;
DROP TABLE cls;
RELEASE s;
ROLLBACK;
EXECUTE cls_add(9);
EXECUTE cls_read;
DEALLOCATE cls_read;
DEALLOCATE cls_add;

-- A held portal materializes the remainder at commit.
BEGIN;
DECLARE cls_hold CURSOR WITH HOLD FOR SELECT i FROM cls WHERE i <= 3 ORDER BY i;
FETCH 1 FROM cls_hold;
COMMIT;
FETCH ALL FROM cls_hold;
CLOSE cls_hold;

-- A live reader must stop DISCARD TEMP before core clears the namespace.
CREATE TEMP TABLE cls_heap AS SELECT 17 AS i DISTRIBUTED BY (i);
BEGIN;
DECLARE cls_busy CURSOR FOR SELECT i FROM cls ORDER BY i;
SAVEPOINT before_discard;
DISCARD TEMP;
ROLLBACK TO before_discard;
FETCH 2 FROM cls_busy;
CLOSE cls_busy;
COMMIT;
SELECT i FROM cls_heap;
-- An ordinary distributed plan may run on a writer QE too.
DO $$
BEGIN
  BEGIN
    INSERT INTO cls_heap
      SELECT i + length(pg_catalog.gp_catalogless_discard_internal()::text) FROM cls_heap;
    RAISE EXCEPTION 'user query discarded writer state';
  EXCEPTION WHEN feature_not_supported THEN
    IF SQLERRM NOT LIKE '%catalogless_discard_internal%' THEN RAISE; END IF;
  END;
  BEGIN
    PERFORM pg_catalog.gp_catalogless_drop_internal('missing', 1) FROM cls_heap;
    RAISE EXCEPTION 'user query entered the internal drop function';
  EXCEPTION WHEN feature_not_supported THEN
    IF SQLERRM NOT LIKE '%catalogless_drop_internal%' THEN RAISE; END IF;
  END;
END $$;
SELECT count(*) FROM cls;
DROP TABLE cls_heap;

-- The coordinator rejects user PREPARE before the pre-prepare callback.
BEGIN;
INSERT INTO cls VALUES (88);
PREPARE TRANSACTION 'catalogless_session_prepare';
ROLLBACK;
SELECT count(*), sum(i) FROM cls;

-- Exercise all actions together, including empty readers after DELETE ROWS.
BEGIN;
CREATE TEMP TABLE cls_keep WITH (catalogless) ON COMMIT PRESERVE ROWS AS
SELECT * FROM cls DISTRIBUTED RANDOMLY;
CREATE TEMP TABLE cls_empty WITH (catalogless) ON COMMIT DELETE ROWS AS
SELECT * FROM cls DISTRIBUTED REPLICATED;
CREATE TEMP TABLE cls_short WITH (catalogless) ON COMMIT DROP AS
SELECT * FROM cls DISTRIBUTED BY (i);
PREPARE cls_empty_read AS SELECT count(*), sum(i) FROM cls_empty;
EXECUTE cls_empty_read;
SELECT count(*) FROM cls_short;
COMMIT;
SELECT count(*), sum(i) FROM cls_keep;
EXECUTE cls_empty_read;
SELECT * FROM cls_short;
BEGIN;
INSERT INTO cls_empty SELECT * FROM cls_empty;
INSERT INTO cls_empty VALUES (10), (11);
EXECUTE cls_empty_read;
ROLLBACK;
EXECUTE cls_empty_read;
BEGIN;
INSERT INTO cls_empty VALUES (12);
EXECUTE cls_empty_read;
COMMIT;
EXECUTE cls_empty_read;
DEALLOCATE cls_empty_read;

-- Top-level abort of a new result must release its name.
BEGIN;
CREATE TEMP TABLE cls_new WITH (catalogless) AS SELECT 1 AS i DISTRIBUTED REPLICATED;
ROLLBACK;
CREATE TEMP TABLE cls_new WITH (catalogless) AS SELECT 2 AS i DISTRIBUTED REPLICATED;
SELECT * FROM cls_new;
DROP TABLE cls_new;
SET catalogless.enable = off;
-- A collision cannot bypass the creation switch. Ordinary CTAS still skips.
CREATE TEMP TABLE cls_heap USING heap AS SELECT 17 AS i DISTRIBUTED BY (i);
CREATE TEMP TABLE IF NOT EXISTS cls_heap WITH (catalogless) AS SELECT 1/0 AS i;
EXPLAIN CREATE TEMP TABLE IF NOT EXISTS cls WITH (catalogless) AS SELECT 1/0 AS i;
CREATE TEMP TABLE IF NOT EXISTS cls_heap WITH (catalogless=false) AS SELECT 1/0 AS i;
SELECT i FROM cls_heap;
DROP TABLE cls_heap;
SELECT count(*) FROM cls;
SET catalogless.enable = on;
BEGIN;
DISCARD TEMP;
ROLLBACK;
SELECT count(*) FROM cls;
INSERT INTO cls VALUES (10);
SELECT count(*) FROM cls;
DISCARD TEMP;
CREATE TEMP TABLE cls WITH (catalogless) AS SELECT 20 AS i DISTRIBUTED REPLICATED;
SELECT * FROM cls;
-- Direct calls must not silently clear the session.
SELECT pg_catalog.gp_catalogless_discard_internal();
SELECT * FROM cls;
DISCARD ALL;
SET catalogless.enable = on;
CREATE TEMP TABLE cls WITH (catalogless) AS SELECT 30 AS i DISTRIBUTED REPLICATED;
SELECT * FROM cls;
DROP TABLE cls;
RESET catalogless.enable;
RESET optimizer;
