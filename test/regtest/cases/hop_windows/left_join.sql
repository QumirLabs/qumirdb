-- HOP on the preserved side: an unmatched row keeps its window.
-- DuckDB: SELECT w.k, d.label, count(*) AS c FROM (SELECT e.k, n FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10) w LEFT JOIN d ON w.k = d.k GROUP BY w.n, w.k, d.label;
SELECT h.k, d.label, count(*) AS c FROM HOP(e, ts, 5, 10) h LEFT JOIN d ON h.k = d.k GROUP BY h.k, d.label;
