SELECT 'left' AS kind, c.cv AS a, o.ov AS b FROM c LEFT JOIN o ON c.ck = o.ok WHERE c.grp = 1
UNION ALL
SELECT 'left null keys' AS kind, c.cv, o.ov FROM c LEFT JOIN o ON c.ck = o.ok WHERE c.grp = 4
UNION ALL
SELECT 'empty build' AS kind, count(*), sum(o.ov) FROM o JOIN c ON o.ok = c.ck WHERE c.grp = 3
UNION ALL
SELECT 'semi' AS kind, o.ok, o.ov FROM o WHERE o.ok IN (SELECT ck FROM c WHERE grp = 1)
UNION ALL
SELECT 'anti' AS kind, o.ok, o.ov FROM o WHERE NOT EXISTS (SELECT 1 FROM c WHERE c.ck = o.ok AND c.grp = 1);
