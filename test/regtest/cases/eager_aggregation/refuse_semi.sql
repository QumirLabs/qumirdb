SELECT s.d, s.k, COUNT(*) AS n, SUM(s.x) AS sx
FROM sales AS s JOIN days ON s.d = days.d
WHERE EXISTS (SELECT 1 FROM sales AS b WHERE b.k = s.k AND b.a <> days.y)
GROUP BY s.d, s.k
ORDER BY s.d, s.k;
