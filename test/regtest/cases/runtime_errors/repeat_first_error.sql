-- abs(v) stays after the DECIMAL cast, which fails first, rather than being computed once before it.
SELECT CAST(v AS DECIMAL(5,0)) + abs(v) AS a, abs(v) AS b FROM t;
