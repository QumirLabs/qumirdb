-- As a DATE a number is a day count, rounded as by a cast to INTEGER. A cast of a DATE to DATE is the same DATE.
SELECT id, CAST(CAST(n AS DECIMAL(9,2)) AS DATE) AS a, CAST(CAST(n AS DECIMAL(20,2)) AS DATE) AS b, CAST(CAST(id AS DECIMAL(9,2)) * 1.5 AS DATE) AS c, CAST(CAST(id AS DATE) AS DATE) + 1 AS d, CAST(CAST(n AS DECIMAL(20,2)) AS BOOLEAN) AS e FROM t WHERE id < 9 ORDER BY id;
