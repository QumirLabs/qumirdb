-- A computed key is guessed to have 100 values, so the table of its 512 groups starts small, doubles
-- and then moves to rows with states of every kind in it. Each checksum ties a state to its key.
SELECT count(*) AS groups, sum(k * c) AS c, sum(k * ca) AS ca, sum(k * sv) AS sv, sum(k * nv) AS nv, sum(k * xv) AS xv,
    sum(k * sf) AS sf, sum(k * nf) AS nf, sum(k * xf) AS xf, sum(k * sd) AS sd, sum(k * nd) AS nd, sum(k * xd) AS xd,
    sum(k * sw) AS sw, sum(k * nw) AS nw, sum(k * xw) AS xw, sum(k * su) AS su, sum(k * nu) AS nu, sum(k * xu) AS xu
FROM (
    SELECT x.id * 2 + y.id % 2 AS k, count(*) AS c, count(y.a) AS ca,
        sum(x.v * y.v) AS sv, min(x.v * y.v) AS nv, max(x.v * y.v) AS xv,
        sum(x.v * y.f) AS sf, min(x.v * y.f) AS nf, max(x.v * y.f) AS xf,
        sum(x.v * y.d) AS sd, min(x.v * y.d) AS nd, max(x.v * y.d) AS xd,
        sum(x.v * y.w) AS sw, min(x.v * y.w) AS nw, max(x.v * y.w) AS xw,
        sum(x.v * y.u) AS su, min(x.v * y.u) AS nu, max(x.v * y.u) AS xu
    FROM t AS x,
        (SELECT id, a, v, f, CAST(v AS DOUBLE) AS d, CAST(a AS DECIMAL(30, 0)) * 10000000000 * 10000000000 AS w,
            CAST(v AS DECIMAL(30, 0)) * 10000000000 * 10000000000 AS u FROM t) AS y
    GROUP BY x.id * 2 + y.id % 2
) AS g;
