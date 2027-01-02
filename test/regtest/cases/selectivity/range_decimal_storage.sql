SELECT 'INT32' AS storage, count(*) AS cnt FROM d WHERE small > 49
UNION ALL SELECT 'FLBA', count(*) FROM d_flba WHERE amount > 49
UNION ALL SELECT 'FLBA above 64 bits', count(*) FROM d WHERE wide > 49
ORDER BY storage;
