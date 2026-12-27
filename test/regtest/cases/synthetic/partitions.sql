-- One window holds every row: each partition has its own rows, all within the bounds.
SELECT part, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts, min(sensor) AS sensor_lo,
    max(sensor) AS sensor_hi, min(value) AS value_lo, max(value) AS value_hi, sum(value) AS total
FROM HOP(sensors, ts, INTERVAL '10' SECOND, INTERVAL '10' SECOND)
GROUP BY window_start, part;
