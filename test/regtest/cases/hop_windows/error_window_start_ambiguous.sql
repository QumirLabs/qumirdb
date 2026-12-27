-- A window column and a subquery column of one name are ambiguous.
SELECT window_start FROM HOP(e, ts, 5, 10), (SELECT v AS window_start FROM e) q;
