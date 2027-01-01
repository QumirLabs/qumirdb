SELECT t.a AS a, t.c AS c,
    (SELECT v.e FROM v WHERE v.a = t.a GROUP BY v.e ORDER BY v.e DESC OFFSET 1) AS second_e,
    (SELECT count(*) FROM v WHERE v.a = t.a OFFSET 0) AS matches,
    (SELECT count(*) FROM v WHERE v.a = t.a OFFSET 1) AS skipped
FROM t;
