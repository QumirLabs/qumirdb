SELECT count(*) AS groups FROM (SELECT DISTINCT a.grp, b.grp AS other FROM t AS a, t AS b WHERE a.tag = b.tag AND ((a.grp = 1 AND a.quad = 2) OR a.grp = 2)) AS q;
