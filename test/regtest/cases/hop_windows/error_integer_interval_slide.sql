-- The windows of an integer time are numbers in its units, not INTERVALs.
SELECT name FROM HOP(e, ts, INTERVAL '1' SECOND, 8);
