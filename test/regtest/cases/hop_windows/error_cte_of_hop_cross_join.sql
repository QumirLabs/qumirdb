WITH c AS (SELECT ts, v FROM HOP(e, ts, 5, 10)) SELECT count(*) FROM c a, c b WHERE a.v = b.v;
