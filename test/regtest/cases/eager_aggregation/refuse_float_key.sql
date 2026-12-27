SELECT days.y, s.f, SUM(s.x) AS sx
FROM sales AS s JOIN days ON s.d = days.d
GROUP BY days.y, s.f
ORDER BY days.y, s.f;
