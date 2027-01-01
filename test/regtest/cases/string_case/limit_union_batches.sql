-- The query takes 16 rows and the first branch has 14, so the limit counts across batches.
SELECT 'a' AS x FROM t UNION ALL SELECT 'a' FROM t LIMIT 12 OFFSET 4;
