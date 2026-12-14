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

-- Transactional catalogless metadata and immutable batch tails on QD and QEs.
SET optimizer = off;
SET catalogless.enable = on;
BEGIN;
CREATE TEMP TABLE cs_source AS SELECT g AS id FROM generate_series(1,100) g
DISTRIBUTED BY (id);
CREATE TEMP TABLE cs WITH (catalogless) AS SELECT 1 AS id DISTRIBUTED BY (id);
PREPARE cs_read AS SELECT array_agg(id ORDER BY id) FROM cs;
EXECUTE cs_read;
SAVEPOINT outer_save;
INSERT INTO cs VALUES (2);
SAVEPOINT inner_save;
INSERT INTO cs VALUES (3);
EXECUTE cs_read;
RELEASE inner_save;
ROLLBACK TO outer_save;
EXECUTE cs_read;
-- Reusing the tail's sequence must not revalidate a plan from an aborted state.
INSERT INTO cs VALUES (4);
EXECUTE cs_read;
ROLLBACK TO outer_save;
EXECUTE cs_read;
RELEASE outer_save;

-- A pre-existing cursor sees its old prefix across append and rollback.
DECLARE cs_old CURSOR FOR SELECT id FROM cs;
SAVEPOINT cursor_save;
INSERT INTO cs VALUES (5);
DECLARE cs_aborted CURSOR FOR SELECT id FROM cs ORDER BY id;
FETCH ALL FROM cs_aborted;
ROLLBACK TO cursor_save;
FETCH ALL FROM cs_old;
CLOSE cs_old;
RELEASE cursor_save;

-- First FETCH inside a savepoint must not give that savepoint reader ownership.
CREATE TEMP TABLE cs_cursor WITH (catalogless) AS
SELECT g AS id FROM generate_series(1,1000) g DISTRIBUTED BY (id);
DECLARE cs_lazy NO SCROLL CURSOR FOR SELECT id > 0 AS positive FROM cs_cursor;
SAVEPOINT first_fetch;
FETCH 1 FROM cs_lazy;
ROLLBACK TO first_fetch;
FETCH 1 FROM cs_lazy;
CLOSE cs_lazy;
RELEASE first_fetch;
DROP TABLE cs_cursor;

-- A dropped result can coexist with a new result having the same name.
SAVEPOINT drop_save;
DROP TABLE cs;
CREATE TEMP TABLE cs WITH (catalogless) AS SELECT 99 AS id DISTRIBUTED BY (id);
INSERT INTO cs VALUES (100);
EXECUTE cs_read;
ROLLBACK TO drop_save;
EXECUTE cs_read;
RELEASE drop_save;

-- Multiple hidden identities share one name. Undo must restore the right one.
SAVEPOINT first_name;
DROP TABLE cs;
CREATE TEMP TABLE cs WITH (catalogless) AS SELECT 11 AS id DISTRIBUTED BY (id);
SAVEPOINT second_name;
DROP TABLE cs;
CREATE TEMP TABLE cs WITH (catalogless) AS SELECT 22 AS id DISTRIBUTED BY (id);
ROLLBACK TO second_name;
DO $$ BEGIN
  IF (SELECT id FROM cs) IS DISTINCT FROM 11 THEN RAISE EXCEPTION 'lost intermediate binding'; END IF;
END $$;
DROP TABLE cs;
CREATE TEMP TABLE cs WITH (catalogless) AS SELECT 33 AS id DISTRIBUTED BY (id);
RELEASE second_name;
ROLLBACK TO first_name;
RELEASE first_name;
DO $$ BEGIN
  IF (SELECT id FROM cs) IS DISTINCT FROM 1 THEN RAISE EXCEPTION 'lost original binding'; END IF;
END $$;
SAVEPOINT create_save;
CREATE TEMP TABLE cs_new WITH (catalogless) AS SELECT 8 AS id DISTRIBUTED REPLICATED;
SAVEPOINT create_nested;
INSERT INTO cs_new VALUES (9);
RELEASE create_nested;
ROLLBACK TO create_save;
-- The aborted CREATE must release its name and all writer files.
CREATE TEMP TABLE cs_new WITH (catalogless) AS SELECT 10 AS id DISTRIBUTED RANDOMLY;
RELEASE create_save;
SELECT count(*) = 1 AS create_after_rollback_ok, sum(id) = 10 AS restored_rows_ok FROM cs_new;

-- Internal subtransactions on writer QEs must restore partial writes as well.
DO $$
BEGIN
  BEGIN
    INSERT INTO cs SELECT id + 10 FROM cs_source;
    RAISE EXCEPTION 'discard this append';
  EXCEPTION WHEN raise_exception THEN NULL;
  END;
  BEGIN
    INSERT INTO cs SELECT id / (id - 75) FROM cs_source;
  EXCEPTION WHEN division_by_zero THEN NULL;
  END;
  INSERT INTO cs VALUES (6);
END $$;
EXECUTE cs_read;
DO $$
BEGIN
  BEGIN
    DROP TABLE cs;
    CREATE TEMP TABLE cs WITH (catalogless) AS SELECT 20 AS id DISTRIBUTED REPLICATED;
    RAISE EXCEPTION 'restore old identity';
  EXCEPTION WHEN raise_exception THEN NULL;
  END;
END $$;
EXECUTE cs_read;

-- Committing a nested DROP must leave the name available after RELEASE.
SAVEPOINT commit_drop;
DROP TABLE cs_new;
RELEASE commit_drop;
CREATE TEMP TABLE cs_new WITH (catalogless) AS SELECT 11 AS id DISTRIBUTED BY (id);
SELECT * FROM cs_new;
DEALLOCATE cs_read;
COMMIT;

-- A cached INSERT is a utility node with INSERT status, including EXCEPTION.
BEGIN;
CREATE TEMP TABLE cs_loop WITH (catalogless) AS SELECT 0 AS id DISTRIBUTED BY (id);
DO $$
DECLARE n bigint;
BEGIN
  FOR i IN 1..16 LOOP
    BEGIN
      INSERT INTO cs_loop VALUES (i);
      GET DIAGNOSTICS n = ROW_COUNT;
      IF n <> 1 THEN RAISE EXCEPTION 'incorrect INSERT status'; END IF;
      IF i % 2 = 0 THEN RAISE division_by_zero; END IF;
    EXCEPTION WHEN division_by_zero THEN NULL;
    END;
  END LOOP;
END $$;
SELECT array_agg(id ORDER BY id) = ARRAY[0,1,3,5,7,9,11,13,15] AS loop_rollback_ok FROM cs_loop;
-- More than the old 1,024-batch limit, without growing the scan plan.
DO $$ BEGIN
  FOR i IN 1..1100 LOOP
    INSERT INTO cs_loop SELECT i WHERE false;
  END LOOP;
END $$;
INSERT INTO cs_loop VALUES (17);
SELECT count(*) = 10 AS many_batches_ok, sum(id) = 81 AS batch_contents_ok FROM cs_loop;
ROLLBACK;
RESET optimizer;
RESET catalogless.enable;
