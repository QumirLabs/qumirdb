-- A user column named $window_start outside HOP is no window: the aggregate stays global.
-- DuckDB: SELECT count(*) AS c FROM (SELECT k AS "$window_start" FROM d);
SELECT count(*) AS c FROM (SELECT k AS "$window_start" FROM d);
