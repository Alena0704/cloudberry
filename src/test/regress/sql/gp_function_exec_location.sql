-- Exercise table-function placement independently of extensions.
\getenv libdir PG_LIBDIR
\getenv dlsuffix PG_DLSUFFIX
\set regresslib :libdir '/regress' :dlsuffix
\pset format unaligned
\pset tuples_only on
BEGIN;
SET LOCAL optimizer_enable_direct_dispatch = on;
CREATE FUNCTION loc_srf() RETURNS SETOF int
  AS :'regresslib', 'multiset_setof_value'
  LANGUAGE C VOLATILE EXECUTE ON ALL SEGMENTS;
CREATE TEMP TABLE loc_keys AS
  SELECT i FROM generate_series(1, 120) i DISTRIBUTED BY (i);
SELECT count(*) AS nseg FROM gp_segment_configuration
  WHERE role = 'p' AND content >= 0 \gset

-- Only the filter is correlated. The function can still run at its
-- declared location before the outer query applies the filter.
SET LOCAL optimizer = off;
SELECT sum((SELECT count(*) FROM loc_srf() x WHERE x = i)) = 3 * :nseg
  FROM loc_keys;
ALTER FUNCTION loc_srf() EXECUTE ON COORDINATOR;
SELECT sum((SELECT count(*) FROM loc_srf() x WHERE x = i)) = 3
  FROM loc_keys;
-- An outer argument would have to cross a Motion and remains unsupported.
CREATE FUNCTION loc_arg(int) RETURNS SETOF int
  AS :'regresslib', 'multiset_setof_value'
  LANGUAGE C VOLATILE EXECUTE ON ALL SEGMENTS;
SELECT (SELECT count(*) FROM loc_arg(i)) FROM loc_keys;
ROLLBACK;
