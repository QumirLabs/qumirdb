SELECT 'left' AS kind, o.ov AS a, p.pv AS b
FROM o LEFT JOIN p ON o.flag = p.pk JOIN c ON o.ok = c.ck WHERE c.grp = 1
UNION ALL
SELECT 'left intersect' AS kind, t.ok, t.ok FROM (
    SELECT o.ok FROM o LEFT JOIN p ON o.flag = p.pk
    INTERSECT SELECT c.ck FROM c WHERE c.grp IN (1, 4)) t
UNION ALL
SELECT 'full intersect' AS kind, u.ok, u.ok FROM (
    SELECT o.ok FROM (SELECT ok, flag FROM o WHERE ok IS NOT NULL) o
    FULL JOIN (SELECT pk FROM p WHERE pk IS NOT NULL) p ON o.flag = p.pk
    INTERSECT SELECT c.ck FROM c WHERE c.cv IN (20, 40)) u;
