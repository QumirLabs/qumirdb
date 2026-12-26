WITH w AS (SELECT ts AS time, k FROM events WHERE v > 0) SELECT window_start, count(*) FROM HOP(w, time, 5, 10) GROUP BY window_start;
