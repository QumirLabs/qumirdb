-- DuckDB: SELECT v FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 ORDER BY v;
SELECT v FROM HOP(e, ts, 5, 10) ORDER BY v;
