SELECT d.h, t.c, SUM(t.x) AS sx
FROM (SELECT k, x, id % 2 AS c FROM sales) AS t JOIN dim AS d ON t.k = d.k
GROUP BY d.h, t.c
ORDER BY d.h, t.c;
