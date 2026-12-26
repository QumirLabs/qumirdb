-- An ms value past the microsecond range raises on read. DuckDB wrote 9223372036854775 ms
-- uncompressed; its bytes were then set to the i64 maximum, in the page and the statistics.
SELECT id, ts FROM ms_overflow;
