-- The same windows as over the Parquet copy of the stream (hop_windows_parquet).
SELECT window_start, sensor, count(*) AS n, min(value) AS lo, max(value) AS hi, sum(value) AS total
FROM HOP(sensors, ts, 500000, 1000000)
GROUP BY window_start, sensor;
