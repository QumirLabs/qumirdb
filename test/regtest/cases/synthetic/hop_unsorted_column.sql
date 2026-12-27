-- HOP without an aggregate runs over any column; value is out of time order (#1271).
SELECT window_start, part, ts, value FROM HOP(sensors, value, 25, 50) WHERE sensor = 2;
