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
SET catalogless.enable = on;
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS gp_debug_numsegments;
CREATE TABLE public.cl_spi(i int) DISTRIBUTED REPLICATED;
INSERT INTO public.cl_spi VALUES (99);

-- Return -1 only for the specific segment guard. Exercise a cached plan
-- as well as a fresh parse, and allow explicit catalog references.
CREATE FUNCTION public.cl_spi_read(mode int) RETURNS int LANGUAGE plpgsql VOLATILE AS $$
DECLARE n int;
BEGIN
  CASE mode
    WHEN 1 THEN SELECT i INTO n FROM cl_spi;
    WHEN 2 THEN EXECUTE 'SELECT i FROM cl_spi' INTO n;
    WHEN 3 THEN EXECUTE 'SELECT i FROM public.cl_spi' INTO n;
    WHEN 4 THEN EXECUTE 'SELECT i FROM pg_temp.cl_spi' INTO n;
  END CASE;
  RETURN n;
EXCEPTION WHEN feature_not_supported THEN
  IF SQLERRM <> 'cannot resolve catalogless temp table "cl_spi" in SQL parsed on a segment' THEN
    RAISE;
  END IF;
  RETURN -1;
END $$;

-- Give the QE a saved plan that reads the ordinary table before shadowing.
SELECT DISTINCT (cl_spi_read(1) = 99) FROM gp_dist_random('gp_id');
CREATE TEMP TABLE cl_spi WITH (catalogless) AS SELECT 7 AS i DISTRIBUTED BY (i);
SELECT cl_spi_read(1), cl_spi_read(2), cl_spi_read(3), cl_spi_read(4);
SELECT DISTINCT (cl_spi_read(1) = -1 AND cl_spi_read(2) = -1
                AND cl_spi_read(3) = 99 AND cl_spi_read(4) = -1)
  FROM gp_dist_random('gp_id');
-- A cached reader gang can retain the old path across SET LOCAL.
-- The coordinator honors the current path. A QE needs a qualified name.
SET search_path = public, pg_temp;
SELECT cl_spi_read(1);
SELECT DISTINCT (cl_spi_read(1) = -1 AND cl_spi_read(2) = -1 AND cl_spi_read(3) = 99)
  FROM gp_dist_random('gp_id');
BEGIN;
SET LOCAL search_path = pg_temp, public;
SELECT cl_spi_read(1);
SELECT DISTINCT (cl_spi_read(1) = -1 AND cl_spi_read(2) = -1 AND cl_spi_read(4) = -1)
  FROM gp_dist_random('gp_id');
ROLLBACK;
RESET search_path;

-- Restore an older binding after DROP, same-name CREATE and rollback.
BEGIN;
SAVEPOINT hidden;
DROP TABLE pg_temp.cl_spi;
SELECT DISTINCT (cl_spi_read(1) = 99) FROM gp_dist_random('gp_id');
CREATE TEMP TABLE cl_spi WITH (catalogless) AS SELECT 8 AS i DISTRIBUTED BY (i);
ROLLBACK TO hidden;
SELECT cl_spi_read(1);
SELECT DISTINCT (cl_spi_read(1) = -1 AND cl_spi_read(2) = -1) FROM gp_dist_random('gp_id');
COMMIT;
DROP TABLE pg_temp.cl_spi;

-- A one-segment policy must also guard names outside that policy, even
-- after DELETE ROWS has closed the last local file.
SELECT gp_debug_set_create_table_default_numsegments(1);
CREATE TEMP TABLE cl_spi WITH (catalogless) ON COMMIT DELETE ROWS AS
  SELECT 9 AS i DISTRIBUTED BY (i);
SELECT gp_debug_reset_create_table_default_numsegments();
SELECT count(*) FROM cl_spi;
SELECT DISTINCT (cl_spi_read(1) = -1 AND cl_spi_read(2) = -1
                AND cl_spi_read(3) = 99) FROM gp_dist_random('gp_id');
DISCARD TEMP;
SELECT DISTINCT (cl_spi_read(1) = 99 AND cl_spi_read(2) = 99) FROM gp_dist_random('gp_id');

CREATE TEMP TABLE cl_spi WITH (catalogless) ON COMMIT DROP AS
  SELECT 10 AS i DISTRIBUTED BY (i);
SELECT DISTINCT (cl_spi_read(1) = 99 AND cl_spi_read(2) = 99) FROM gp_dist_random('gp_id');
SELECT catalogless.catalogless_reserve_internal('cl_spi', 1, 1, 0);
DROP FUNCTION public.cl_spi_read(int);
DROP TABLE public.cl_spi;
RESET client_min_messages;
RESET catalogless.enable;
