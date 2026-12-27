SELECT a.quad, count(*) AS cnt FROM t AS a LEFT JOIN t AS b ON a.quad = b.grp AND b.id < 20 GROUP BY a.quad ORDER BY a.quad;
