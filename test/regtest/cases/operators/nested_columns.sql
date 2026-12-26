-- t has a STRUCT, whose field g is always -1, and a LIST between g and the columns read here.
SELECT a, b, c, d FROM t WHERE g >= 3 ORDER BY g LIMIT 1;
