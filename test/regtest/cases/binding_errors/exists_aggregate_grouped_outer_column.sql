SELECT y, EXISTS (SELECT count(*) FROM u WHERE u.x = t.x) FROM t GROUP BY y;
