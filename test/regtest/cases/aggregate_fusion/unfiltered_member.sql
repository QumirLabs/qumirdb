-- A member without a filter reads every row, so there is no filter to make.
SELECT (SELECT count(*) FROM facts) AS n_all,
       (SELECT count(*) FROM facts WHERE t) AS n_true,
       (SELECT count(*) FROM facts WHERE NOT t) AS n_false,
       (SELECT sum(a + b) FROM facts WHERE q IS NULL) AS s_null;
