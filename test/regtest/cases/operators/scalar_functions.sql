SELECT id,
       s LIKE 'google' AS equals, s LIKE 'google%' AS prefix, s LIKE '%google' AS suffix,
       s LIKE '' AS empty, s LIKE '%' AS anything,
       substring(s FROM a FOR b) AS part, s || '<' || s AS twice, s || '' AS same,
       extract(year FROM DATE '1970-01-01' + days) AS y,
       CAST(DATE '1970-01-01' + days AS VARCHAR) AS d,
       CAST(DATE '1970-01-01' + days + INTERVAL '1' MONTH AS VARCHAR) AS next_month
FROM t
ORDER BY id;
