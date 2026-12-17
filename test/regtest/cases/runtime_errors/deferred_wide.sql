-- Twelve computed columns: abs(v) and v * 2 overflow only in the rows the filter
-- rejects, so the project runs again over the selected rows alone.
SELECT id, abs(v) AS a, v + 1 AS c1, v * 2 AS c2, id + 1 AS c3, n + v AS c4,
       CAST(v AS DOUBLE) / 4 AS c5, -id AS c6, v % 3 AS c7, n * 2 AS c8,
       CAST(id AS DOUBLE) * 0.5 AS c9, v - id AS c10, COALESCE(n, 0) + id AS c11
FROM t WHERE v > -10 ORDER BY id;
