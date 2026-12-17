SELECT id FROM t WHERE v > -10 AND (n <> 5 OR v > 0) AND (n IS NULL OR abs(v) < n) ORDER BY id;
