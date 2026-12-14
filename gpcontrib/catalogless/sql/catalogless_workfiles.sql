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

-- All appends use one inter-transaction workfile on each participating segment.
SET optimizer = off;
SET catalogless.enable = on;
CREATE FUNCTION clw_entries() RETURNS SETOF record
AS '$libdir/gp_workfile_mgr', 'gp_workfile_mgr_cache_entries'
LANGUAGE C VOLATILE EXECUTE ON ALL SEGMENTS;
CREATE VIEW clw_usage AS
SELECT segid, count(*) AS sets, sum(numfiles) AS files, sum(bytes) AS bytes
FROM clw_entries() AS e(segid int, prefix text, bytes bigint, operation text,
                        slice int, sessionid int, commandid int, numfiles int)
WHERE operation = 'CataloglessTemp'
  AND sessionid = current_setting('gp_session_id')::int
GROUP BY segid;

SET gp_workfile_limit_files_per_query = 1;
BEGIN;
CREATE TEMP TABLE clw WITH (catalogless) AS SELECT 1 AS id DISTRIBUTED REPLICATED;
DO $$ BEGIN
  FOR i IN 2..40 LOOP INSERT INTO clw VALUES (i); END LOOP;
END $$;
SELECT bool_and(sets = 1 AND files = 1 AND bytes > 0) AS one_set_for_all_batches
FROM clw_usage;
DO $$ DECLARE before_bytes bigint;
BEGIN
  SELECT sum(bytes) INTO before_bytes FROM clw_usage;
  BEGIN
    INSERT INTO clw VALUES (41), (42);
    RAISE EXCEPTION 'rollback append';
  EXCEPTION WHEN raise_exception THEN NULL;
  END;
  IF before_bytes IS NULL OR before_bytes IS DISTINCT FROM (SELECT sum(bytes) FROM clw_usage) THEN
    RAISE EXCEPTION 'workfile bytes did not return to the saved value';
  END IF;
END $$;
SAVEPOINT tail;
INSERT INTO clw VALUES (41);
ROLLBACK TO tail;
RELEASE tail;
SELECT bool_and(sets = 1 AND files = 1) AS tail_charge_released FROM clw_usage;
SELECT count(*) = 40 AND sum(id) = 820 AS rows_preserved FROM clw;
SAVEPOINT drop_outer;
SAVEPOINT drop_inner;
DROP TABLE clw;
RELEASE drop_inner;
SELECT bool_and(files = 1) AS nested_drop_still_restorable FROM clw_usage;
ROLLBACK TO drop_outer;
SELECT count(*) = 40 AS nested_drop_restored FROM clw;
DROP TABLE clw;
RELEASE drop_outer;
SELECT count(*) = 0 AS top_release_freed_set FROM clw_usage;
COMMIT;
RESET gp_workfile_limit_files_per_query;

SET gp_workfile_limit_per_query = '32kB';
BEGIN;
CREATE TEMP TABLE clw WITH (catalogless) AS
SELECT repeat('x',10000) AS payload DISTRIBUTED REPLICATED;
INSERT INTO clw SELECT repeat('x',10000);
INSERT INTO clw SELECT repeat('x',10000);
DO $$ BEGIN
  BEGIN
    INSERT INTO clw SELECT repeat('x',10000);
    RAISE EXCEPTION 'byte limit was not enforced';
  EXCEPTION WHEN insufficient_resources THEN
    RAISE NOTICE 'retained byte count enforced';
  END;
END $$;
SELECT bool_and(files = 1 AND bytes > 30000 AND bytes < 32768)
AS failed_flush_charge_released FROM clw_usage;
SELECT count(*) = 3 AND sum(length(payload)) = 30000 AS byte_limit_rows_preserved FROM clw;
ROLLBACK;
RESET gp_workfile_limit_per_query;

SET temp_file_limit = '32kB';
BEGIN;
CREATE TEMP TABLE clw WITH (catalogless) AS
SELECT repeat('x',10000) AS payload DISTRIBUTED REPLICATED;
INSERT INTO clw SELECT repeat('x',10000);
INSERT INTO clw SELECT repeat('x',10000);
DO $$ BEGIN
  BEGIN
    INSERT INTO clw SELECT repeat('x',10000);
    RAISE EXCEPTION 'temp_file_limit was not enforced';
  EXCEPTION WHEN configuration_limit_exceeded THEN
    RAISE NOTICE 'retained temp_file_limit enforced';
  END;
END $$;
SELECT bool_and(files = 1 AND bytes > 30000 AND bytes < 32768)
AS temp_limit_rows_preserved FROM clw_usage;
DROP TABLE clw;
CREATE TEMP TABLE clw WITH (catalogless) AS
SELECT repeat('x',30000) AS payload DISTRIBUTED REPLICATED;
SELECT sum(length(payload)) = 30000 AS drop_released_temp_charge FROM clw;
ROLLBACK;
RESET temp_file_limit;
-- Keep charges across COMMIT. A failed append cannot spend or release
-- the previously committed prefix. A rolled-back DROP keeps it as well.
SET gp_workfile_limit_per_query = '32kB';
CREATE TEMP TABLE clw_session WITH (catalogless) AS
SELECT repeat('x', 20000) AS payload DISTRIBUTED REPLICATED;
DO $$
BEGIN
  BEGIN
    INSERT INTO clw_session SELECT repeat('y', 20000);
    RAISE EXCEPTION 'workfile charge was lost at COMMIT';
  EXCEPTION WHEN insufficient_resources THEN
    RAISE NOTICE 'committed workfile charge enforced';
  END;
END $$;
RESET gp_workfile_limit_per_query;
SET temp_file_limit = '32kB';
DO $$
BEGIN
  BEGIN
    INSERT INTO clw_session SELECT repeat('y', 20000);
    RAISE EXCEPTION 'temp file charge was lost at COMMIT';
  EXCEPTION WHEN configuration_limit_exceeded THEN
    RAISE NOTICE 'committed temp file charge enforced';
  END;
END $$;
RESET temp_file_limit;
BEGIN;
DROP TABLE clw_session;
ROLLBACK;
INSERT INTO clw_session VALUES ('ok');
DO $$
BEGIN
  IF (SELECT sum(length(payload)) FROM clw_session) IS DISTINCT FROM 20002 OR
     (SELECT bool_and(files = 1 AND bytes BETWEEN 20002 AND 21000)
        FROM clw_usage) IS DISTINCT FROM true THEN
    RAISE EXCEPTION 'unexpected workfile accounting after rollback';
  END IF;
END $$;
DROP TABLE clw_session;
SELECT count(*) = 0 AS no_retained_charges FROM clw_usage;
DROP VIEW clw_usage;
DROP FUNCTION clw_entries();
RESET optimizer;
RESET catalogless.enable;
