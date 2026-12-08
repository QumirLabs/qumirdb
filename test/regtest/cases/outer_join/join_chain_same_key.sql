SELECT c.ck AS ck, c.cv AS cv, o.ov AS ov, p.pv AS pv, s.sname AS sname
FROM c LEFT JOIN o ON c.ck = o.ok
JOIN p ON c.ck = p.pk
LEFT JOIN s ON o.ok = s.sk
ORDER BY ck, cv, ov, pv, sname;
