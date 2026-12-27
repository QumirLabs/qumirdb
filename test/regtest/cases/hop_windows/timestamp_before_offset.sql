-- Windows are numbered from 0, so a row before the offset is in none: here the row before 1970
-- and the one at 1970-01-01T00:00:00Z, before the first window at 0.25 s.
-- DuckDB: SELECT name, ts, make_timestamp(250000 + (epoch_us(ts) - 250000) // 1000000 * 1000000) AS window_start FROM stamps WHERE epoch_us(ts) >= 250000;
SELECT name, ts, window_start FROM HOP(stamps, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND, INTERVAL '250' MILLISECOND);
