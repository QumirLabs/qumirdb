SELECT t.id, u.x FROM t LEFT JOIN u ON CAST(t.a AS VARCHAR) || ' and a long tail' < CAST(u.x AS VARCHAR);
