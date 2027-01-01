-- A DECIMAL(38, 2) is 16 bytes wide and has a running max of its own: the second partition starts with a NULL, then -7.
-- The average over only NULLs is NULL.
SELECT id, sum(CAST(a AS DECIMAL(10,2))) OVER (ORDER BY id) AS running, sum(CAST(a AS DECIMAL(10,2))) OVER (PARTITION BY id % 2) AS part, max(CAST(a AS DECIMAL(38,2))) OVER (PARTITION BY id > 2 ORDER BY id) AS wide_max, avg(CAST(a AS DECIMAL(10,2))) OVER (PARTITION BY id % 3) AS part_avg FROM t ORDER BY id;
