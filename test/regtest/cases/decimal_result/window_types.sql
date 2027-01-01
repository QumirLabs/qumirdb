-- sum(INTEGER) is BIGINT and avg(DECIMAL) has four more digits of scale, unless the precision is at its
-- cap; a running sum and max stay NULL until the first value, the sum over only NULLs is NULL.
SELECT id,
    sum(a) OVER (PARTITION BY id > 2 ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS sum_i32,
    sum(d) OVER (PARTITION BY id > 2 ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS sum_dec,
    max(d) OVER (PARTITION BY id > 2 ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS max_dec,
    sum(d) OVER (PARTITION BY id % 3) AS part_dec, avg(d) OVER (PARTITION BY id > 1) AS avg_dec,
    avg(id) OVER (PARTITION BY id > 1) AS avg_i32, avg(l) OVER (PARTITION BY id > 1) AS avg_i64,
    avg(CAST(id * 2 AS DECIMAL(38, 0))) OVER (PARTITION BY id > 1) AS avg_38_0,
    avg(CAST(id AS DECIMAL(38, 37))) OVER (PARTITION BY id > 1) AS avg_38_37,
    rank() OVER (ORDER BY CAST(a % 5 AS DECIMAL(15, 4))) AS r
FROM (SELECT id, a, CAST(a AS DECIMAL(15, 2)) AS d, CAST(id AS BIGINT) AS l FROM t) q ORDER BY id;
