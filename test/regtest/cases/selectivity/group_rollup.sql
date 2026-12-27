SELECT count(*) AS groups FROM (SELECT a.id, a.grp, count(*) AS cnt FROM t AS a, t AS b WHERE a.tag = b.tag GROUP BY ROLLUP (a.id, a.grp)) AS q;
