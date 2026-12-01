SELECT c.cv AS cv, o.ov AS ov, p.pv AS pv, s.sn AS sn
FROM c LEFT JOIN o ON c.ck = o.ok, p, s
WHERE c.ck = p.pk AND p.pk = s.sk;
