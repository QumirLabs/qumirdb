SELECT p.g, COUNT(m.v) AS values_count
FROM matches AS m RIGHT JOIN preserved AS p ON m.k = p.k
GROUP BY p.g
ORDER BY p.g;
