-- Overlapping windows: a slide of 0.5 s and a size of 1 s.
SELECT window_start, sensor, count(*) AS n, min(value) AS lo, max(value) AS hi, sum(value) AS total
FROM HOP(sensors, ts, INTERVAL '500' MILLISECOND, INTERVAL '1' SECOND)
GROUP BY window_start, sensor;
