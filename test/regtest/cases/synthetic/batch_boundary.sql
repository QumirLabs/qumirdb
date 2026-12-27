-- Windows of 100000 rows; the third holds the batch boundary at row 262144.
SELECT window_start, part, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts, sum(v) AS total
FROM HOP(batches, ts, 100000000, 100000000)
GROUP BY window_start, part;
