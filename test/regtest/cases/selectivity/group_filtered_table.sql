SELECT count(*) AS groups FROM (SELECT DISTINCT a.quad, a.grp, b.grp AS other FROM t AS a, t AS b WHERE a.tag = b.tag AND a.id < 10) AS q;
