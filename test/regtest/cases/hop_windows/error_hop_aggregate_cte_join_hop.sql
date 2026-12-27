WITH q AS (SELECT v, count(*) AS c FROM HOP(e, ts, 5, 10) GROUP BY v) SELECT q.c FROM q, HOP(s, ts, 5, 10) h WHERE q.v = h.w;
