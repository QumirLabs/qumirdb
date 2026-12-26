-- Nothing above reads the subquery, so its projection keeps one column, the narrowest
-- bare one (i, not the string cols or the computed w), and the scan reads only that.
-- DuckDB: SELECT 1 AS one FROM (SELECT cols, i, n + 1 AS w FROM kernel_locals) s;
SELECT 1 AS one FROM (SELECT cols, i, n + 1 AS w FROM kernel_locals) s;
