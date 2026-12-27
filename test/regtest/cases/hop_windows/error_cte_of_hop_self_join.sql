WITH c AS (SELECT ts, v FROM HOP(e, ts, 5, 10)) SELECT a.v FROM c a JOIN c b ON a.v = b.v;
