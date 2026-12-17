SELECT m LIKE '%AIR%' AS m_air, n LIKE '%O%' AS n_o, count(*) AS c, sum(k) AS s
FROM t
WHERE (m IS NULL OR m NOT LIKE 'T%') AND n NOT LIKE 'COD%'
GROUP BY 1, 2
ORDER BY 1, 2;
