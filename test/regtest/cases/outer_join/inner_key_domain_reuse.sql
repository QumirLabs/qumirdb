SELECT c.ck AS ck, c.cv AS cv, r.rname AS rname, s.sname AS sname, o.ov AS ov
FROM s JOIN o ON s.sk = o.ok JOIN r ON o.ok = r.rk JOIN c ON r.rk = c.ck
WHERE c.grp = 1;
