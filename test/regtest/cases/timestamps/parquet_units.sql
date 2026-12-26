-- Parquet TIMESTAMP columns in microseconds (local and UTC-adjusted), milliseconds and
-- nanoseconds all read as microseconds since 1970-01-01T00:00:00Z.
SELECT id, ts, ts_ms, ts_ns, ts_utc, d FROM stamps ORDER BY id;
