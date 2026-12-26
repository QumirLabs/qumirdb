-- A slide that reads a column is not a constant.
SELECT name FROM HOP(stamps, ts, INTERVAL '1' SECOND * k, INTERVAL '2' SECOND);
