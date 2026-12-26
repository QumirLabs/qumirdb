-- A DATE, TIMESTAMP or INTERVAL constant in ORDER BY is a constant, not a SELECT position.
SELECT id, d FROM stamps ORDER BY DATE '1970-01-02' DESC, INTERVAL '1' MICROSECOND, id;
