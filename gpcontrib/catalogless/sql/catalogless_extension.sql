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

-- Extension paths: qualified names, composite values and extensible EXPLAIN.
SET optimizer = off;
SET catalogless.enable = on;
BEGIN;
CREATE TEMP TABLE ce WITH (catalogless) AS
SELECT g AS id, 'v' || g AS payload FROM generate_series(1,3) g DISTRIBUTED BY (id);
CREATE TEMP TABLE ce_heap AS SELECT * FROM ce DISTRIBUTED BY (id);
SELECT sum(pg_temp.ce.id) = 6 AS qualified_column_ok FROM pg_temp.ce;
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
ROLLBACK;
RESET optimizer;
RESET catalogless.enable;
