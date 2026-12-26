-- count(*) over INTERSECT reads no column, yet the rows still compare on both a and b:
-- three rows, where a alone would give two.
-- DuckDB: SELECT count(*) AS c FROM (SELECT a, b FROM lc INTERSECT SELECT a, b FROM rc) u;
SELECT count(*) AS c FROM (SELECT a, b FROM lc INTERSECT SELECT a, b FROM rc) u;
