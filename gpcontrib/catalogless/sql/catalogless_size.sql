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
SET optimizer = off;
SET catalogless.enable = on;

-- An empty row stream has a four-byte version and a four-byte marker.
SELECT count(*) AS nseg FROM gp_segment_configuration
WHERE role = 'p' AND content >= 0 \gset
CREATE TEMP TABLE cs_size WITH (catalogless)
AS SELECT 1 AS i WHERE false DISTRIBUTED REPLICATED;
SELECT catalogless.table_size('CS_SIZE') = 8 * :nseg;
DROP TABLE cs_size;
CREATE TEMP TABLE cs_size WITH (catalogless)
AS SELECT i FROM generate_series(1,1) i DISTRIBUTED REPLICATED;
SELECT catalogless.table_size('pg_temp.cs_size') AS before_size \gset
SELECT :before_size > 8 * :nseg;
BEGIN;
SAVEPOINT s;
DROP TABLE cs_size;
CREATE TEMP TABLE cs_size WITH (catalogless)
AS SELECT i FROM generate_series(1,2) i DISTRIBUTED REPLICATED;
SELECT catalogless.table_size('cs_size') > :before_size;
ROLLBACK TO s;
SELECT catalogless.table_size('cs_size') = :before_size;
ROLLBACK;
SELECT catalogless.table_size('cs_size') = :before_size;

-- Quoted names survive dispatch. DELETE ROWS releases the files at commit.
BEGIN;
CREATE TEMP TABLE "Size's.Table" WITH (catalogless)
ON COMMIT DELETE ROWS AS SELECT 1 AS i DISTRIBUTED BY (i);
SELECT catalogless.table_size('pg_temp."Size''s.Table"') > 0;
COMMIT;
SELECT catalogless.table_size('"Size''s.Table"');

-- Never report an ordinary table's size, even if it has the same name.
CREATE TABLE public.cs_size(i int) DISTRIBUTED BY (i);
SET search_path = public, pg_temp;
SELECT catalogless.table_size('cs_size');
SELECT catalogless.table_size('pg_temp.cs_size') = :before_size;
RESET search_path;
SET client_min_messages = warning;
CREATE ROLE regress_catalogless_size;
RESET client_min_messages;
SET ROLE regress_catalogless_size;
SELECT catalogless.table_size('cs_size');
RESET ROLE;
DROP ROLE regress_catalogless_size;
DROP TABLE pg_temp.cs_size, pg_temp."Size's.Table";
SELECT catalogless.table_size('cs_size');
DROP TABLE public.cs_size;
SELECT catalogless.table_size(NULL) IS NULL;
SELECT catalogless.catalogless_table_size_internal('cs_size', 1, 1);
RESET catalogless.enable;
RESET optimizer;
