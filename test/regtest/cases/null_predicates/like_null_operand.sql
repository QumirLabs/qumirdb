-- No LIKE here reads a nullable column, and each of them can be NULL.
SELECT t.id, s.k
FROM t LEFT JOIN s ON t.id = s.k AND CASE WHEN t.id + s.k > 3 THEN 'qa' END LIKE 'q%'
WHERE CASE WHEN t.id < 4 THEN 'qa' END LIKE 'q%'
UNION ALL
SELECT id, 0 FROM t WHERE CAST(NULL AS VARCHAR) LIKE 'q%'
ORDER BY 1, 2;
