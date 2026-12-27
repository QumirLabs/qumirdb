-- Only the time column of a synthetic table is in time order.
SELECT window_start, count(*) AS n
FROM HOP(sensors, sensor, 1, 1)
GROUP BY window_start;
