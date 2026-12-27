SELECT v, count(*) AS c FROM HOP(e, ts, 5, 10) GROUP BY v ORDER BY c;
