-- The scan of t tests the filters of both joins. The inner join passes one row of eight and the outer one
-- a row of four, so the filter of the inner join goes first.
SELECT t.n, count(*) AS cnt FROM t JOIN t a ON t.k = a.k JOIN t b ON t.n = b.n
WHERE a.m = 'MAIL' AND b.k = 4 GROUP BY t.n;
