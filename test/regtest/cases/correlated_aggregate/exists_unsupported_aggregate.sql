SELECT t.c FROM t WHERE EXISTS (SELECT count(*), var_samp(v.e) FROM v WHERE v.a = t.a);
