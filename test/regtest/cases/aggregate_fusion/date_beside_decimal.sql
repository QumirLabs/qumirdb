-- A mask puts a DATE column into a CASE, here beside a DECIMAL column. The rows (q, dt, m)
-- are (1, 2026-01-01, 1.50), (2, NULL, 2.50) and (30, 2026-02-01, 4.00).
SELECT (SELECT max(dt) FROM dates WHERE q < 30) AS last_day,
       (SELECT sum(m) FROM dates WHERE q < 2) AS total;
