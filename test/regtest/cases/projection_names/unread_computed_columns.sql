-- Nothing above reads the subquery and every projection is computed: the constant is
-- kept, as it reads nothing below, and upper(cols) is not computed.
-- DuckDB: SELECT count(*) AS c FROM (SELECT upper(cols) AS u, 1 AS one FROM kernel_locals) t;
SELECT count(*) AS c FROM (SELECT upper(cols) AS u, 1 AS one FROM kernel_locals) t;
