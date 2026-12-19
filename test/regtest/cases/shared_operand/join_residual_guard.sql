-- The join residual is one left-deep chain: the local wraps only the two halves of
-- BETWEEN, so the guard still runs first and row 5 never reaches abs(zn.a).
SELECT zn.id, wn.k FROM zn LEFT JOIN wn ON zn.k = wn.k AND zn.a > -10 AND abs(zn.a) BETWEEN wn.lo AND 7 ORDER BY zn.id;
