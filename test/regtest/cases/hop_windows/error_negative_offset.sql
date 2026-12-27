-- A negative offset is refused.
SELECT name FROM HOP(stamps, ts, INTERVAL '2' SECOND, INTERVAL '2' SECOND, INTERVAL '-1' SECOND);
