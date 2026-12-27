-- The end of a window that holds rows must be a TIMESTAMP: a window past the last one fails at run time.
SELECT window_start FROM HOP((SELECT timestamp_us(9223372036854775000) AS ts), ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND);
