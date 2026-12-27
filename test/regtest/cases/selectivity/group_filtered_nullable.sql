SELECT count(*) AS groups FROM (SELECT DISTINCT a.n, b.grp FROM t AS a, t AS b WHERE a.tag = b.tag AND a.n IS NOT NULL AND a.n < 20) AS q;
