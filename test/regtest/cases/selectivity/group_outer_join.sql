SELECT count(*) AS groups FROM (SELECT DISTINCT b.id, b.grp FROM t AS a LEFT JOIN t AS b ON a.tag = b.tag AND b.id < 3) AS q;
