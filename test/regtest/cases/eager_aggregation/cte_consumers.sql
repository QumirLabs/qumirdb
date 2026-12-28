WITH c AS (
    SELECT d.h AS h, SUM(s.x) AS sx, COUNT(*) AS n
    FROM sales AS s JOIN dim AS d ON s.k = d.k
    GROUP BY d.h)
SELECT a.h, a.sx, b.n
FROM c AS a JOIN c AS b ON a.h = b.h
ORDER BY a.h;
