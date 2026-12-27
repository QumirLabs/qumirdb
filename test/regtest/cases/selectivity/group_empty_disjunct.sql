SELECT count(*) AS groups FROM (SELECT DISTINCT id FROM t WHERE id < 10 OR id > 1000) AS q;
