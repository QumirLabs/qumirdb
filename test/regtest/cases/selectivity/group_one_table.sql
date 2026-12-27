SELECT count(*) AS groups FROM (SELECT DISTINCT a.id, a.grp, a.quad FROM t AS a, t AS b WHERE a.tag = b.tag) AS q;
