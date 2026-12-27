-- A slide that overflows as it folds fails as it does in SELECT.
SELECT name FROM HOP(stamps, ts, INTERVAL '9223372036854775807' MICROSECOND + INTERVAL '1' MICROSECOND, INTERVAL '2' SECOND);
