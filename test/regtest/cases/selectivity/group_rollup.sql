SELECT count(*) AS groups, max(q.m) AS m FROM (SELECT a.id, a.grp, max(a.id + b.id) AS m FROM t AS a, t AS b WHERE a.tag = b.tag GROUP BY ROLLUP (a.id, a.grp)) AS q;
