-- DISTINCT over HOP of a stream is the windowed aggregate without aggregates.
-- Reference: SELECT window_start, sensor FROM HOP(sensors, ts, INTERVAL '500' MILLISECOND, INTERVAL '1' SECOND) GROUP BY window_start, sensor;
SELECT DISTINCT window_start, sensor FROM HOP(sensors, ts, INTERVAL '500' MILLISECOND, INTERVAL '1' SECOND);
