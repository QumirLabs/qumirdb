SELECT x FROM t WHERE EXISTS (SELECT count(*), u.y FROM u WHERE u.x = t.x);
