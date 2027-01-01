-- Equal functions over equal rows are computed once.
SELECT CASE WHEN (SELECT count(*) FROM facts WHERE q BETWEEN 1 AND 8) > 3
            THEN (SELECT avg(x) FROM facts WHERE q BETWEEN 1 AND 8)
            ELSE (SELECT avg(a) FROM facts WHERE q BETWEEN 1 AND 8) END AS low,
       CASE WHEN (SELECT count(*) FROM facts WHERE q BETWEEN 9 AND 16) > 30
            THEN (SELECT avg(x) FROM facts WHERE q BETWEEN 9 AND 16)
            ELSE (SELECT avg(a) FROM facts WHERE q BETWEEN 9 AND 16) END AS high;
