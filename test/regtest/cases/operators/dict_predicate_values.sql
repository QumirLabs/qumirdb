SELECT m LIKE 'A%' AS m_a, m NOT LIKE '%I%' AS m_no_i, n LIKE 'N%' AS n_n, n NOT LIKE '%O%' AS n_no_o,
       count(*) AS c, min(k) AS lo, max(k) AS hi
FROM t
WHERE k % 3 <> 0
GROUP BY 1, 2, 3, 4
ORDER BY 1, 2, 3, 4;
