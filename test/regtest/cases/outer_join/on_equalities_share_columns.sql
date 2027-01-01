SELECT 'left' AS kind, a.pk AS lk, a.pv AS lv, b.pk AS rk, b.pv AS rv
FROM p a LEFT JOIN p b ON a.pk = b.pv AND a.pv = b.pk AND a.pk = a.pv
UNION ALL
SELECT 'right', a.pk, a.pv, b.pk, b.pv
FROM p a RIGHT JOIN p b ON a.pk = b.pv AND a.pv = b.pk AND a.pk = a.pv
UNION ALL
SELECT 'full', a.pk, a.pv, b.pk, b.pv
FROM p a FULL JOIN p b ON a.pk = b.pv AND a.pv = b.pk AND a.pk = a.pv
UNION ALL
SELECT 'left, two keys on a column', s.sk, s.sn, p.pk, p.pv
FROM s LEFT JOIN p ON s.sk = p.pk AND s.sk = p.pv AND s.sn = p.pk;
