-- Two computed string keys beside an INTEGER one in a table that grows: pairs of keys with the
-- same concatenation are different groups, and NULL is not the empty string.
SELECT count(*) AS groups, count(s) AS named, sum(c) AS row_count, sum(CASE WHEN s = '' THEN c END) AS empty_rows,
    sum(CASE WHEN s IS NULL THEN c END) AS null_rows, sum(strlen(s) * i) AS s_i, sum(strlen(u) * i) AS u_i,
    sum(strlen(s) * strlen(u) * c) AS s_u, max(s) AS max_s, max(u) AS max_u, sum(ca) AS count_a, sum(sa) AS sum_a,
    sum(strlen(u) * na) AS min_a, sum(i * xa) AS max_a
FROM (
    SELECT upper(substr('abcabcabcabcabc', 1, x.n % 7)) AS s, CAST(x.id % 5 AS INTEGER) AS i,
        upper(substr('abcabcabcabcabc', 1, x.v + 6)) AS u, count(*) AS c, count(y.a) AS ca, sum(y.a + x.v) AS sa,
        min(y.a * x.v) AS na, max(y.a - x.id) AS xa
    FROM t AS x, t AS y
    WHERE y.id < 8
    GROUP BY 1, 2, 3
) AS g;
