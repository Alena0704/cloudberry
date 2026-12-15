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

-- The C function emits three rows per invocation. When ORCA is enabled
-- require an actual ORCA plan and a Gather for the distributed scan.
CREATE FUNCTION pg_temp.check_location(all_segments bool) RETURNS void AS $$
DECLARE
  line text;
  plan text := '';
BEGIN
  FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) SELECT * FROM loc_srf()' LOOP
    plan := plan || line || E'\n';
  END LOOP;
  IF current_setting('optimizer') = 'on' AND
     (plan NOT LIKE '%Optimizer: GPORCA%' OR
      plan NOT LIKE '%Function Scan%' OR
      (plan LIKE '%Gather Motion%') <> all_segments) THEN
    RAISE EXCEPTION 'unexpected table function plan %', plan;
  END IF;
END $$ LANGUAGE plpgsql;
DO $$ BEGIN PERFORM pg_temp.check_location(true); END $$;
SELECT count(*) = 3 * :nseg FROM loc_srf();
-- A constant on the hash key must not restrict the function to one segment.
SELECT count(*) = 3 * :nseg FROM loc_keys CROSS JOIN loc_srf() WHERE i = 17;

-- Reusing the OID after ALTER must invalidate cached execution metadata.
ALTER FUNCTION loc_srf() EXECUTE ON COORDINATOR;
DO $$ BEGIN PERFORM pg_temp.check_location(false); END $$;
SELECT count(*) = 3 FROM loc_srf();
SELECT count(*) = 3 FROM loc_keys CROSS JOIN loc_srf() WHERE i = 17;
ALTER FUNCTION loc_srf() EXECUTE ON ALL SEGMENTS;
DO $$ BEGIN PERFORM pg_temp.check_location(true); END $$;
SELECT count(*) = 3 * :nseg FROM loc_srf();

-- Scalar contexts still use the PostgreSQL planner's placement checks.
SAVEPOINT scalar_call;
SELECT loc_srf() FROM loc_keys;
ROLLBACK TO scalar_call;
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
