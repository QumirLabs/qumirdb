SELECT *
FROM (SELECT count(DISTINCT k) AS dk, count(k) AS nk, avg(k) AS ak FROM facts WHERE q < 8) AS lo,
     (SELECT count(DISTINCT k) AS dk2, count(k) AS nk2, avg(k) AS ak2 FROM facts WHERE q >= 6) AS hi,
     (SELECT count(DISTINCT k) AS dk3, count(k) AS nk3, avg(k) AS ak3 FROM facts WHERE q = 10) AS none;
