SELECT x FROM t WHERE EXISTS (SELECT max(u.y + 'abc') FROM u WHERE u.x = t.x);
