SELECT 'left' AS kind, o.ov AS a, p.pv AS b
FROM o LEFT JOIN p ON o.flag = p.pk JOIN c ON o.ok = c.ck WHERE c.grp = 1
UNION ALL
SELECT 'left intersect' AS kind, t.ok, t.ok FROM (
    SELECT o.ok FROM o LEFT JOIN p ON o.flag = p.pk
    INTERSECT SELECT c.ck FROM c WHERE c.grp IN (1, 4)) t
UNION ALL
SELECT 'full intersect' AS kind, u.ok, u.ok FROM (
    SELECT o.ok FROM o FULL JOIN p ON o.flag = p.pk
    INTERSECT SELECT c.ck FROM c WHERE c.grp IN (1, 4)) u;
