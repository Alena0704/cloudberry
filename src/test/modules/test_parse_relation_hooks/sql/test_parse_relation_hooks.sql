LOAD 'test_parse_relation_hooks';
CREATE FUNCTION test_set_provider(writable boolean, enabled boolean)
RETURNS void AS '$libdir/test_parse_relation_hooks', 'test_set_provider'
LANGUAGE C STRICT;
CREATE FUNCTION test_parse_enr(text)
RETURNS boolean AS '$libdir/test_parse_relation_hooks', 'test_parse_enr'
LANGUAGE C STRICT;

CREATE TABLE public.pr_shared(i int) DISTRIBUTED BY (i);
CREATE TABLE public.pr_read(i int) DISTRIBUTED BY (i);
CREATE TABLE public.pr_write(i int) DISTRIBUTED BY (i);
INSERT INTO public.pr_shared VALUES (1);
INSERT INTO public.pr_read VALUES (2);
INSERT INTO public.pr_write VALUES (3);

-- An invalid callback cannot detach the node being traversed.
SELECT * FROM pr_unregister;
-- Only the read-only provider is registered. Never write the hidden table.
PREPARE pr_plan AS SELECT * FROM pr_shared ORDER BY i;
EXECUTE pr_plan;
INSERT INTO pr_shared VALUES (10);

-- The most recent provider owns both reads and writes.
SELECT test_set_provider(true, true);
EXECUTE pr_plan;
WITH pr_shared AS (SELECT 4 AS i)
INSERT INTO pr_shared SELECT i FROM pr_shared;
EXECUTE pr_plan;
WITH pr_shared AS (SELECT 5 AS i) SELECT * FROM pr_shared;
SELECT test_parse_enr('SELECT * FROM pr_shared') AS enr_wins;
SELECT test_parse_enr('INSERT INTO pr_shared VALUES (11)');
SELECT test_parse_enr('DELETE FROM pr_shared');
SELECT * FROM gp_dist_random('pr_probe');
SELECT * FROM gp_dist_random('public.pr_shared');

-- Re-register the reader last. A missing INSERT method on a claimed
-- name must not delegate to the writer. Declining a name must delegate.
SELECT test_set_provider(false, false);
SELECT test_set_provider(false, true);
EXECUTE pr_plan;
INSERT INTO pr_shared VALUES (12);
INSERT INTO pr_append VALUES (6);
SELECT pr_append.i FROM pr_append ORDER BY i;
UPDATE pr_shared SET i = 13;
DELETE FROM pr_shared;
MERGE INTO pr_shared p USING public.pr_read r ON p.i = r.i
  WHEN MATCHED THEN DELETE;
SELECT * FROM public.pr_shared;
SELECT * FROM public.pr_write ORDER BY i;

-- Both remove operations must invalidate the name in the prepared query.
SELECT test_set_provider(false, false);
EXECUTE pr_plan;
SELECT test_set_provider(true, false);
EXECUTE pr_plan;
DEALLOCATE pr_plan;
DROP TABLE public.pr_shared, public.pr_read, public.pr_write;
DROP FUNCTION test_set_provider(boolean, boolean), test_parse_enr(text);
