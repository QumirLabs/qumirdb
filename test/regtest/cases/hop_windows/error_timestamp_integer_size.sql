-- The windows of a TIMESTAMP time are INTERVALs, not numbers.
SELECT name FROM HOP(stamps, ts, INTERVAL '1' SECOND, 2);
