-- abs(a) is shared inside NULLIF, which BETWEEN shares; both run under the guard.
SELECT id FROM z WHERE a > -10 AND NULLIF(abs(a), 6) BETWEEN lo AND 9 ORDER BY id;
