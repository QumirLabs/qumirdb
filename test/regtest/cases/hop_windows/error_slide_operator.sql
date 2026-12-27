-- A slide that does not type fails with its typing error, as in SELECT.
SELECT name FROM HOP(stamps, ts, INTERVAL '1' SECOND / 2, INTERVAL '2' SECOND);
