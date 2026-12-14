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

-- Append-only INSERT writes new immutable batches with the original policy.
SET optimizer = off;
SET catalogless.enable = on;
BEGIN;
CREATE TEMP TABLE ci_heap AS
  SELECT g AS id, g % 13 AS k, 'initial'::text AS payload
  FROM generate_series(1,1000) g DISTRIBUTED BY (id);
CREATE TEMP TABLE ci WITH (catalogless) ON COMMIT DROP AS
  SELECT * FROM ci_heap DISTRIBUTED BY (id);
INSERT INTO ci VALUES (1001, 0, 'a'), (1002, 1, 'b');
INSERT INTO ci_heap VALUES (1001, 0, 'a'), (1002, 1, 'b');
INSERT INTO ci (payload, id) VALUES ('reordered', 1003);
INSERT INTO ci_heap (payload, id) VALUES ('reordered', 1003);
INSERT INTO ci VALUES (1004);
INSERT INTO ci_heap VALUES (1004);
INSERT INTO ci DEFAULT VALUES;
INSERT INTO ci_heap DEFAULT VALUES;
WITH source AS (SELECT g FROM generate_series(1005,2000) g)
INSERT INTO ci SELECT g, g % 13, 'select' FROM source;
WITH source AS (SELECT g FROM generate_series(1005,2000) g)
INSERT INTO ci_heap SELECT g, g % 13, 'select' FROM source;
-- Self-read sees precisely the batches that existed before this command.
INSERT INTO ci SELECT * FROM ci WHERE id <= 10;
INSERT INTO ci_heap SELECT * FROM ci_heap WHERE id <= 10;
INSERT INTO ci SELECT * FROM ci WHERE false;
SELECT count(*) = 0 AS contents_match FROM (
  (SELECT * FROM ci EXCEPT ALL SELECT * FROM ci_heap)
  UNION ALL
  (SELECT * FROM ci_heap EXCEPT ALL SELECT * FROM ci)
) d;
SELECT count(*) = 2030 AS colocated_join_ok FROM ci JOIN ci_heap USING (id);
SELECT count(*) = 0 AS correlated_after_insert_ok FROM (
  SELECT a.k, (SELECT count(*) FROM ci b WHERE b.k=a.k) AS n
  FROM (SELECT DISTINCT k FROM ci WHERE k IS NOT NULL) a
  EXCEPT SELECT k, count(*) FROM ci_heap WHERE k IS NOT NULL GROUP BY k
) d;
PREPARE ci_read AS SELECT count(*) FROM ci;
EXECUTE ci_read;
PREPARE ci_insert(int, text) AS INSERT INTO ci(id, payload) VALUES ($1, $2);
EXECUTE ci_insert(2001, 'prepared1');
EXECUTE ci_read;
EXECUTE ci_insert(2002, 'prepared2');
EXECUTE ci_read;
-- An open cursor retains its old prefix of immutable batches.
DECLARE ci_cursor CURSOR FOR SELECT count(*) FROM ci;
INSERT INTO ci VALUES (2003, 1, 'after cursor');
FETCH ALL FROM ci_cursor;
CLOSE ci_cursor;
SELECT count(*) FROM ci;
DEALLOCATE ci_insert;
DEALLOCATE ci_read;
-- Verify the catalog remains empty after multiple INSERTs.
SELECT count(*) = 0 AS no_coordinator_catalog_row FROM pg_class WHERE relname='ci';
SELECT count(*) = 0 AS no_segment_catalog_row FROM gp_dist_random('pg_class') WHERE relname='ci';
COMMIT;
SELECT * FROM ci;

BEGIN;
CREATE TEMP TABLE ci_replicated WITH (catalogless) AS
  SELECT 1 AS id DISTRIBUTED REPLICATED;
INSERT INTO ci_replicated VALUES (2), (3);
INSERT INTO ci_replicated SELECT g FROM generate_series(4,100) g;
INSERT INTO ci_replicated SELECT * FROM ci_replicated WHERE id <= 10;
SELECT count(*) = 110 AS replicated_count_ok, sum(id) = 5105 AS replicated_sum_ok
FROM ci_replicated;
CREATE TEMP TABLE ci_random WITH (catalogless) AS
  SELECT 1 AS id DISTRIBUTED RANDOMLY;
INSERT INTO ci_random SELECT * FROM ci_replicated;
SELECT count(*) = 111 AS random_count_ok, sum(id) = 5106 AS random_sum_ok
FROM ci_random;
ROLLBACK;

-- Append flattens out-of-line values just like the initial CTAS.
BEGIN;
CREATE TEMP TABLE ci_source(id int, payload text) DISTRIBUTED BY (id);
ALTER TABLE ci_source ALTER COLUMN payload SET STORAGE EXTERNAL;
INSERT INTO ci_source
SELECT g, (SELECT string_agg(md5(n::text), '') FROM generate_series(1,2000) n)
FROM generate_series(1,100) g;
CREATE TEMP TABLE ci_toast WITH (catalogless) AS
SELECT * FROM ci_source WHERE false DISTRIBUTED BY (id);
INSERT INTO ci_toast SELECT * FROM ci_source;
TRUNCATE ci_source;
SELECT count(*) = 100 AS toast_count_ok, min(length(payload)) = 64000 AS toast_length_ok,
       count(DISTINCT md5(payload)) = 1 AS toast_checksum_ok FROM ci_toast;
DROP TABLE ci_toast;
CREATE TEMP TABLE ci_toast WITH (catalogless) AS SELECT 1 AS id DISTRIBUTED BY (id);
INSERT INTO ci_toast VALUES (2);
SELECT count(*) = 2 AS recreate_ok FROM ci_toast;
ROLLBACK;

-- Assignment coercions, explicit columns and clean unsupported-operation errors.
BEGIN;
CREATE TEMP TABLE ci_types WITH (catalogless) AS
SELECT 1::int AS id, 'ab'::varchar(3) AS v, 1.25::numeric(4,2) AS n,
       ARRAY[1,2] AS a DISTRIBUTED BY (id);
INSERT INTO ci_types VALUES (2, 'xyz', 2, ARRAY[3,4]);
INSERT INTO ci_types(v,id,n) VALUES (DEFAULT,3,DEFAULT), ('q',4,4.125);
SELECT * FROM ci_types ORDER BY id;
SAVEPOINT invalid;
INSERT INTO no_such_database.pg_temp.ci_types(id) VALUES (9);
ROLLBACK TO invalid;
INSERT INTO ci_types (id,id) VALUES (1,2);
ROLLBACK TO invalid;
INSERT INTO ci_types (missing) VALUES (1);
ROLLBACK TO invalid;
INSERT INTO ci_types (id) SELECT 'text'::text;
ROLLBACK TO invalid;
INSERT INTO ci_types (id,v) VALUES (1);
ROLLBACK TO invalid;
INSERT INTO ci_types VALUES (1,2,3,4,5);
ROLLBACK TO invalid;
INSERT INTO ci_types(id) VALUES (5) RETURNING id;
ROLLBACK TO invalid;
INSERT INTO ci_types(id) VALUES (5) ON CONFLICT DO NOTHING;
ROLLBACK TO invalid;
INSERT INTO ci_types(id) VALUES (5);
ROLLBACK TO invalid;
SELECT count(*) = 4 AS failed_commands_unchanged FROM ci_types;
RELEASE invalid;
ROLLBACK;
-- Source expressions can use different collations from the target columns.
BEGIN;
CREATE TEMP TABLE ci_collate_c WITH (catalogless) AS
SELECT 'a'::text COLLATE "C" AS n DISTRIBUTED BY (n);
INSERT INTO ci_collate_c VALUES ('b');
INSERT INTO ci_collate_c VALUES ('c'), ('d');
INSERT INTO ci_collate_c SELECT relname FROM pg_class WHERE oid = 'pg_class'::regclass;
PREPARE ci_collate_insert(text) AS INSERT INTO ci_collate_c SELECT $1;
EXECUTE ci_collate_insert('e');
DEALLOCATE ci_collate_insert;
SELECT array_agg(n ORDER BY n) = ARRAY['a','b','c','d','e','pg_class'] AS c_values_ok,
       bool_and(pg_collation_for(n)::regcollation = '"C"'::regcollation) AS c_collation_ok
FROM ci_collate_c;
CREATE TEMP TABLE ci_collate_default WITH (catalogless) AS
SELECT 'a'::text AS n DISTRIBUTED BY (n);
INSERT INTO ci_collate_default VALUES ('b'::text COLLATE "C");
INSERT INTO ci_collate_default SELECT relname FROM pg_class WHERE oid = 'pg_class'::regclass;
INSERT INTO ci_collate_default SELECT n FROM ci_collate_c WHERE n = 'e';
SELECT array_agg(n ORDER BY n) = ARRAY['a','b','e','pg_class'] AS default_values_ok,
       bool_and(pg_collation_for(n)::regcollation = '"default"'::regcollation) AS default_collation_ok
FROM ci_collate_default;
ROLLBACK;

-- Publish a batch after completion, including SELECTs nested in source functions.
BEGIN;
CREATE TEMP TABLE ci_nested WITH (catalogless) AS
  SELECT g AS id FROM generate_series(1,2) g DISTRIBUTED BY (id);
CREATE FUNCTION ci_nested_count() RETURNS SETOF int AS $$
BEGIN
  RETURN NEXT (SELECT count(*)::int FROM ci_nested);
END;
$$ LANGUAGE plpgsql VOLATILE EXECUTE ON INITPLAN;
-- INITPLAN runs on the QD, where nested SQL can dispatch distributed reads.
-- COORDINATOR below a Motion runs on an entry QE, as for ordinary CTAS.
INSERT INTO ci_nested SELECT * FROM ci_nested_count();
SELECT array_agg(id ORDER BY id) = ARRAY[1,2,2] AS nested_read_snapshot_ok FROM ci_nested;
CREATE FUNCTION ci_nested_append() RETURNS SETOF int AS $$
BEGIN
  INSERT INTO ci_nested VALUES (9);
  RETURN NEXT 9;
END;
$$ LANGUAGE plpgsql VOLATILE EXECUTE ON INITPLAN;
INSERT INTO ci_nested SELECT * FROM ci_nested_append();
ROLLBACK;

-- SPI returns CTAS row counts. Like CTAS, it leaves FOUND unchanged.
BEGIN;
CREATE TEMP TABLE ci_spi WITH (catalogless) AS
  SELECT 0 AS id DISTRIBUTED BY (id);
DO $$
DECLARE
  n bigint;
BEGIN
  FOR i IN 1..8 LOOP
    INSERT INTO ci_spi VALUES (i);
    GET DIAGNOSTICS n = ROW_COUNT;
    IF FOUND OR n <> 1 THEN
      RAISE EXCEPTION 'incorrect INSERT status: FOUND %, ROW_COUNT %', FOUND, n;
    END IF;
  END LOOP;
  PERFORM 1;
  INSERT INTO ci_spi SELECT id FROM ci_spi WHERE false;
  GET DIAGNOSTICS n = ROW_COUNT;
  IF NOT FOUND OR n <> 0 THEN
    RAISE EXCEPTION 'incorrect empty INSERT status';
  END IF;
  EXECUTE 'INSERT INTO ci_spi SELECT $1' USING 9;
  GET DIAGNOSTICS n = ROW_COUNT;
  IF n <> 1 THEN
    RAISE EXCEPTION 'incorrect dynamic INSERT row count';
  END IF;
END $$;
SELECT count(*) = 10 AS spi_count_ok, sum(id) = 45 AS spi_sum_ok FROM ci_spi;
-- Unknown literals and parameters use the target's assignment coercion.
INSERT INTO ci_spi SELECT '10';
PREPARE ci_unknown AS INSERT INTO ci_spi SELECT $1;
EXECUTE ci_unknown('11');
EXECUTE ci_unknown('12');
DEALLOCATE ci_unknown;
SELECT count(*) = 13 AS inferred_types_ok, sum(id) = 78 AS inferred_sum_ok FROM ci_spi;
ROLLBACK;

-- INSERT must not invoke DDL event triggers used by ordinary CTAS.
BEGIN;
CREATE TEMP TABLE ci_event WITH (catalogless) AS SELECT 1 AS id DISTRIBUTED BY (id);
CREATE FUNCTION ci_forbid_ddl() RETURNS event_trigger AS $$
BEGIN
  RAISE EXCEPTION 'unexpected DDL trigger during INSERT';
END;
$$ LANGUAGE plpgsql;
CREATE EVENT TRIGGER ci_ddl ON ddl_command_start EXECUTE FUNCTION ci_forbid_ddl();
INSERT INTO ci_event VALUES (2);
SELECT count(*) = 2 AS insert_is_dml FROM ci_event;
ROLLBACK;
RESET optimizer;

-- CTAS and INSERT must fall back even when the source has no catalogless RTE.
-- Keep this test usable in builds configured without ORCA.
DO $$
BEGIN
  IF gp_opt_version() NOT LIKE '%without ORCA%' THEN
    SET optimizer = on;
  END IF;
END $$;
BEGIN;
CREATE TEMP TABLE ci_fallback WITH (catalogless) AS
  SELECT 1 AS id DISTRIBUTED REPLICATED;
INSERT INTO ci_fallback VALUES (2), (3);
INSERT INTO ci_fallback SELECT * FROM ci_fallback;
SELECT count(*) = 6 AS fallback_count_ok, sum(id) = 12 AS fallback_sum_ok
FROM ci_fallback;
ROLLBACK;
RESET optimizer;
RESET catalogless.enable;
