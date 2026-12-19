-- Factoring k = 1 out of the OR rebuilds the first disjunct left-deep; its guard still runs first.
SELECT id FROM zn WHERE (k = 1 AND a > -10 AND abs(a) BETWEEN lo AND 7) OR (k = 1 AND b = 2) ORDER BY id;
