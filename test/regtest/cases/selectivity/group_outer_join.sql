SELECT count(*) AS groups FROM (SELECT DISTINCT b.grp FROM t AS a LEFT JOIN t AS b ON a.id = b.id AND b.id < 30) AS q;
