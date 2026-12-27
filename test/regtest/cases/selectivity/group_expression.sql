SELECT count(*) AS groups FROM (SELECT DISTINCT a.grp + 1, a.tag FROM t AS a, t AS b WHERE a.quad = b.quad) AS q;
