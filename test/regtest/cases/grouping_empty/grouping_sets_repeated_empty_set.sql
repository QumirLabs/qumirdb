SELECT k, s, count(*) AS c, sum(v) AS sv FROM t GROUP BY GROUPING SETS (ROLLUP(k), ROLLUP(s));
