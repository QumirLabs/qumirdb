SELECT count(*) AS groups FROM (SELECT DISTINCT a.k, b.grp FROM (SELECT grp + 0 AS k FROM t) AS a, t AS b WHERE a.k = b.grp) AS q;
