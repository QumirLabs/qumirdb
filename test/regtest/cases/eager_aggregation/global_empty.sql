SELECT COUNT(*) AS n, COUNT(s.x) AS nx, SUM(s.x) AS sx, MIN(s.x) AS mn
FROM sales AS s JOIN days ON s.d = days.d
WHERE days.y = 1990;
