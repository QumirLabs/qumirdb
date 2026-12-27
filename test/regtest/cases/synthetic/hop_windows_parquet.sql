-- hop_windows over tables/sensors.json, the rows of tables/sensors.synthetic sorted by time.
SELECT window_start, sensor, count(*) AS n, min(value) AS lo, max(value) AS hi, sum(value) AS total
FROM HOP(sensors, ts, 500000, 1000000)
GROUP BY window_start, sensor;
