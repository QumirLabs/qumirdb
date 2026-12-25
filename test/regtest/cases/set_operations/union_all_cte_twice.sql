-- A CTE read twice is materialized; the projection at the root of its plan passes the
-- DISTINCT aggregate on unchanged and is dropped there.
-- DuckDB: WITH c AS (SELECT DISTINCT a, b FROM lc) SELECT * FROM c WHERE a > 0 UNION ALL SELECT * FROM c WHERE b < 3;
WITH c AS (SELECT DISTINCT a, b FROM lc) SELECT * FROM c WHERE a > 0 UNION ALL SELECT * FROM c WHERE b < 3;
