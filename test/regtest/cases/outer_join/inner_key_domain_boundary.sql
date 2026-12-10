SELECT 'left' AS kind, s.sk AS k, s.sname AS sname, j.ov AS ov
FROM s LEFT JOIN (SELECT o.ok, o.ov FROM c JOIN o ON c.ck = o.ok WHERE c.grp = 1) j
    ON s.sk = j.ok
UNION ALL
SELECT 'anti' AS kind, s.sk, s.sname, s.sn FROM s
WHERE NOT EXISTS (SELECT 1 FROM c JOIN o ON c.ck = o.ok WHERE c.grp = 1 AND o.ok = s.sk);
