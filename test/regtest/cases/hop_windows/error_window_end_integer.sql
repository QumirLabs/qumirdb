-- The end of a window that holds rows must be a BIGINT: a window past the last one fails at run time.
SELECT window_start FROM HOP((SELECT CAST(9223372036854775000 AS BIGINT) AS k), k, 1000, 1000);
