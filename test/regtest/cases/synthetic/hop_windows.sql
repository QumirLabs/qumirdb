-- Overlapping windows: a slide of 0.5 s and a size of 1 s.
SELECT window_start, sensor, count(*) AS n, min(value) AS lo, max(value) AS hi, sum(value) AS total
FROM HOP(sensors, ts, 500000, 1000000)
GROUP BY window_start, sensor;
