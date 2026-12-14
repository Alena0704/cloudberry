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

-- Extension paths: qualified names, composite values and EXPLAIN.
SET optimizer = off;
SET catalogless.enable = on;
BEGIN;
CREATE TEMP TABLE ce WITH (catalogless) AS
SELECT g AS id, 'v' || g AS payload FROM generate_series(1,3) g DISTRIBUTED BY (id);
CREATE TEMP TABLE ce_heap AS SELECT * FROM ce DISTRIBUTED BY (id);
SELECT sum(ce.id) = 6 AS qualified_column_ok FROM pg_temp.ce;
DO $$
DECLARE
  virtual_rows text[];
  heap_rows text[];
BEGIN
  SELECT array_agg(row_to_json(c)::text ORDER BY c.a) INTO virtual_rows FROM ce c(a,b);
  SELECT array_agg(row_to_json(c)::text ORDER BY c.a) INTO heap_rows FROM ce_heap c(a,b);
  IF virtual_rows IS DISTINCT FROM heap_rows THEN
    RAISE EXCEPTION 'whole-row aliases differ: % / %', virtual_rows, heap_rows;
  END IF;
  SELECT array_agg(row_to_json(c)::text ORDER BY g) INTO virtual_rows
  FROM generate_series(1,4) g LEFT JOIN ce c ON c.id=g;
  SELECT array_agg(row_to_json(c)::text ORDER BY g) INTO heap_rows
  FROM generate_series(1,4) g LEFT JOIN ce_heap c ON c.id=g;
  IF virtual_rows IS DISTINCT FROM heap_rows THEN
    RAISE EXCEPTION 'whole-row outer join differs: % / %', virtual_rows, heap_rows;
  END IF;
END $$;
PREPARE ce_append(int) AS INSERT INTO ce VALUES ($1, 'prepared');
DO $$
DECLARE
  command text;
  line text;
  plan text;
BEGIN
  FOREACH command IN ARRAY ARRAY[
    'EXPLAIN INSERT INTO ce VALUES (4, ''plain'')',
    'EXPLAIN EXECUTE ce_append(4)',
    'EXPLAIN (BUFFERS, FORMAT JSON) EXECUTE ce_append(4)'
  ] LOOP
    plan := '';
    FOR line IN EXECUTE command LOOP
      plan := plan || line;
    END LOOP;
    IF plan LIKE '%Utility statements have no plan%' OR plan NOT LIKE '%Plan%' AND plan NOT LIKE '%Result%' THEN
      RAISE EXCEPTION 'missing source plan for %: %', command, plan;
    END IF;
  END LOOP;
  FOREACH command IN ARRAY ARRAY[
    'EXPLAIN ANALYZE INSERT INTO ce VALUES (4, ''plain'')',
    'EXPLAIN ANALYZE EXECUTE ce_append(4)',
    'EXPLAIN ANALYZE CREATE TEMP TABLE ce_explain WITH (catalogless) AS SELECT 1 AS id DISTRIBUTED RANDOMLY'
  ] LOOP
    BEGIN
      EXECUTE command;
      RAISE EXCEPTION 'EXPLAIN ANALYZE unexpectedly accepted: %', command;
    EXCEPTION WHEN feature_not_supported THEN NULL;
    END;
  END LOOP;
  IF (SELECT count(*) FROM ce) <> 3 THEN
    RAISE EXCEPTION 'EXPLAIN changed the result';
  END IF;
END $$;
EXECUTE ce_append(4);
DEALLOCATE ce_append;
SELECT count(*) = 4 AS prepared_write_ok FROM ce;
DO $$
BEGIN
  BEGIN
    PERFORM * FROM catalogless.catalogless_scan(0, 'missing') AS t(id int);
    RAISE EXCEPTION 'invalid marker identity was accepted';
  EXCEPTION WHEN undefined_table THEN NULL;
  END;
  BEGIN
    PERFORM catalogless.catalogless_drop_internal('ce', 1);
    RAISE EXCEPTION 'internal drop was accepted on the coordinator';
  EXCEPTION WHEN feature_not_supported THEN NULL;
  END;
END $$;
-- Persisted expressions must never retain transaction-local identities.
CREATE TABLE public.cl_guard(id int) DISTRIBUTED BY (id);
INSERT INTO public.cl_guard VALUES (91);
CREATE TEMP TABLE cl_guard WITH (catalogless) AS SELECT 7 AS id DISTRIBUTED BY (id);
CREATE TEMP TABLE cl_other(id int) DISTRIBUTED BY (id);
SAVEPOINT forbidden_copy;
COPY cl_guard TO STDOUT;
ROLLBACK TO forbidden_copy;
RELEASE forbidden_copy;
DO $test$
DECLARE cmd text;
BEGIN
  FOREACH cmd IN ARRAY ARRAY[
    'CREATE FUNCTION cl_bad() RETURNS bigint LANGUAGE SQL BEGIN ATOMIC SELECT count(*) FROM cl_guard; END',
    'CREATE FUNCTION cl_bad() RETURNS void LANGUAGE SQL BEGIN ATOMIC INSERT INTO cl_guard VALUES (5); END',
    'CREATE POLICY cl_policy ON public.cl_guard USING (EXISTS (SELECT 1 FROM cl_guard))',
    'CREATE RULE cl_also AS ON INSERT TO public.cl_guard DO ALSO INSERT INTO cl_guard VALUES (9)',
    'CREATE RULE cl_instead AS ON INSERT TO public.cl_guard DO INSTEAD INSERT INTO cl_guard VALUES (9)',
    'TRUNCATE cl_guard', 'ALTER TABLE cl_guard ADD COLUMN wrong int',
    'COMMENT ON TABLE cl_guard IS ''wrong''', 'COMMENT ON COLUMN cl_guard.id IS ''wrong''',
    'CREATE TEMP TABLE cl_like (LIKE cl_guard) DISTRIBUTED RANDOMLY',
    'LOCK TABLE cl_guard', 'GRANT SELECT ON cl_guard TO PUBLIC',
    'UPDATE cl_guard SET id = 0', 'DELETE FROM cl_guard',
    'CREATE VIEW cl_bad_view AS SELECT * FROM cl_guard',
    'CREATE MATERIALIZED VIEW cl_bad_mv AS SELECT * FROM cl_guard DISTRIBUTED RANDOMLY'
  ] LOOP
    BEGIN
      EXECUTE cmd;
      RAISE EXCEPTION 'accepted %', cmd;
    EXCEPTION WHEN feature_not_supported THEN
      IF SQLERRM NOT LIKE '%catalogless%' THEN RAISE; END IF;
    END;
  END LOOP;
  FOREACH cmd IN ARRAY ARRAY[
    'CREATE TEMP TABLE cl_guard(id int) DISTRIBUTED BY (id)',
    'CREATE TEMP TABLE cl_guard AS SELECT 1 AS id DISTRIBUTED RANDOMLY',
    'CREATE INDEX cl_guard ON cl_other(id)',
    'ALTER TABLE cl_other RENAME TO cl_guard'
  ] LOOP
    BEGIN
      EXECUTE cmd;
      RAISE EXCEPTION 'accepted %', cmd;
    EXCEPTION WHEN duplicate_table THEN NULL;
    END;
  END LOOP;
  BEGIN
    PERFORM pg_temp.cl_guard.id FROM pg_temp.cl_guard;
    RAISE EXCEPTION 'unexpected three-part column reference';
  EXCEPTION WHEN undefined_table THEN NULL;
  END;
  BEGIN
    PERFORM 1 FROM cl_guard, public.cl_guard;
    RAISE EXCEPTION 'expected a name conflict without aliases';
  EXCEPTION WHEN duplicate_alias THEN NULL;
  END;
  IF (SELECT c.id + p.id FROM cl_guard c, public.cl_guard p) <> 98 THEN
    RAISE EXCEPTION 'aliased sources resolved incorrectly';
  END IF;
  IF (SELECT id FROM cl_guard) <> 7 OR (SELECT id FROM public.cl_guard) <> 91
     OR to_regclass('cl_guard') IS DISTINCT FROM 'public.cl_guard'::regclass
     OR to_regclass('pg_temp.cl_guard') IS NOT NULL THEN
    RAISE EXCEPTION 'incorrect shadowing or regclass lookup';
  END IF;
  IF (WITH cl_guard AS (SELECT 99 AS id) SELECT id FROM cl_guard) <> 99
     OR (WITH cl_guard AS (SELECT 88 AS id) SELECT (SELECT id FROM cl_guard)) <> 88 THEN
    RAISE EXCEPTION 'CTE did not shadow catalogless name';
  END IF;
END $test$;
INSERT INTO cl_other SELECT id FROM cl_guard;
UPDATE cl_other SET id = c.id + 1 FROM cl_guard c WHERE cl_other.id = c.id;
DELETE FROM cl_other USING cl_guard c WHERE cl_other.id = c.id + 1;
DO $$ BEGIN
  IF EXISTS (SELECT FROM cl_other) THEN RAISE EXCEPTION 'wrong DML source'; END IF;
END $$;
PREPARE cl_again AS SELECT id FROM cl_guard;
EXECUTE cl_again;
DROP TABLE cl_guard;
CREATE TEMP TABLE cl_guard WITH (catalogless) AS SELECT 22 AS id DISTRIBUTED BY (id);
EXECUTE cl_again;
DEALLOCATE cl_again;
ROLLBACK;
RESET optimizer;
RESET catalogless.enable;
