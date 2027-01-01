-- In one read two join conditions would be an OR, which is no key of the join, and conditions on
-- both tables would join rows that no subquery asks for.
SELECT (SELECT count(*) FROM facts, dim WHERE facts.d = dim.d AND w > 5) AS by_d,
       (SELECT count(*) FROM facts, dim WHERE facts.k = dim.d AND w > 5) AS by_k,
       (SELECT count(*) FROM facts, dim WHERE facts.d = dim.d AND q < 6) AS by_q;
