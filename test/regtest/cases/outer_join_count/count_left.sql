SELECT p.g, COUNT(m.v) AS values_count, COUNT(m.k) AS keys_count
FROM preserved AS p LEFT JOIN matches AS m ON p.k = m.k AND p.tag = m.tag
GROUP BY p.g
ORDER BY p.g;
