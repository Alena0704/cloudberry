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
CREATE TABLE public.pr_read(i int) DISTRIBUTED BY (i);
INSERT INTO public.pr_read VALUES (99);
CREATE TEMP TABLE pr_read WITH (catalogless) AS
  SELECT 7 AS i DISTRIBUTED BY (i);

\if :{?provider}
LOAD :'provider';
\endif

DO $$
BEGIN
  BEGIN
    INSERT INTO pr_read VALUES (42);
    RAISE EXCEPTION 'the second provider allowed INSERT';
  EXCEPTION WHEN feature_not_supported THEN
    IF SQLERRM <> 'cannot modify relation "pr_read" provided by an extension' THEN RAISE; END IF;
  END;
  IF (SELECT array_agg(i ORDER BY i) FROM public.pr_read) IS DISTINCT FROM ARRAY[99]
     OR (SELECT array_agg(i ORDER BY i) FROM pr_read) IS DISTINCT FROM ARRAY[7]
     OR (SELECT array_agg(i) FROM pr_shared) IS DISTINCT FROM ARRAY[99] THEN
    RAISE EXCEPTION 'a parser provider hid another provider or redirected the INSERT';
  END IF;

  BEGIN
    DELETE FROM pr_read;
    RAISE EXCEPTION 'the second provider allowed DELETE';
  EXCEPTION WHEN feature_not_supported THEN
    IF SQLERRM <> 'cannot modify relation "pr_read" provided by an extension' THEN RAISE; END IF;
  END;

  BEGIN
    PERFORM * FROM pr_read FOR SHARE;
    RAISE EXCEPTION 'a second provider bypassed the row lock check';
  EXCEPTION WHEN feature_not_supported THEN
    IF SQLERRM NOT LIKE '%catalogless temp table%' THEN RAISE; END IF;
  END;
END $$;
ROLLBACK;
