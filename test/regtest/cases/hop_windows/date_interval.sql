-- A DATE time with INTERVAL slide, size and offset: window n covers the days
-- [7 + 30n, 97 + 30n) after 1970-01-01.
-- DuckDB: SELECT count(*) AS c, min(name) AS lo, max(dt) AS hi FROM (SELECT DATE '1970-01-01' + CAST(ts * 5 AS INTEGER) AS dt, name FROM e) e, generate_series(0, 100) g(n) WHERE (dt - DATE '1970-01-01') >= 7 + 30 * n AND (dt - DATE '1970-01-01') < 7 + 30 * n + 90 GROUP BY n;
SELECT count(*) AS c, min(name) AS lo, max(dt) AS hi FROM HOP((SELECT DATE '1970-01-01' + ts * 5 AS dt, name FROM e), dt, INTERVAL '30' DAY, INTERVAL '90' DAY, INTERVAL '7' DAY);
