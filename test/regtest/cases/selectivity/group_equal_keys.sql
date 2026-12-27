SELECT count(*) AS groups FROM (SELECT DISTINCT a.grp, b.grp AS same FROM t AS a, t AS b WHERE a.grp = b.grp) AS q;
