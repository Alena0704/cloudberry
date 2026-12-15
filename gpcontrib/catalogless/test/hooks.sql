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

-- Register a FROM-only provider after catalogless. The same test can also
-- run with the provider preloaded first, in which case omit the LOAD.
BEGIN;
SET LOCAL catalogless.enable = on;
CREATE TABLE public.cl_hook_target(i int) DISTRIBUTED BY (i);
INSERT INTO public.cl_hook_target VALUES (99);
CREATE TEMP TABLE cl_hook_target WITH (catalogless) AS
  SELECT 7 AS i DISTRIBUTED BY (i);

\if :{?provider}
LOAD :'provider';
\endif

INSERT INTO cl_hook_target VALUES (42);
DO $$
BEGIN
  IF (SELECT array_agg(i ORDER BY i) FROM public.cl_hook_target) IS DISTINCT FROM ARRAY[99]
     OR (SELECT array_agg(i ORDER BY i) FROM cl_hook_target) IS DISTINCT FROM ARRAY[7,42]
     OR (SELECT array_agg(i) FROM cl_hook_alias) IS DISTINCT FROM ARRAY[99] THEN
    RAISE EXCEPTION 'a parser provider hid another provider or redirected the INSERT';
  END IF;

  BEGIN
    DELETE FROM cl_hook_target;
    RAISE EXCEPTION 'a missing target callback allowed a permanent DELETE';
  EXCEPTION WHEN feature_not_supported THEN
    IF SQLERRM NOT LIKE '%catalogless temp table%' THEN RAISE; END IF;
  END;

  BEGIN
    PERFORM * FROM catalogless.catalogless_scan(0, 'cl_hook_target') f(i int) FOR SHARE;
    RAISE EXCEPTION 'a missing lock callback bypassed the marker check';
  EXCEPTION WHEN feature_not_supported THEN
    IF SQLERRM NOT LIKE '%catalogless temp table%' THEN RAISE; END IF;
  END;
END $$;
ROLLBACK;
