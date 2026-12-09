SELECT k, s, count(*) AS c, count(k) AS ck, sum(v) AS sv, min(s) AS ms, max(v) AS mv, grouping(k) AS gk, grouping(s) AS gs
FROM t GROUP BY GROUPING SETS ((s, k), (k), ROLLUP(s));
