SELECT x FROM t WHERE EXISTS (SELECT count(*) FROM u WHERE u.nosuch = t.x);
