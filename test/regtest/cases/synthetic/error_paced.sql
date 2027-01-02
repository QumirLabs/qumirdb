-- A paced scan waits for the clock, and only qdbd gives its task a wait.
SELECT count(*) AS n FROM HOP(paced, ts, INTERVAL '5' SECOND, INTERVAL '10' SECOND) GROUP BY window_start;
